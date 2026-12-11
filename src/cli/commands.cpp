#include "ai_mirror/cli/commands.hpp"
#include "ai_mirror/core/ai_user_hash.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/bg_unit.hpp"
#include "ai_mirror/core/config.hpp"
#include "ai_mirror/core/copy_file.hpp"
#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/linger.hpp"
#include "ai_mirror/core/logind_session.hpp"
#include "ai_mirror/core/path_key.hpp"
#include "ai_mirror/core/path_resolver.hpp"
#include "ai_mirror/core/shared_home.hpp"
#include "ai_mirror/core/ssh_manager.hpp"
#include "ai_mirror/core/user_manager.hpp"
#include "ai_mirror/daemon/health_check.hpp"
#include "ai_mirror/daemon/mount_cleaner.hpp"
#include "ai_mirror/daemon/watch_stats.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

// FTXUI for watch TUI
#include <ftxui/component/component.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/dom/table.hpp>
#include <pthread.h>

namespace fs = std::filesystem;

namespace ai_mirror::cli {

// Thread-safe strerror wrapper using GNU strerror_r.
// Returns a string describing the error code.
static std::string safe_strerror(int errnum) {
  char buf[128];
  // GNU strerror_r returns char* (may or may not use buf)
  char *ret = strerror_r(errnum, buf, sizeof(buf));
  if (ret != nullptr) {
    return std::string(ret);
  }
  return "Unknown error (errno=" + std::to_string(errnum) + ")";
}

// Validates that ai_user belongs to main_user under either layout:
//   - legacy: {prefix}{main_user}_{hash6} (owner encoded in the name)
//   - current: ai_<hash> (owner read from its .am_status)
static bool validate_ai_user_ownership(const std::string &ai_user,
                                       const std::string &main_user,
                                       const std::string &prefix) {
  return core::UserManager::is_ai_user_of(ai_user, main_user, prefix);
}

// True if the listed user belongs to main_user (used by list/status/health).
static bool is_ai_user_of(const core::UserInfo &info,
                          const std::string &main_user,
                          const std::string &prefix) {
  if (!info.main_user.empty()) {
    return info.main_user == main_user;
  }
  return validate_ai_user_ownership(info.username, main_user, prefix);
}

struct CommandContext {
  core::Config config;
  std::unique_ptr<core::UserManager> user_mgr;
  std::unique_ptr<core::Graft> graft;
  std::unique_ptr<core::SSHManager> ssh_mgr;
  bool verbose = false;
};

static CommandContext make_context(bool verbose) {
  CommandContext ctx;
  ctx.config = core::ConfigParser::load_default();
  ctx.user_mgr = std::make_unique<core::UserManager>(
      ctx.config.user.prefix, ctx.config.user.allowed_bases);
  ctx.graft = std::make_unique<core::Graft>(ctx.config.user.prefix);
  ctx.ssh_mgr = std::make_unique<core::SSHManager>();
  ctx.verbose = verbose;
  return ctx;
}

// Forward declaration for use in do_configure's Third pass lambda
static bool safe_chown_path(const fs::path &p, const std::string &owner);

// Recursively sets copied file/dir permissions to 0644/0755. Symlinks are
// untouched.
//
// Rationale: ai-mirror-bin always runs as root (via sudo wrapper).  When cp
// creates a file, the process-umask and the source mode determine the
// destination mode.  With the previous umask(0077) files were created with
// mode 0600, making them unreadable by the intended (non-root) owner.  This
// fix guarantees consistent, user-readable permissions regardless of source
// mode or umask.
//
// Security note: path-based chmod is used here (rather than fd-based recursion
// like safe_chown_path) because the path has already been validated by
// is_path_allowed() before this function is called, and the file was just
// created by us — no external party can inject a symlink between the two.
static bool chmod_copied_path_recursive(const fs::path &p) {
  std::error_code ec;
  if (!fs::exists(p, ec) || ec) {
    return true; // nothing to chmod
  }

  // Do not change permissions of symlinks (they have no real mode on Linux).
  if (fs::is_symlink(p, ec) || ec) {
    return true;
  }

  if (fs::is_regular_file(p, ec)) {
    if (chmod(p.c_str(), 0644) != 0) {
      utils::get_logger()->warn(
          "chmod_copied_path_recursive: chmod 0644 {} failed: {}", p.string(),
          strerror(errno));
      return false;
    }
    return true;
  }

  if (fs::is_directory(p, ec) && !ec) {
    if (chmod(p.c_str(), 0755) != 0) {
      utils::get_logger()->warn(
          "chmod_copied_path_recursive: chmod 0755 {} failed: {}", p.string(),
          strerror(errno));
      return false;
    }
    for (auto it = fs::directory_iterator(p, ec);
         it != fs::directory_iterator(); it.increment(ec)) {
      if (ec) {
        utils::get_logger()->warn(
            "chmod_copied_path_recursive: iterate {} failed: {}", p.string(),
            ec.message());
        return false;
      }
      if (!chmod_copied_path_recursive(it->path())) {
        return false;
      }
    }
  }
  return true;
}

// Read-only sources exposed through the shared view (issue 3c0ef406).
// Only existing, resolvable, read-only config entries are included; writable
// entries stay per-entity and are never shared.
static std::vector<fs::path>
shared_read_only_sources(const core::Config &config) {
  std::vector<fs::path> out;
  for (const auto &spec : config.mount_specs()) {
    if (!spec.read_only)
      continue;
    auto source = core::PathResolver::resolve(spec.path.string());
    if (!source)
      continue;
    std::error_code ec;
    if (!fs::exists(*source, ec) || ec)
      continue;
    out.push_back(*source);
  }
  return out;
}

static int do_configure(CommandContext &ctx, const core::UserInfo &state,
                        const fs::path &proj, const std::string &main_user,
                        bool mount_only = false) {
  std::string username = state.username;
  std::string home_dir = state.home_dir;
  int fixes = 0;

  // [P1-performance] mount_only=true skips SSH/groups/permissions setup.
  // Used by cmd_auto_fix_all which should only fix mounts, not reconfigure
  // the entire project. See issue P1-auto-fix-all-performance.
  if (!mount_only) {
    {
      fs::path mhome = utils::get_home_dir(main_user);
      fs::path p = fs::absolute(proj);
      std::vector<fs::path> dirs_to_fix;
      // 防止无限循环：最多遍历到根目录或最多32层
      int max_depth = 32;
      while (p.has_parent_path() && p != mhome && !p.empty() && p != "/" &&
             --max_depth > 0) {
        p = p.parent_path();
        if (p == mhome || p == "/")
          break;
        dirs_to_fix.push_back(p);
      }
      for (auto &d : dirs_to_fix) {
        std::error_code ec;
        auto perms = fs::status(d, ec).permissions();
        if (ec)
          continue;
        if ((perms & fs::perms::group_exec) == fs::perms::none) {
          auto chgrp = utils::exec_safe({"chgrp", main_user, d.string()});
          if (chgrp.exit_code == 0) {
            fs::permissions(d, perms | fs::perms::group_exec, ec);
            if (!ec) {
              utils::get_logger()->info(
                  "Added g+x to {} (group traverse for {})", d.string(),
                  main_user);
              fixes++;
            }
          } else {
            utils::get_logger()->warn("Failed to chgrp {} to {}: {}",
                                      d.string(), main_user,
                                      chgrp.stderr_output);
          }
        }
      }
      // Explicit writable mount sources are user-approved write targets:
      // never strip g+w from them or their parent directories here.
      std::vector<std::string> writable_sources;
      for (const auto &wpath : ctx.config.mount.write_paths) {
        auto resolved = core::PathResolver::resolve(wpath.string());
        if (resolved) {
          writable_sources.push_back(resolved->string());
        }
      }
      auto protects_writable_mount = [&writable_sources](const fs::path &dir) {
        const std::string d = dir.string();
        for (const auto &src : writable_sources) {
          if (src == d) {
            return true;
          }
          if (src.size() > d.size() && src.compare(0, d.size(), d) == 0 &&
              src[d.size()] == '/') {
            return true;
          }
        }
        return false;
      };

      std::error_code iter_ec;
      for (const auto &entry : fs::directory_iterator(mhome, iter_ec)) {
        if (!entry.is_directory())
          continue;
        if (protects_writable_mount(entry.path())) {
          continue;
        }
        std::error_code ec;
        auto ep = entry.status(ec).permissions();
        if (!ec && (ep & fs::perms::group_write) != fs::perms::none) {
          fs::permissions(entry.path(), ep & ~fs::perms::group_write, ec);
          if (!ec) {
            utils::get_logger()->info(
                "Removed g+w from {} (privacy protection)",
                entry.path().string());
            fixes++;
          } else {
            utils::get_logger()->warn("Failed to remove g+w from {}: {}",
                                      entry.path().string(), ec.message());
          }
        }
      }
    }

    {
      std::error_code ec;
      auto hp = fs::status(home_dir, ec);
      if (!ec && (hp.permissions() & (fs::perms::set_gid)) != fs::perms::none) {
        utils::get_logger()->info(
            "Clearing setgid on {} (will be re-applied by "
            "grant_write_access if needed)",
            home_dir);
      }
    }

    {
      fs::path passwd_home = utils::get_home_dir(main_user);
      std::string env_home = utils::get_effective_home();
      if (!passwd_home.empty() && !env_home.empty() &&
          passwd_home != env_home) {
        fs::path old_ssh = passwd_home / ".ssh";
        fs::path new_ssh = fs::path(env_home) / ".ssh";
        std::error_code ec;
        if (fs::exists(new_ssh) && !fs::exists(old_ssh, ec)) {
          fs::create_symlink(new_ssh, old_ssh, ec);
          if (!ec) {
            struct passwd *main_pw = getpwnam(main_user.c_str());
            if (!main_pw) {
              utils::get_logger()->warn("Cannot resolve uid for main user '{}'",
                                        main_user);
            } else {
              auto chown_r =
                  utils::exec_safe({"chown", "-h",
                                    std::to_string(main_pw->pw_uid) + ":" +
                                        std::to_string(main_pw->pw_gid),
                                    old_ssh.string()});
              if (chown_r.exit_code == 0) {
                utils::get_logger()->info("Created symlink {} -> {}",
                                          old_ssh.string(), new_ssh.string());
                fixes++;
              }
            }
          }
        }
      }
    }

    // Fix AM home directory permissions for collaboration
    // This allows main user to create sub-projects inside AM home
    core::UserManager::fix_home_dir_permissions(home_dir, main_user);
    fixes++; // Count as a fix even if permissions were already correct

    auto grp_result = utils::exec_safe({"usermod", "-aG", main_user, username});
    if (grp_result.exit_code == 0) {
      fixes++;
    } else {
      utils::get_logger()->warn("Failed to add {} to {} group: {}", username,
                                main_user, grp_result.stderr_output);
    }

    // Add main_user to ai_user's group for file access
    auto grp_result2 =
        utils::exec_safe({"usermod", "-aG", username, main_user});
    if (grp_result2.exit_code == 0) {
      fixes++;
      if (ctx.verbose) {
        std::cout << "newgrp=" << username << std::endl;
      }
    } else {
      utils::get_logger()->warn("Failed to add {} to {} group: {}", main_user,
                                username, grp_result2.stderr_output);
    }

    // Supplementary groups from [ai-user] config
    // Security rules:
    //   1. ai-mirror group is ALWAYS rejected (ai-user must never be in
    //   ai-mirror)
    //   2. If main_user is not a member of the requested group, reject (no
    //   privilege escalation)
    //   3. If the group does not exist on the system, warn and skip
    for (const auto &group_name : ctx.config.ai_user.groups) {
      // Rule 1: Never allow ai-mirror group
      if (group_name == "ai-mirror") {
        std::cerr << "SECURITY: refusing to add ai-user to 'ai-mirror' group"
                  << std::endl;
        continue;
      }

      // Check group exists
      struct group *grp = getgrnam(group_name.c_str());
      if (!grp) {
        std::cerr << "WARNING: group '" << group_name
                  << "' does not exist, skipping" << std::endl;
        continue;
      }

      // Rule 2: main_user must be a member of the group
      struct passwd *main_pw = getpwnam(main_user.c_str());
      if (!main_pw) {
        std::cerr << "WARNING: cannot resolve main user '" << main_user
                  << "' for group check" << std::endl;
        continue;
      }

      bool main_in_group = false;
      // Check primary group
      if (main_pw->pw_gid == grp->gr_gid) {
        main_in_group = true;
      }
      // Check supplementary groups
      if (!main_in_group) {
        int ngroups = 0;
        getgrouplist(main_user.c_str(), main_pw->pw_gid, nullptr, &ngroups);
        if (ngroups > 0) {
          std::vector<gid_t> groups(ngroups);
          if (getgrouplist(main_user.c_str(), main_pw->pw_gid, groups.data(),
                           &ngroups) >= 0) {
            for (int i = 0; i < ngroups; ++i) {
              if (groups[i] == grp->gr_gid) {
                main_in_group = true;
                break;
              }
            }
          }
        }
      }

      if (!main_in_group) {
        std::cerr << "SECURITY: refusing to add ai-user to '" << group_name
                  << "' group (main user '" << main_user << "' is not a member)"
                  << std::endl;
        continue;
      }

      // Check if ai-user is already in the group
      bool ai_in_group = false;
      struct passwd *ai_pw = getpwnam(username.c_str());
      if (ai_pw) {
        int ai_ngroups = 0;
        getgrouplist(username.c_str(), ai_pw->pw_gid, nullptr, &ai_ngroups);
        if (ai_ngroups > 0) {
          std::vector<gid_t> ai_groups(ai_ngroups);
          if (getgrouplist(username.c_str(), ai_pw->pw_gid, ai_groups.data(),
                           &ai_ngroups) >= 0) {
            for (int i = 0; i < ai_ngroups; ++i) {
              if (ai_groups[i] == grp->gr_gid) {
                ai_in_group = true;
                break;
              }
            }
          }
        }
      }

      if (ai_in_group) {
        utils::get_logger()->info("ai-user '{}' already in group '{}'",
                                  username, group_name);
        continue;
      }

      auto supp_result =
          utils::exec_safe({"usermod", "-aG", group_name, username});
      if (supp_result.exit_code == 0) {
        fixes++;
        utils::get_logger()->info(
            "Added ai-user '{}' to supplementary group '{}'", username,
            group_name);
      } else {
        std::cerr << "WARNING: failed to add ai-user to '" << group_name
                  << "' group: " << supp_result.stderr_output << std::endl;
      }
    }
    // Reconcile AI user's supplementary groups against the configured
    // groups from .ai-mirror.toml [ai-user] groups.  This removes any
    // group that the AI user has but is NOT in the config (cleanup), and
    // adds any group that IS in the config but missing (belt-and-suspenders).
    {
      int grp_changes = utils::reconcile_ai_user_groups(
          username, main_user, ctx.config.ai_user.groups);
      if (grp_changes > 0) {
        fixes += grp_changes;
        utils::get_logger()->info(
            "Group reconciliation for '{}': {} changes applied", username,
            grp_changes);
      } else if (grp_changes < 0) {
        utils::get_logger()->warn(
            "Group reconciliation failed for '{}' (main='{}')", username,
            main_user);
      }
    }

    // ── /tmp/ ACL lockdown ───────────────────────────────────────────
    // AI users must NOT have write permission on /tmp/ to prevent them
    // from using it as a working directory and filling up the tmpfs/disk.
    // This enforces the project's "禁止 /tmp/ 目录操作" hard rule.
    // setfacl -m u:{ai_user}:r-x /tmp/  blocks write while allowing
    // read and execute (traverse).
    {
      auto acl_result =
          utils::exec_safe({"setfacl", "-m", "u:" + username + ":r-x", "/tmp"});
      if (acl_result.exit_code == 0) {
        utils::get_logger()->info(
            "/tmp/ ACL set to r-x for '{}' (write blocked)", username);
        fixes++;
      } else {
        utils::get_logger()->warn("/tmp/ ACL set failed for '{}': {}", username,
                                  acl_result.stderr_output);
      }
    }

    // ── Disable systemd --user for AI users ────────────────────────────
    // AI users must NOT use `systemd --user` to start persistent background
    // services or daemons. This enforces the principle that all system-level
    // services must be managed by the host system.
    //
    // Implementation: per-instance drop-in overriding ExecStart=/bin/false
    // for user@<UID>.service. Combined with disable-linger and SIGKILL of
    // any running instance, this provides a multi-layer block.
    //
    // Note: TimeoutStopSec=120s in the default user@.service means
    // systemctl stop could block for 2 minutes. We use SIGKILL instead.
    {
      // ── MAIN USER PROTECTION (hard rule) ────────────────────────────
      // The main user's systemd --user must NEVER be touched. Only AI
      // users (naming convention {prefix}{main_user}_{hash}) are subject
      // to the systemd lockdown. This is a belt-and-suspenders guard:
      // do_configure() is normally invoked with an AI username, but we
      // explicitly refuse to lock down the main user regardless.
      if (username == main_user) {
        utils::get_logger()->debug(
            "Skipping systemd lockdown for '{}': is main user", username);
      } else if (state.uid == 0) {
        utils::get_logger()->warn(
            "Skipping systemd lockdown for '{}': unexpected UID 0", username);
      } else {
        auto uid_str = std::to_string(state.uid);
        fs::path dropin_dir = fs::path("/etc/systemd/system") /
                              ("user@" + uid_str + ".service.d");
        fs::path conf = dropin_dir / "00-ai-mirror-lockdown.conf";

        // Check if drop-in is already up-to-date to avoid unnecessary writes
        bool need_deploy = false;
        std::error_code stat_ec;
        if (!fs::exists(conf, stat_ec)) {
          need_deploy = true;
        } else {
          std::ifstream existing(conf);
          std::string content((std::istreambuf_iterator<char>(existing)),
                              std::istreambuf_iterator<char>());
          if (content.find("ExecStart=/bin/false") == std::string::npos) {
            need_deploy = true;
          }
        }

        if (need_deploy) {
          std::error_code ec;
          fs::create_directories(dropin_dir, ec);
          if (!ec) {
            std::ofstream ofs(conf);
            if (ofs) {
              ofs << "# Managed by ai-mirror: disable systemd --user\n";
              ofs << "# for " << username << " (UID " << uid_str << ")\n";
              ofs << "[Unit]\n";
              ofs << "Description=ai-mirror lockdown - systemd --user "
                     "disabled\n";
              ofs << "[Service]\n";
              ofs << "ExecStart=\n";
              ofs << "ExecStart=/bin/false\n";
              ofs << "Restart=no\n";
              ofs << "RestartSec=0\n";
              ofs.close();
              fixes++;
              utils::get_logger()->info(
                  "systemd --user disabled for '{}' (UID {}, drop-in written)",
                  username, uid_str);
            }
          }

          // Reload systemd to pick up the new drop-in
          utils::exec_safe("systemctl", {"daemon-reload"}, 30);
        }

        // Kill any running systemd --user process via pkill.
        // We use pkill instead of "systemctl kill" because systemctl's
        // KillUnit() DBus method requires polkit authentication which may
        // fail in non-interactive contexts.
        // pkill sends signal directly via kill() syscall — no polkit needed.
        auto pkill_result = utils::exec_safe(
            {"pkill", "-9", "-u", uid_str, "-f", "systemd --user"});
        if (pkill_result.exit_code == 0) {
          utils::get_logger()->info("Killed systemd --user for '{}' (UID {})",
                                    username, uid_str);
          fixes++;
        } else if (pkill_result.stderr_output.find("no process found") ==
                       std::string::npos &&
                   pkill_result.stderr_output.find("not found") ==
                       std::string::npos &&
                   pkill_result.stderr_output.find("No matching") ==
                       std::string::npos) {
          // "no process found" means no systemd --user was running — OK
          utils::get_logger()->debug("pkill for '{}' (UID {}): {}", username,
                                     uid_str, pkill_result.stderr_output);
        }

        // Disable linger so systemd user instance doesn't auto-start at boot.
        // Only call loginctl when logind records a linger marker for this
        // user (/var/lib/systemd/linger/<user>); otherwise the D-Bus
        // round-trip is pure overhead and stalls 25s when login1 is degraded.
        if (core::is_linger_enabled(username)) {
          auto linger = utils::exec_safe(
              "loginctl", {"loginctl", "disable-linger", username}, 5);
          if (linger.exit_code == 0) {
            utils::get_logger()->info("Disabled systemd linger for '{}'",
                                      username);
            fixes++;
          } else {
            // [log-review] warn:降级自error——单个用户 disable-linger
            // 失败不阻断配置流程
            utils::get_logger()->warn(
                "disable-linger for '{}' failed rc={}: {}", username,
                linger.exit_code, linger.stderr_output);
          }
        }
      }
    }
    ctx.ssh_mgr->set_key_path(ctx.config.ssh.key_path);
    ctx.ssh_mgr->set_key_type(ctx.config.ssh.key_type);

    // Check if authorized_keys exists AND contains current user's public key
    fs::path auth_keys = fs::path(home_dir) / ".ssh" / "authorized_keys";
    fs::path key_pub = fs::path(ctx.config.ssh.key_path.string() + ".pub");
    bool need_ssh_fix = false;

    // Use error_code version to avoid exception on permission denied
    std::error_code ec;
    if (!fs::exists(auth_keys, ec)) {
      // Permission error means we can't check - assume need fix (root can
      // access)
      if (ec.value() == EACCES || ec.value() == EPERM) {
        utils::get_logger()->debug(
            "Cannot check {} (permission denied), assuming need fix",
            auth_keys.string());
      }
      need_ssh_fix = true;
      utils::get_logger()->info("authorized_keys missing for {}", username);
    } else {
      // Check if authorized_keys contains the key_path's public key
      bool key_found = false;
      if (fs::exists(key_pub, ec) && !ec) {
        try {
          std::ifstream pub_file(key_pub);
          std::string pub_key_line;
          if (std::getline(pub_file, pub_key_line) && !pub_key_line.empty()) {
            // Extract the base64 key body (second field) for exact matching
            auto first_space = pub_key_line.find(' ');
            auto second_space = (first_space != std::string::npos)
                                    ? pub_key_line.find(' ', first_space + 1)
                                    : std::string::npos;
            std::string key_body =
                (first_space != std::string::npos &&
                 second_space != std::string::npos)
                    ? pub_key_line.substr(first_space + 1,
                                          second_space - first_space - 1)
                    : std::string();
            if (!key_body.empty()) {
              std::ifstream auth_file(auth_keys);
              std::string auth_line;
              while (std::getline(auth_file, auth_line)) {
                if (auth_line.find(key_body) != std::string::npos) {
                  key_found = true;
                  break;
                }
              }
            }
          }
        } catch (const std::exception &e) {
          utils::get_logger()->warn("Cannot read SSH keys: {}", e.what());
        }
      }
      if (!key_found) {
        need_ssh_fix = true;
        utils::get_logger()->info(
            "authorized_keys exists but missing {}'s key, re-authorizing",
            main_user);
      }
    }

    if (need_ssh_fix) {
      utils::get_logger()->info("Fixing SSH: setup_passwordless for {}",
                                username);
      if (ctx.ssh_mgr->setup_passwordless(main_user, username)) {
        fixes++;
      } else {
        utils::get_logger()->warn("Failed to fix SSH for {}", username);
      }
    }

    if (!ctx.config.ssh.ai_default_key.empty()) {
      ctx.ssh_mgr->setup_default_key_from_file(username,
                                               ctx.config.ssh.ai_default_key);
    }

    // Sync known_hosts from main_user so AI user can SSH to known hosts
    ctx.ssh_mgr->sync_known_hosts(main_user, username);
  } // end if (!mount_only)

  ctx.graft->invalidate_cache();
  auto existing = ctx.graft->list_mounts(username);
  std::map<std::string, bool> live_modes; // target -> read_only
  for (const auto &m : existing) {
    live_modes[m.target.string()] = m.read_only;
  }

  // Mount plan: read-only paths plus the explicit writable list.  The same
  // source can only be mounted once, so mount_specs() dedupes with writable
  // winning.
  //
  // 共享只读视图（issue 3c0ef406）：只读项不再每实体 bind，而是每项 1 条
  // 全局 ro bind（share_root 下）+ 各 home 内符号链接。可写项（write_paths）
  // 保持每实体 rw bind —— 写权限必须逐实体隔离，不能共享。
  struct MountPlan {
    fs::path source;
    fs::path target;
    bool read_only{true};
  };
  std::vector<MountPlan> mount_plans;
  std::vector<MountPlan> shared_plans;
  std::map<std::string, std::size_t> plan_index; // target -> mount_plans index
  std::set<std::string> shared_target_seen;
  core::SharedHome shared_view(ctx.config.mount.shared_root,
                               utils::get_home_dir(main_user));
  int mount_failures = 0;

  std::set<std::string> configured_targets;
  for (const auto &spec : ctx.config.mount_specs()) {
    auto source_opt = core::PathResolver::resolve(spec.path.string());
    if (!source_opt)
      continue;
    fs::path source = *source_opt;
    if (!fs::exists(source))
      continue;
    fs::path target = core::PathResolver::to_ai_user_path(source, username,
                                                          main_user, home_dir);
    const std::string target_key = target.string();
    configured_targets.insert(target_key);
    if (spec.read_only && shared_view.enabled() &&
        !shared_view.share_path_for(source).empty()) {
      if (shared_target_seen.insert(target_key).second) {
        shared_plans.push_back({source, target, true});
      }
      continue;
    }
    auto it = plan_index.find(target_key);
    if (it != plan_index.end()) {
      // 两个配置路径经符号链接指向同一目标：只挂载一次，可写优先
      if (!spec.read_only) {
        mount_plans[it->second].read_only = false;
      }
      continue;
    }
    plan_index[target_key] = mount_plans.size();
    mount_plans.push_back({source, target, spec.read_only});
  }

  for (const auto &m : existing) {
    if (!configured_targets.count(m.target.string())) {
      utils::get_logger()->info("Cleaning stale/duplicate mount: {}",
                                m.target.string());
      auto umount_result = utils::exec_safe({"umount", m.target.string()});
      if (umount_result.exit_code != 0) {
        utils::get_logger()->warn("Failed to umount {}: {}", m.target.string(),
                                  umount_result.stderr_output);
      } else {
        fixes++;
      }
    }
  }

  int dup_cleaned = ctx.graft->cleanup_duplicate_mounts(username);
  if (dup_cleaned > 0) {
    fixes += dup_cleaned;
    utils::get_logger()->info("Cleaned {} duplicate mount(s) for {}",
                              dup_cleaned, username);
  }

  // 共享只读视图迁移：确保全局 ro bind 存在，再把该实体 home 内的同名
  // per-entity bind 逐层剥离并替换为符号链接。失败逐项跳过（fail-closed），
  // 保留原挂载，下一轮 am update / mount-watch 重试。
  for (const auto &plan : shared_plans) {
    if (!utils::is_path_allowed(plan.source, main_user,
                                ctx.config.user.allowed_bases)) {
      continue;
    }
    core::SharedEntry entry{plan.source,
                            shared_view.share_path_for(plan.source),
                            plan.target, fs::path(home_dir)};
    std::string err;
    if (!shared_view.ensure_mount(entry, &err)) {
      mount_failures++;
      utils::get_logger()->warn("Shared view mount failed ({} -> {}): {}",
                                entry.source.string(),
                                entry.share_path.string(), err);
      continue;
    }
    std::string action;
    if (!shared_view.ensure_link(entry, state.uid, state.gid, &action, &err)) {
      mount_failures++;
      utils::get_logger()->warn("Shared view link failed ({}): {}",
                                entry.link_path.string(), err);
      continue;
    }
    if (action != "none") {
      fixes++;
      utils::get_logger()->info("Shared view {}: {} -> {}", action,
                                entry.link_path.string(),
                                entry.share_path.string());
    }
  }
  // 迁移改变了内核挂载表：后续归属修复/陈旧清理必须看最新状态。
  ctx.graft->invalidate_cache();

  // copy_files：主用户文件复制到 AI home（不挂载）。属主设为主用户，AI 用户
  // 不是 owner → 不能 chmod；权限无写位（源有执行位时 0555，否则 0444）。
  // 目标上的历史 bind 层先剥离，再由 ensure_copy 原子替换。
  if (!ctx.config.mount.raw_copy_files.empty()) {
    struct passwd *main_pw = getpwnam(main_user.c_str());
    if (main_pw == nullptr) {
      utils::get_logger()->warn(
          "copy_files: cannot resolve main user '{}', skipped", main_user);
    } else {
      const fs::path main_home_dir(main_pw->pw_dir);
      for (const auto &raw : ctx.config.mount.raw_copy_files) {
        const fs::path source = core::expand_against_home(raw, main_home_dir);
        std::error_code rel_ec;
        const fs::path rel = fs::relative(source, main_home_dir, rel_ec);
        if (rel_ec || rel.empty() || rel.native().rfind("..", 0) == 0) {
          utils::get_logger()->warn(
              "copy_files: '{}' is outside main home {}, skipped", raw,
              main_home_dir.string());
          continue;
        }
        const fs::path target = fs::path(home_dir) / rel;
        std::string err;
        const auto outcome = core::ensure_copy(source, target, main_pw->pw_uid,
                                               main_pw->pw_gid, &err);
        if (outcome == core::CopyOutcome::copied) {
          fixes++;
          utils::get_logger()->info("Copied {} -> {} (owner {}, read-only)",
                                    source.string(), target.string(),
                                    main_user);
        } else if (outcome == core::CopyOutcome::failed) {
          utils::get_logger()->warn("copy_files: {} -> {} failed: {}",
                                    source.string(), target.string(), err);
        }
      }
    }
  }

  for (const auto &plan : mount_plans) {
    const fs::path &source = plan.source;
    const fs::path &target = plan.target;
    const bool read_only = plan.read_only;
    if (!utils::is_path_allowed(source, main_user,
                                ctx.config.user.allowed_bases))
      continue;

    // Check if target is mounted and whether it's stale.
    // A bind mount becomes stale when its source is deleted, making the
    // target inaccessible (stat fails). We do NOT compare inode/device:
    // on BeeGFS, bind mount targets do not preserve source inodes, so an
    // inode comparison flags every healthy mount as stale (false positive
    // that caused spurious umount + mount-point deletion — see issue
    // 2026-06-23-2026-06-23-09-10-42-810-info-Stale-mount.md).
    bool is_mounted = ctx.graft->is_mounted(target);

    bool is_stale = false;
    struct stat target_st;
    bool target_stat_ok = (stat(target.c_str(), &target_st) == 0);

    if (is_mounted && !target_stat_ok) {
      // Target inaccessible — truly stale mount (all filesystems).
      is_stale = true;
      utils::get_logger()->info(
          "Stale mount detected (target inaccessible): {}", target.string());
    }

    if (is_stale) {
      // Unmount the stale mount and prepare for remount
      auto umount_result = utils::exec_safe({"umount", "-l", target.string()});
      if (umount_result.exit_code == 0) {
        utils::get_logger()->debug("Lazy unmounted stale mount: {}",
                                   target.string());
        is_mounted = false;
        // Remove the empty mount point file if it exists
        std::error_code rm_ec;
        fs::remove(target, rm_ec);
        if (!rm_ec) {
          utils::get_logger()->info("Removed empty mount point: {}",
                                    target.string());
        }
      } else {
        // [log-review] 降级为 warning: beegfs stale mount umount 可能失败
        // 但不跳过，继续尝试 bind mount 覆盖 stale mount
        utils::get_logger()->warn(
            "Stale mount umount failed, will attempt remount: {} - {}",
            target.string(), umount_result.stderr_output);
        // Keep is_mounted = true, bind_mount will attempt to overlay
        // mount --bind can override stale mounts on some filesystems
      }
    }

    if (is_mounted && !is_stale) {
      auto mode_it = live_modes.find(target.string());
      if (mode_it != live_modes.end() && mode_it->second != read_only) {
        utils::get_logger()->info(
            "Mount mode changed ({} -> {}), remounting: {}",
            mode_it->second ? "ro" : "rw", read_only ? "ro" : "rw",
            target.string());
        if (ctx.graft->unmount(target, true)) {
          is_mounted = false;
          fixes++;
        } else {
          // [log-review] 降级为 warning：单次重挂载失败不影响其余挂载处理，
          // 下一次 am update 会重试
          utils::get_logger()->warn("Failed to remount mode change for {}",
                                    target.string());
        }
      }
    }

    if (is_mounted && !is_stale) {
      // Already mounted — fix ownership of intermediate directories only.
      // The mount target must NOT be chowned: a bind mount shares the source
      // inode, so chown would silently change the main user's files (and is
      // rejected with EPERM for read-only mounts).  Only the parent path
      // chain under the AI user home needs ownership correction.
      if (state.uid != 0 || state.gid != 0) {
        fs::path boundary = home_dir.empty()
                                ? fs::path(target.parent_path().parent_path())
                                : fs::path(home_dir);
        fs::path parent = target.parent_path();
        if (!parent.empty()) {
          fs::path p = parent;
          std::vector<fs::path> to_fix;
          while (!p.empty() && p != "/" && p != boundary) {
            struct stat st;
            if (stat(p.c_str(), &st) == 0 &&
                (st.st_uid != state.uid || st.st_gid != state.gid)) {
              to_fix.push_back(p);
            }
            p = p.parent_path();
          }
          if (!to_fix.empty()) {
            utils::get_logger()->info(
                "Fixing ownership for {} intermediate dir(s) under {}",
                to_fix.size(), parent.string());
          }
          for (auto it = to_fix.rbegin(); it != to_fix.rend(); ++it) {
            auto r = utils::exec_safe(
                {"chown",
                 std::to_string(state.uid) + ":" + std::to_string(state.gid),
                 it->string()});
            if (r.exit_code == 0) {
              utils::get_logger()->info("Fixed ownership: {} -> {}:{}",
                                        it->string(), state.uid, state.gid);
            }
          }
        }
        // NOTE: target ownership is intentionally left untouched (see above).
      }
      continue;
    }

    utils::get_logger()->info("Fixing mount ({}): {} -> {}",
                              read_only ? "ro" : "rw", source.string(),
                              target.string());
    if (ctx.graft->bind_mount(source, target, read_only, state.uid, state.gid,
                              home_dir)) {
      fixes++;
    } else {
      mount_failures++;

      // [log-review] Mount failed is an error, diagnostics use warn as debug
      // info (Rule 32: warn from error降级，用于调试诊断)
      utils::get_logger()->warn("Mount failed: {} -> {}", source.string(),
                                target.string());

      // Source path diagnostics
      struct stat source_st;
      bool source_stat_ok = (stat(source.c_str(), &source_st) == 0);
      if (source_stat_ok) {
        utils::get_logger()->warn(
            "  source stat: ino={}, dev={}, mode={}, uid={}, gid={}, size={}",
            source_st.st_ino, source_st.st_dev, source_st.st_mode,
            source_st.st_uid, source_st.st_gid, source_st.st_size);
      } else {
        utils::get_logger()->warn("  source stat failed: errno={} ({})", errno,
                                  strerror(errno));
      }

      // Target path diagnostics
      struct stat target_st;
      bool target_stat_ok = (stat(target.c_str(), &target_st) == 0);
      if (target_stat_ok) {
        utils::get_logger()->warn(
            "  target stat: ino={}, dev={}, mode={}, uid={}, gid={}, size={}",
            target_st.st_ino, target_st.st_dev, target_st.st_mode,
            target_st.st_uid, target_st.st_gid, target_st.st_size);
      } else {
        utils::get_logger()->warn("  target stat failed: errno={} ({})", errno,
                                  strerror(errno));
      }

      // Check if target is in /proc/mounts
      std::ifstream mounts("/proc/mounts");
      if (mounts.is_open()) {
        std::string line;
        bool found = false;
        while (std::getline(mounts, line)) {
          if (line.find(target.string()) != std::string::npos) {
            found = true;
            utils::get_logger()->warn("  target in /proc/mounts: {}", line);
          }
        }
        if (!found) {
          utils::get_logger()->warn("  target not found in /proc/mounts");
        }
      }

      // Filesystem type (statfs)
      struct statfs fs_info;
      if (statfs(target.c_str(), &fs_info) == 0) {
        utils::get_logger()->warn("  target fs type: {:x}, block size: {}",
                                  fs_info.f_type, fs_info.f_bsize);
      } else if (statfs(source.c_str(), &fs_info) == 0) {
        utils::get_logger()->warn("  source fs type: {:x}, block size: {}",
                                  fs_info.f_type, fs_info.f_bsize);
      }

      utils::get_logger()->warn(
          "  mount context: is_mounted={}, is_stale={}, home_dir={}",
          is_mounted, is_stale, home_dir);
    }
  }

  // Second pass: fix ownership of ALL existing mounts (including those not in
  // current config) This handles the case where mounts were created with an old
  // config and intermediate directories (e.g., .local/) were left as root:root
  if (state.uid != 0 || state.gid != 0) {
    auto all_mounts = ctx.graft->list_mounts(username);
    for (const auto &m : all_mounts) {
      fs::path boundary = fs::path(home_dir);
      fs::path parent = m.target.parent_path();
      if (!parent.empty()) {
        fs::path p = parent;
        std::vector<fs::path> to_fix;
        while (!p.empty() && p != "/" && p != boundary) {
          struct stat st;
          if (stat(p.c_str(), &st) == 0 &&
              (st.st_uid != state.uid || st.st_gid != state.gid)) {
            to_fix.push_back(p);
          }
          p = p.parent_path();
        }
        for (auto it = to_fix.rbegin(); it != to_fix.rend(); ++it) {
          auto r = utils::exec_safe(
              {"chown",
               std::to_string(state.uid) + ":" + std::to_string(state.gid),
               it->string()});
          if (r.exit_code == 0) {
            utils::get_logger()->info(
                "Fixed ownership for existing mount parent: {} -> {}:{}",
                it->string(), state.uid, state.gid);
            fixes++;
          }
        }
      }
    }
  }

  // Clean up stale entries in home_dir that are not in current mount config.
  // Handles two cases:
  //   1. Broken symlinks (lstat ok but stat fails)
  //   2. Stale bind mounts whose source no longer exists (findmnt shows
  //   //deleted)
  // Both cause tools like lsd to print "No such file or directory" errors.
  {
    // Build set of currently configured mount targets under home_dir
    std::set<std::string> configured_mount_targets;
    for (const auto &spec : ctx.config.mount_specs()) {
      auto source_opt = core::PathResolver::resolve(spec.path.string());
      if (!source_opt)
        continue;
      fs::path target = core::PathResolver::to_ai_user_path(
          *source_opt, username, main_user, home_dir);
      configured_mount_targets.insert(target.string());
    }

    // Scan home_dir top-level entries for stale mounts/broken symlinks
    std::error_code iter_ec;
    for (const auto &entry : fs::directory_iterator(home_dir, iter_ec)) {
      if (iter_ec)
        break;
      auto ep = entry.path();
      std::string ep_str = ep.string();

      // Skip entries that are in current mount config (they are valid)
      if (configured_mount_targets.count(ep_str))
        continue;

      // Skip .am_status
      if (ep.filename() == ".am_status")
        continue;

      // Check if stat() fails but lstat() succeeds → broken symlink or stale
      // mount
      struct stat st, lst;
      bool stat_ok = (stat(ep.c_str(), &st) == 0);
      bool lstat_ok = (lstat(ep.c_str(), &lst) == 0);

      if (!stat_ok && lstat_ok) {
        // Check if it's a stale bind mount (mount point with deleted source)
        bool is_stale_mount = ctx.graft->is_mounted_live(ep);

        if (is_stale_mount) {
          // umount the stale bind mount
          utils::get_logger()->info("Lazy unmounting stale bind mount: {}",
                                    ep_str);
          auto umount_result = utils::exec_safe({"umount", "-l", ep_str});
          if (umount_result.exit_code == 0) {
            fixes++;
            // Remove the empty mount point directory/file
            std::error_code rm_ec;
            fs::remove(ep, rm_ec);
          } else {
            utils::get_logger()->warn("Failed to umount stale mount {}: {}",
                                      ep_str, umount_result.stderr_output);
          }
        } else if (S_ISLNK(lst.st_mode)) {
          // Broken symlink — just remove it
          utils::get_logger()->info("Removing broken symlink: {}", ep_str);
          std::error_code rm_ec;
          fs::remove(ep, rm_ec);
          if (!rm_ec) {
            fixes++;
          } else {
            utils::get_logger()->warn("Failed to remove broken symlink {}: {}",
                                      ep_str, rm_ec.message());
          }
        }
      }
    }
  }

  // Third pass: recursively fix ownership of ALL entries in home_dir
  // Skip .am_status (root:root by design) and bind mount targets (never chown
  // the source inode shared through the mount)
  // [P1-performance] Skip in mount_only mode — ownership is not a mount
  // concern.
  if (!mount_only) {
    {
      fs::path am_status_path = fs::path(home_dir) / ".am_status";

      // Get device number of home_dir for mount boundary detection
      struct stat home_st;
      dev_t home_dev = 0;
      if (stat(home_dir.c_str(), &home_st) == 0) {
        home_dev = home_st.st_dev;
      }

      // Recursive helper: chown all entries under a directory, skipping mount
      // points Returns number of fixes applied
      std::function<int(const fs::path &, int)> recursive_chown =
          [&](const fs::path &dir_path, int depth) -> int {
        constexpr int max_depth = 3;
        if (depth > max_depth) {
          utils::get_logger()->debug("Third pass: skipping depth {} > {} at {}",
                                     depth, max_depth, dir_path.string());
          return 0;
        }
        int local_fixes = 0;
        std::error_code iter_ec;
        for (const auto &entry : fs::directory_iterator(dir_path, iter_ec)) {
          if (iter_ec)
            break;
          auto ep = entry.path();

          // Skip .am_status
          if (ep == am_status_path)
            continue;

          struct stat st;
          if (lstat(ep.c_str(), &st) != 0)
            continue;

          // Skip symlinks — only fix symlink ownership, don't recurse
          if (S_ISLNK(st.st_mode)) {
            if ((st.st_uid != state.uid || st.st_gid != state.gid)) {
              if (lchown(ep.c_str(), state.uid, state.gid) == 0) {
                utils::get_logger()->debug(
                    "Third pass: fixed symlink {} -> {}:{}", ep.string(),
                    state.uid, state.gid);
                local_fixes++;
              } else {
                // Expected for bind mount targets or permission issues
                utils::get_logger()->debug(
                    "Third pass: failed to fix symlink {}", ep.string());
              }
            }
            continue;
          }

          // Check if this is a mount point by comparing device numbers
          // Bind mounts on same filesystem have same dev, so also check
          // is_mounted()
          bool is_mount_point = false;
          if (S_ISDIR(st.st_mode)) {
            // Device number changed = crossed a mount boundary
            if (home_dev != 0 && st.st_dev != home_dev) {
              is_mount_point = true;
            }
            // Also check via mount table (catches same-filesystem bind mounts)
            if (!is_mount_point && ctx.graft->is_mounted_live(ep)) {
              is_mount_point = true;
            }
          } else if (S_ISREG(st.st_mode)) {
            // Regular files can also be bind-mounted (e.g. dotfile mounts on
            // beegfs)
            if (ctx.graft->is_mounted_live(ep)) {
              is_mount_point = true;
            }
          }

          if (is_mount_point) {
            // Don't chown or recurse into mount points: a bind mount shares
            // the main user's source inode
            continue;
          }

          bool needs_chown = (st.st_uid != state.uid || st.st_gid != state.gid);
          if (needs_chown) {
            int fd = open(ep.c_str(),
                          O_RDONLY | (S_ISDIR(st.st_mode) ? O_DIRECTORY : 0) |
                              O_NOFOLLOW);
            if (fd >= 0) {
              if (fchown(fd, state.uid, state.gid) == 0) {
                utils::get_logger()->debug("Third pass: fixed {} -> {}:{}",
                                           ep.string(), state.uid, state.gid);
                local_fixes++;
              } else {
                // Expected for bind mount targets; these are caught by mount
                // detection above
                utils::get_logger()->debug("Third pass: failed to fix {}",
                                           ep.string());
              }
              close(fd);
            } else if (errno == ELOOP) {
              if (lchown(ep.c_str(), state.uid, state.gid) == 0) {
                utils::get_logger()->debug(
                    "Third pass: fixed symlink {} -> {}:{}", ep.string(),
                    state.uid, state.gid);
                local_fixes++;
              }
            }
          }

          // Recurse into sub-directories (non-mount, non-symlink)
          if (S_ISDIR(st.st_mode)) {
            // .git directories need full recursive chown regardless of depth
            // limit because git internals (objects/pack/, refs/heads/feature/)
            // can be 4-5+ levels deep, and incorrect ownership causes
            // Permission denied on git ops.
            if (ep.filename() == ".git") {
              if (safe_chown_path(ep, username)) {
                utils::get_logger()->debug("Third pass: deep chown .git -> {}",
                                           username);
                local_fixes++;
              } else {
                // error: chown .git failed, git operations may fail with
                // Permission denied downgrade to warn because ai-user can still
                // function, only git ops affected
                utils::get_logger()->warn(
                    "Third pass: deep chown .git failed (git ops may fail): {}",
                    ep.string());
              }
            } else {
              local_fixes += recursive_chown(ep, depth + 1);
            }
          }
        }
        return local_fixes;
      };

      int chown_fixes = recursive_chown(fs::path(home_dir), 0);
      if (chown_fixes > 0) {
        utils::get_logger()->info("Third pass: fixed {} entries in {}",
                                  chown_fixes, home_dir);
      }
      fixes += chown_fixes;

      // Current layout: the AI user home (/home/ai_<hash>) is separate from
      // the project directory, so the home pass above does not cover the
      // project.  Hand the project tree to the AI user; the main user keeps
      // write access through the shared group and the setgid directories set
      // by grant_write_access().
      if (core::path_key(fs::path(home_dir)) != core::path_key(proj)) {
        if (safe_chown_path(proj, username)) {
          fixes++;
          utils::get_logger()->info("Chowned project tree to {}: {}", username,
                                    proj.string());
        } else {
          utils::get_logger()->warn("Failed to chown project tree to {}: {}",
                                    username, proj.string());
        }
      }
    }
  } // end if (!mount_only) — skip third pass recursive chown

  if (mount_failures > 0) {
    utils::get_logger()->warn("do_configure completed with {} mount failure(s)",
                              mount_failures);
  }

  if (!ctx.graft->grant_write_access(proj, username)) {
    utils::get_logger()->warn("Failed to grant write access to: {}",
                              proj.string());
  }

  // [P1-performance] Skip SSH StrictModes in mount_only mode.
  if (!mount_only) {
    // Fix SSH StrictModes compatibility: sshd requires the user's home
    // directory and ~/.ssh to NOT be group-writable.  Legacy layout uses
    // home_dir == proj, which grant_write_access() just set to 775 (g+rwx);
    // the current layout has a separate home and (for release builds) no
    // g+w of its own.  Either way we must:
    //   1. Remove g+w from home_dir to satisfy sshd StrictModes
    //   2. Ensure .ssh directory is 700
    //   3. Ensure .ssh/authorized_keys is 600
    // The main user can still access files via group membership + setgid on
    // subdirectories created after newgrp.
    {
      std::error_code ec;
      auto hp = fs::status(home_dir, ec);
      if (!ec && (hp.permissions() & fs::perms::set_gid) != fs::perms::none) {
        fs::permissions(home_dir, hp.permissions() & ~fs::perms::set_gid, ec);
        if (!ec) {
          utils::get_logger()->info("Cleared setgid on home_dir {}", home_dir);
        }
      }
    }

    {
      // Remove g+w from home_dir for sshd StrictModes compatibility
      std::error_code ec;
      auto hp = fs::status(home_dir, ec);
      if (!ec &&
          (hp.permissions() & fs::perms::group_write) != fs::perms::none) {
        fs::permissions(home_dir, hp.permissions() & ~fs::perms::group_write,
                        ec);
        if (!ec) {
          utils::get_logger()->info(
              "Removed g+w from home_dir {} (sshd StrictModes compatibility)",
              home_dir);
          fixes++;
        }
      }
    }

    {
      // Ensure .ssh is 700 and authorized_keys is 600, owned by ai-user
      // (sshd StrictModes requires correct ownership)
      fs::path ssh_dir = fs::path(home_dir) / ".ssh";
      fs::path auth_keys = ssh_dir / "authorized_keys";
      std::error_code ec;
      struct passwd *ai_pw = getpwnam(username.c_str());

      if (fs::exists(ssh_dir, ec) && !ec) {
        // Fix ownership
        if (ai_pw) {
          int ssh_fd =
              open(ssh_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
          if (ssh_fd >= 0) {
            struct stat st;
            if (fstat(ssh_fd, &st) == 0 &&
                (st.st_uid != ai_pw->pw_uid || st.st_gid != ai_pw->pw_gid)) {
              if (fchown(ssh_fd, ai_pw->pw_uid, ai_pw->pw_gid) == 0) {
                utils::get_logger()->info(
                    "Fixed .ssh ownership to {} (was uid={})", username,
                    st.st_uid);
                fixes++;
              }
            }
            close(ssh_fd);
          }
        }
        // Fix permissions
        int ssh_fd = open(ssh_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (ssh_fd >= 0) {
          if (fchmod(ssh_fd, S_IRUSR | S_IWUSR | S_IXUSR) != 0) {
            utils::get_logger()->warn("Failed to chmod .ssh to 700: {}",
                                      strerror(errno));
          } else {
            utils::get_logger()->info(
                "Set .ssh to 700 for StrictModes compatibility");
            fixes++;
          }
          close(ssh_fd);
        }
      }

      if (fs::exists(auth_keys, ec) && !ec) {
        // Fix ownership
        if (ai_pw) {
          int ak_fd = open(auth_keys.c_str(), O_RDONLY | O_NOFOLLOW);
          if (ak_fd >= 0) {
            struct stat st;
            if (fstat(ak_fd, &st) == 0 &&
                (st.st_uid != ai_pw->pw_uid || st.st_gid != ai_pw->pw_gid)) {
              if (fchown(ak_fd, ai_pw->pw_uid, ai_pw->pw_gid) == 0) {
                utils::get_logger()->info(
                    "Fixed authorized_keys ownership to {} (was uid={})",
                    username, st.st_uid);
                fixes++;
              }
            }
            close(ak_fd);
          }
        }
        // Fix permissions
        int ak_fd = open(auth_keys.c_str(), O_RDONLY | O_NOFOLLOW);
        if (ak_fd >= 0) {
          if (fchmod(ak_fd, S_IRUSR | S_IWUSR) != 0) {
            utils::get_logger()->warn(
                "Failed to chmod authorized_keys to 600: {}", strerror(errno));
          } else {
            utils::get_logger()->info(
                "Set authorized_keys to 600 for StrictModes compatibility");
            fixes++;
          }
          close(ak_fd);
        }
      }
    }
  } // end if (!mount_only) — skip SSH StrictModes

  // Persist mount info to .am_status so mount_watch can read it
  if (!core::UserManager::update_state_mounts(username, home_dir,
                                              ctx.config.user.prefix)) {
    utils::get_logger()->warn(
        "Failed to update mount state in .am_status for {}", username);
  }

  utils::get_logger()->info("Configure complete: {} fix(es) applied for {}",
                            fixes, username);
  return mount_failures > 0 ? 1 : 0;
}

int cmd_create(const std::string &project_path, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror create requires root privileges" << std::endl;
    return 1;
  }

  auto proj_opt = core::PathResolver::resolve(project_path);
  if (!proj_opt) {
    std::cerr << "Invalid project path: " << project_path << std::endl;
    std::cerr << "  Could not resolve to a safe absolute path; common causes: "
                 "'..' traversal, or an unresolvable symlink in the path."
              << std::endl;
    return 1;
  }
  fs::path proj = *proj_opt;

  std::string main_user = utils::get_effective_username();

  // [UX] Auto-create the project directory if it does not exist, so users
  // don't have to `mkdir` first. Must be owned by main_user afterward or the
  // subsequent is_path_allowed check (and create_ai_user's own check) would
  // still reject it (root-created dir has no owner-write for main_user).
  {
    std::error_code ec;
    bool exists = fs::exists(proj, ec);
    if (ec && ec.value() != ENOENT) {
      std::cerr << "Cannot access project path '" << proj.string()
                << "': " << ec.message() << std::endl;
      return 1;
    }
    if (!exists) {
      utils::get_logger()->info(
          "Project directory does not exist, auto-creating: {}", proj.string());
      if (!security::safe_create_directories(proj)) {
        std::cerr << "Failed to create project directory: " << proj.string()
                  << std::endl;
        std::cerr << "  The parent directory must be writable by user '"
                  << main_user << "'." << std::endl;
        return 1;
      }
      struct passwd *pw = getpwnam(main_user.c_str());
      if (pw) {
        if (chown(proj.c_str(), pw->pw_uid, pw->pw_gid) != 0) {
          utils::get_logger()->warn("auto-create: chown {} to {} failed: {}",
                                    proj.string(), main_user,
                                    safe_strerror(errno));
        }
      }
    }
  }

  std::string deny_reason;
  if (!utils::is_path_allowed(proj, main_user, ctx.config.user.allowed_bases,
                              &deny_reason)) {
    std::cerr << "Path not allowed: " << proj.string() << std::endl;
    std::cerr << "  Resolved to : " << proj.string() << std::endl;
    std::cerr << "  Reason      : "
              << (deny_reason.empty() ? "(no detail available)" : deny_reason)
              << std::endl;
    std::cerr << "  Allowed bases: ";
    if (ctx.config.user.allowed_bases.empty())
      std::cerr << "(none configured)";
    else {
      for (size_t i = 0; i < ctx.config.user.allowed_bases.size(); ++i)
        std::cerr << (i ? ", " : "")
                  << ctx.config.user.allowed_bases[i].string();
    }
    std::cerr << std::endl;
    return 1;
  }

  // Suppress verbose info-level messages for concise step/pass output
  auto logger = utils::get_logger();
  auto saved_level = logger->level();
  if (!verbose) {
    logger->flush();
    logger->set_level(spdlog::level::warn);
  }

  // Step 1: Create AI user
  auto user_info = ctx.user_mgr->create_ai_user(proj.string());
  if (!user_info.exists) {
    if (!verbose) {
      logger->flush();
      logger->set_level(saved_level);
    }
    std::cout << "❌ Create AI user: failed - " << user_info.error << std::endl;
    return 1;
  }
  std::cout << "✅ Create AI user: pass" << std::endl;

  // Step 2: Configure project (SSH, mounts, permissions, write access)
  int rc = do_configure(ctx, user_info, proj, main_user);

  if (!verbose) {
    logger->flush();
    logger->set_level(saved_level);
  }

  if (rc != 0) {
    std::cout << "❌ Configure project: failed" << std::endl;
  } else {
    std::cout << "✅ Configure project: pass" << std::endl;
  }

  std::cout << user_info.username << std::endl;
  return rc;
}

static bool safe_chown_file(const fs::path &p, const std::string &owner) {
  int fd = open(p.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) {
    utils::get_logger()->error("safe_chown_file: open({}) failed: {}",
                               p.string(), strerror(errno));
    return false;
  }
  struct passwd *pw = getpwnam(owner.c_str());
  if (!pw) {
    close(fd);
    utils::get_logger()->error("safe_chown_file: user '{}' not found", owner);
    return false;
  }
  int ret = fchown(fd, pw->pw_uid, pw->pw_gid);
  close(fd);
  if (ret != 0) {
    utils::get_logger()->error("safe_chown_file: fchown({}) failed: {}",
                               p.string(), strerror(errno));
    return false;
  }
  return true;
}

static bool safe_chown_single(const fs::path &p, uid_t uid, gid_t gid) {
  int fd = open(p.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ELOOP) {
      if (lchown(p.c_str(), uid, gid) != 0) {
        utils::get_logger()->error("safe_chown: lchown({}) failed: {}",
                                   p.string(), strerror(errno));
        return false;
      }
      return true;
    }
    utils::get_logger()->error("safe_chown: open({}) failed: {}", p.string(),
                               strerror(errno));
    return false;
  }
  int ret = fchown(fd, uid, gid);
  close(fd);
  if (ret != 0) {
    utils::get_logger()->error("safe_chown: fchown({}) failed: {}", p.string(),
                               strerror(errno));
    return false;
  }
  return true;
}

// FD-based recursive chown using openat()+fchownat() with O_NOFOLLOW.
// Opens each directory by fd to prevent TOCTOU symlink injection during
// traversal: an attacker cannot inject a symlink that redirects the walk
// outside the intended subtree because every component is opened relative
// to its parent directory fd with O_NOFOLLOW (symlinks fail with ELOOP).
// Symlinks at the leaf are handled with lchown (change the link itself).
static bool chown_recursive_fd(int dirfd, uid_t uid, gid_t gid, int depth = 0) {
  constexpr int max_depth = 1000;
  if (depth >= max_depth) {
    utils::get_logger()->error("chown_recursive_fd: max depth {} exceeded",
                               max_depth);
    return false;
  }

  DIR *d = fdopendir(dirfd);
  if (!d) {
    utils::get_logger()->error("safe_chown_path: fdopendir failed: {}",
                               strerror(errno));
    close(dirfd);
    return false;
  }

  struct dirent *entry;
  while ((entry = readdir(d)) != nullptr) {
    if (entry->d_name[0] == '.' &&
        (entry->d_name[1] == '\0' ||
         (entry->d_name[1] == '.' && entry->d_name[2] == '\0'))) {
      continue;
    }

    int fd = -1;
    int retries = 0;
    while (retries < 3) {
      fd = openat(dirfd, entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd >= 0 || errno != EINTR)
        break;
      retries++;
    }
    if (fd < 0) {
      if (errno == ELOOP) {
        if (fchownat(dirfd, entry->d_name, uid, gid, AT_SYMLINK_NOFOLLOW) !=
            0) {
          utils::get_logger()->warn("safe_chown_path: lchown {} failed: {}",
                                    entry->d_name, strerror(errno));
        }
        continue;
      }
      utils::get_logger()->warn("safe_chown_path: openat {} failed: {}",
                                entry->d_name, strerror(errno));
      continue;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
      close(fd);
      utils::get_logger()->warn("safe_chown_path: fstat {} failed: {}",
                                entry->d_name, strerror(errno));
      continue;
    }

    bool needs_chown = (st.st_uid != uid || st.st_gid != gid);
    if (S_ISDIR(st.st_mode)) {
      // chown the directory itself before recursing into it
      if (needs_chown) {
        if (fchown(fd, uid, gid) != 0) {
          utils::get_logger()->warn("safe_chown_path: fchown dir {} failed: {}",
                                    entry->d_name, strerror(errno));
        }
      }
      if (!chown_recursive_fd(fd, uid, gid, depth + 1)) {
        closedir(d);
        return false;
      }
    } else {
      if (needs_chown) {
        if (fchown(fd, uid, gid) != 0) {
          utils::get_logger()->warn("safe_chown_path: fchown {} failed: {}",
                                    entry->d_name, strerror(errno));
        }
      }
      close(fd);
    }
  }

  closedir(d);
  return true;
}

// FD-based recursive chmod to strip setuid/setgid bits without following
// symlinks. Uses fchmodat(AT_SYMLINK_NOFOLLOW) so symlinks are chmod'ed
// directly, preventing symlink traversal attacks.  Regular files/dirs use
// fchmod.
static bool chmod_recursive_fd(int dirfd, mode_t clear_bits) {
  DIR *d = fdopendir(dirfd);
  if (!d) {
    utils::get_logger()->error("chmod_recursive_fd: fdopendir failed: {}",
                               strerror(errno));
    close(dirfd);
    return false;
  }

  struct dirent *entry;
  while ((entry = readdir(d)) != nullptr) {
    if (entry->d_name[0] == '.' &&
        (entry->d_name[1] == '\0' ||
         (entry->d_name[1] == '.' && entry->d_name[2] == '\0'))) {
      continue;
    }

    int fd = -1;
    int retries = 0;
    while (retries < 3) {
      fd = openat(dirfd, entry->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      if (fd >= 0 || errno != EINTR)
        break;
      retries++;
    }
    if (fd < 0) {
      if (errno == ELOOP) {
        mode_t link_mode = 0777;
        struct stat link_st;
        if (fstatat(dirfd, entry->d_name, &link_st, AT_SYMLINK_NOFOLLOW) == 0) {
          link_mode = link_st.st_mode;
        }
        mode_t new_mode = link_mode & ~clear_bits;
        if (fchmodat(dirfd, entry->d_name, new_mode, AT_SYMLINK_NOFOLLOW) !=
            0) {
          utils::get_logger()->warn(
              "chmod_recursive_fd: fchmodat symlink {} failed: {}",
              entry->d_name, strerror(errno));
        }
        continue;
      }
      if (errno == ENOTDIR || errno == ENOENT) {
        continue;
      }
      utils::get_logger()->warn("chmod_recursive_fd: openat {} failed: {}",
                                entry->d_name, strerror(errno));
      continue;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
      close(fd);
      utils::get_logger()->warn("chmod_recursive_fd: fstat {} failed: {}",
                                entry->d_name, strerror(errno));
      continue;
    }

    mode_t new_mode = st.st_mode & ~clear_bits;
    if (S_ISDIR(st.st_mode)) {
      if (fchmod(fd, new_mode) != 0) {
        utils::get_logger()->warn(
            "chmod_recursive_fd: fchmod dir {} failed: {}", entry->d_name,
            strerror(errno));
      }
      if (!chmod_recursive_fd(fd, clear_bits)) {
        closedir(d);
        return false;
      }
    } else {
      if (fchmod(fd, new_mode) != 0) {
        utils::get_logger()->warn("chmod_recursive_fd: fchmod {} failed: {}",
                                  entry->d_name, strerror(errno));
      }
      close(fd);
    }
  }

  closedir(d);
  return true;
}

// Recursively changes ownership of a path using fd-based traversal.
// Uses O_NOFOLLOW at every level to detect and skip symlinks, preventing
// TOCTOU attacks where an attacker replaces a directory entry with a symlink
// pointing outside the subtree between readdir() and chown().  The root
// directory is also opened with O_NOFOLLOW so the entry point itself cannot
// be a symlink.  After ownership transfer, setuid/setgid bits are stripped.
static bool safe_chown_path(const fs::path &p, const std::string &owner) {
  struct passwd *pw = getpwnam(owner.c_str());
  if (!pw) {
    utils::get_logger()->error("safe_chown_path: user '{}' not found", owner);
    return false;
  }

  int rootfd = open(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
  if (rootfd < 0) {
    if (errno == ENOTDIR || errno == ELOOP) {
      return safe_chown_single(p, pw->pw_uid, pw->pw_gid);
    }
    utils::get_logger()->error("safe_chown_path: open({}) failed: {}",
                               p.string(), strerror(errno));
    return false;
  }

  if (!chown_recursive_fd(rootfd, pw->pw_uid, pw->pw_gid)) {
    return false;
  }

  int topfd = open(p.c_str(), O_RDONLY | O_DIRECTORY);
  if (topfd >= 0) {
    if (fchown(topfd, pw->pw_uid, pw->pw_gid) != 0) {
      utils::get_logger()->error("safe_chown_path: fchown root {} failed: {}",
                                 p.string(), strerror(errno));
      close(topfd);
      return false;
    }
    close(topfd);
  }

  int chmodfd = open(p.c_str(), O_RDONLY | O_DIRECTORY);
  if (chmodfd >= 0) {
    mode_t clear_bits = S_ISUID | S_ISGID;
    struct stat root_st;
    if (fstat(chmodfd, &root_st) == 0) {
      mode_t new_root_mode = root_st.st_mode & ~clear_bits;
      if (fchmod(chmodfd, new_root_mode) != 0) {
        utils::get_logger()->warn("safe_chown_path: fchmod root {} failed: {}",
                                  p.string(), strerror(errno));
      }
    }
    if (!chmod_recursive_fd(chmodfd, clear_bits)) {
      utils::get_logger()->warn(
          "safe_chown_path: chmod_recursive_fd failed for {}", p.string());
    }
  }
  return true;
}

int cmd_mkdir(const std::string &path, const std::string &ai_user,
              bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror mkdir requires root privileges" << std::endl;
    return 1;
  }

  if (!utils::validate_username(ai_user)) {
    std::cerr << "Invalid ai_user name: " << ai_user << std::endl;
    return 1;
  }

  std::string main_user = utils::get_effective_username();
  if (!validate_ai_user_ownership(ai_user, main_user, ctx.config.user.prefix)) {
    std::cerr << "ai_user '" << ai_user << "' does not belong to user '"
              << main_user << "'" << std::endl;
    return 1;
  }

  auto dir_path_opt = core::PathResolver::resolve(path);
  if (!dir_path_opt) {
    std::cerr << "Invalid path: " << path << std::endl;
    return 1;
  }
  fs::path dir_path = *dir_path_opt;

  if (!utils::is_path_allowed(dir_path, main_user,
                              ctx.config.user.allowed_bases)) {
    std::cerr << "Path not allowed: " << dir_path.string() << std::endl;
    return 1;
  }

  std::error_code ec;
  if (!fs::exists(dir_path, ec)) {
    if (!security::safe_create_directories(dir_path)) {
      std::cerr << "Failed to create directory: " << dir_path.string()
                << std::endl;
      return 1;
    }
  }

  if (!ctx.graft->grant_write_access(dir_path, ai_user)) {
    std::cerr << "Failed to grant write access" << std::endl;
    return 1;
  }

  if (verbose) {
    std::cout << "Granted write access: " << dir_path.string() << " -> "
              << ai_user << std::endl;
  }
  return 0;
}

int cmd_touch(const std::string &path, const std::string &ai_user,
              bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror touch requires root privileges" << std::endl;
    return 1;
  }

  if (!utils::validate_username(ai_user)) {
    std::cerr << "Invalid ai_user name: " << ai_user << std::endl;
    return 1;
  }

  std::string main_user = utils::get_effective_username();
  if (!validate_ai_user_ownership(ai_user, main_user, ctx.config.user.prefix)) {
    std::cerr << "ai_user '" << ai_user << "' does not belong to user '"
              << main_user << "'" << std::endl;
    return 1;
  }

  auto file_path_opt = core::PathResolver::resolve(path);
  if (!file_path_opt) {
    std::cerr << "Invalid path: " << path << std::endl;
    return 1;
  }
  fs::path file_path = *file_path_opt;

  if (!utils::is_path_allowed_no_system_check(file_path, main_user,
                                              ctx.config.user.allowed_bases)) {
    std::cerr << "Path not allowed: " << file_path.string() << std::endl;
    return 1;
  }

  // If path is an existing directory, recursively chown all contents
  std::error_code dir_ec;
  if (fs::is_directory(file_path, dir_ec) && !dir_ec) {
    if (!safe_chown_path(file_path, ai_user)) {
      std::cerr << "Failed to recursively set ownership for " << ai_user
                << std::endl;
      return 1;
    }
    if (verbose) {
      std::cout << "Recursively set ownership: " << file_path.string()
                << " (owner: " << ai_user << ")" << std::endl;
    }
    return 0;
  }

  // Single file: create if not exists, then chown
  if (!fs::exists(file_path)) {
    std::error_code ec;
    fs::path parent = file_path.parent_path();
    if (!parent.empty() && !fs::exists(parent)) {
      if (!utils::is_path_allowed_no_system_check(
              parent, main_user, ctx.config.user.allowed_bases)) {
        std::cerr << "Parent path not allowed: " << parent.string()
                  << std::endl;
        return 1;
      }
      if (!security::safe_create_directories(parent)) {
        std::cerr << "Failed to create parent directory: " << parent.string()
                  << std::endl;
        return 1;
      }
    }
    int fd =
        open(file_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
      std::cerr << "Failed to create file: " << file_path.string() << std::endl;
      return 1;
    }
    close(fd);
  }

  if (!safe_chown_file(file_path, ai_user)) {
    std::cerr << "Failed to set ownership for " << ai_user << std::endl;
    return 1;
  }

  if (verbose) {
    std::cout << "Created file: " << file_path.string()
              << " (owner: " << ai_user << ")" << std::endl;
  }
  return 0;
}

int cmd_frz(const std::string &file_path, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror frz requires root privileges" << std::endl;
    return 1;
  }

  auto resolved_opt = core::PathResolver::resolve(file_path);
  if (!resolved_opt) {
    std::cerr << "Invalid path: " << file_path << std::endl;
    return 1;
  }
  fs::path file = *resolved_opt;

  std::string main_user = utils::get_effective_username();

  // Check path is allowed
  if (!utils::is_path_allowed(file, main_user, ctx.config.user.allowed_bases)) {
    std::cerr << "Path not allowed: " << file.string() << std::endl;
    return 1;
  }

  // Check file exists
  std::error_code ec;
  if (!fs::exists(file, ec)) {
    std::cerr << "File does not exist: " << file.string() << std::endl;
    return 1;
  }

  // Must be a regular file (not symlink, not directory)
  struct stat st;
  if (lstat(file.c_str(), &st) != 0) {
    std::cerr << "Cannot stat file: " << file.string() << std::endl;
    return 1;
  }
  if (S_ISLNK(st.st_mode)) {
    std::cerr << "Cannot freeze a symlink: " << file.string() << std::endl;
    return 1;
  }
  if (S_ISDIR(st.st_mode)) {
    std::cerr << "Cannot freeze a directory: " << file.string() << std::endl;
    return 1;
  }
  if (!S_ISREG(st.st_mode)) {
    std::cerr << "Not a regular file: " << file.string() << std::endl;
    return 1;
  }

  // Detect file owner
  std::string owner = core::PathResolver::detect_owner_user(file);
  if (owner.empty()) {
    std::cerr << "Cannot determine file owner: " << file.string() << std::endl;
    return 1;
  }

  // Owner must be an ai-user belonging to main_user
  if (!validate_ai_user_ownership(owner, main_user, ctx.config.user.prefix)) {
    std::cerr << "File owner '" << owner << "' is not an ai-user of '"
              << main_user << "'" << std::endl;
    return 1;
  }

  // Resolve main user's uid/gid
  struct passwd *main_pw = getpwnam(main_user.c_str());
  if (!main_pw) {
    std::cerr << "Cannot resolve main user: " << main_user << std::endl;
    return 1;
  }

  // Open with O_NOFOLLOW for TOCTOU safety (re-stat after lstat validation)
  int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ELOOP) {
      std::cerr << "File replaced with symlink: " << file.string() << std::endl;
    } else {
      std::cerr << "Cannot open file: " << file.string() << " - "
                << strerror(errno) << std::endl;
    }
    return 1;
  }

  // Double-check: verify it's still a regular file (TOCTOU guard)
  struct stat fd_st;
  if (fstat(fd, &fd_st) != 0 || !S_ISREG(fd_st.st_mode)) {
    close(fd);
    std::cerr << "File is no longer a regular file: " << file.string()
              << std::endl;
    return 1;
  }

  // chown to main_user:main_user_group
  if (fchown(fd, main_pw->pw_uid, main_pw->pw_gid) != 0) {
    close(fd);
    std::cerr << "Failed to change owner to " << main_user << ": "
              << strerror(errno) << std::endl;
    return 1;
  }

  // chmod to 644 (rw-r--r--)
  if (fchmod(fd, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH) != 0) {
    close(fd);
    std::cerr << "Failed to set permissions to 644: " << strerror(errno)
              << std::endl;
    return 1;
  }

  close(fd);

  if (verbose) {
    std::cout << "❄️ Froze: " << file.string() << " (" << owner << " -> "
              << main_user << ", 644)" << std::endl;
  } else {
    std::cout << "❄️" << std::endl;
  }
  return 0;
}

int cmd_cp(const std::string &src, const std::string &dst, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror cp requires root privileges" << std::endl;
    return 1;
  }

  std::string main_user = utils::get_effective_username();

  auto src_path_opt = core::PathResolver::resolve(src);
  if (!src_path_opt || !fs::exists(*src_path_opt)) {
    std::cerr << "Source does not exist: " << src << std::endl;
    return 1;
  }
  fs::path src_path = *src_path_opt;

  auto dst_path_opt = core::PathResolver::resolve(dst);
  if (!dst_path_opt) {
    std::cerr << "Invalid destination path: " << dst << std::endl;
    return 1;
  }
  fs::path dst_path = *dst_path_opt;

  if (!utils::is_path_allowed(dst_path, main_user,
                              ctx.config.user.allowed_bases)) {
    std::cerr << "Destination path not allowed: " << dst_path.string()
              << std::endl;
    return 1;
  }

  if (!utils::is_path_allowed(src_path, main_user,
                              ctx.config.user.allowed_bases)) {
    std::cerr << "Source path not allowed: " << src_path.string() << std::endl;
    return 1;
  }

  // --- Dual ai-user detection ---
  // Detect ai-user from source path (file itself and its parent directory)
  std::string src_ai_user = core::PathResolver::detect_ai_user_from_path(
      src_path, main_user, ctx.config.user.prefix);
  if (src_ai_user.empty()) {
    src_ai_user = core::PathResolver::detect_ai_user_from_path(
        src_path.parent_path(), main_user, ctx.config.user.prefix);
  }
  if (src_ai_user.empty()) {
    std::string src_owner = core::PathResolver::detect_owner_user(src_path);
    if (!src_owner.empty() &&
        validate_ai_user_ownership(src_owner, main_user,
                                   ctx.config.user.prefix)) {
      src_ai_user = src_owner;
    }
  }

  // Detect ai-user from destination path (path components first, then
  // stat-based)
  std::string dst_ai_user = core::PathResolver::detect_ai_user_from_path(
      dst_path, main_user, ctx.config.user.prefix);
  if (dst_ai_user.empty() && fs::is_directory(dst_path)) {
    std::string dir_owner = core::PathResolver::detect_owner_user(dst_path);
    if (!dir_owner.empty() &&
        validate_ai_user_ownership(dir_owner, main_user,
                                   ctx.config.user.prefix)) {
      dst_ai_user = dir_owner;
    }
  }

  // --- Source ai-user security check ---
  if (!src_ai_user.empty()) {
    if (!validate_ai_user_ownership(src_ai_user, main_user,
                                    ctx.config.user.prefix)) {
      std::cerr << "Source belongs to ai-user '" << src_ai_user
                << "' which does not belong to user '" << main_user << "'"
                << std::endl;
      return 1;
    }
  }

  // --- Destination ai-user security check ---
  if (!dst_ai_user.empty()) {
    if (!validate_ai_user_ownership(dst_ai_user, main_user,
                                    ctx.config.user.prefix)) {
      std::cerr << "Destination ai-user '" << dst_ai_user
                << "' does not belong to user '" << main_user << "'"
                << std::endl;
      return 1;
    }
  }

  // --- Determine chown target ---
  // Same logic as cmd_mv: A=dst_ai, B=dst_ai, C=main_user, D=rejected, E=none
  bool need_chown = false;
  std::string chown_user;

  if (!dst_ai_user.empty()) {
    need_chown = true;
    chown_user = dst_ai_user;
  } else if (!src_ai_user.empty()) {
    need_chown = true;
    chown_user = main_user;
  }

  // FIX(issue-381129d7): When running as root but neither src nor dst
  // involves a known ai-user (e.g. raise-issue sending a reminder to a
  // regular-user project's issues/ directory), we must still chown the
  // copied file to the destination directory's owner.  Without this, the
  // file would remain as root:root and be unreadable by the intended user.
  fs::path copied_path =
      fs::is_directory(dst_path) ? dst_path / src_path.filename() : dst_path;
  if (!need_chown) {
    fs::path dir_to_check =
        fs::is_directory(dst_path) ? dst_path : dst_path.parent_path();
    struct stat dir_st;
    if (stat(dir_to_check.c_str(), &dir_st) == 0) {
      // Only apply chown when the destination dir is owned by a real
      // (non-root) user — root-owned dirs keep the implicit root ownership.
      if (dir_st.st_uid != 0) {
        struct passwd *pw = getpwuid(dir_st.st_uid);
        if (pw) {
          chown_user = pw->pw_name;
          need_chown = true;
        }
      }
    }
  }

  // FIX(issue-381129d7): Use 0022 instead of 0077 so that cp creates files
  // with mode 0644 (rw-r--r--) instead of 0600 (rw-------).  The previous
  // 0077 umask made files readable only by root, breaking any cross-user
  // notification flow that depends on am cp.
  mode_t old_umask = umask(0022);
  auto cp_result = utils::exec_safe({"cp", "-rP", "--no-preserve=mode",
                                     src_path.string(), dst_path.string()});
  if (cp_result.exit_code != 0) {
    umask(old_umask);
    std::cerr << "Copy failed: " << cp_result.stderr_output << std::endl;
    return 1;
  }

  if (need_chown) {
    if (!safe_chown_path(copied_path, chown_user)) {
      umask(old_umask);
      std::cerr << "Failed to set ownership for " << chown_user << std::endl;
      return 1;
    }
  }

  // FIX(issue-381129d7): Guarantee consistent permissions after copy.  Even
  // with umask(0022), the result depends on the source mode (src & ~0022).
  // For sources that were already restrictive (e.g. 0600) the destination
  // would still be 0600.  This explicit chmod normalises the result to
  // 0644 (files) / 0755 (directories), matching the conventional
  // user-readable layout that other project files follow.
  if (!chmod_copied_path_recursive(copied_path)) {
    umask(old_umask);
    std::cerr << "Failed to set permissions on copied path: "
              << copied_path.string() << std::endl;
    return 1;
  }
  umask(old_umask);

  if (verbose) {
    if (need_chown) {
      std::cout << "Copied: " << src_path.string() << " -> "
                << dst_path.string() << " (owner: " << chown_user << ")"
                << std::endl;
    } else {
      std::cout << "Copied: " << src_path.string() << " -> "
                << dst_path.string() << std::endl;
    }
  }
  return 0;
}

int cmd_mv(const std::string &src, const std::string &dst, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror mv requires root privileges" << std::endl;
    return 1;
  }

  std::string main_user = utils::get_effective_username();

  auto src_path_opt = core::PathResolver::resolve(src);
  if (!src_path_opt || !fs::exists(*src_path_opt)) {
    std::cerr << "Source does not exist: " << src << std::endl;
    return 1;
  }
  fs::path src_path = *src_path_opt;

  auto dst_path_opt = core::PathResolver::resolve(dst);
  if (!dst_path_opt) {
    std::cerr << "Invalid destination path: " << dst << std::endl;
    return 1;
  }
  fs::path dst_path = *dst_path_opt;

  if (!utils::is_path_allowed(dst_path, main_user,
                              ctx.config.user.allowed_bases)) {
    std::cerr << "Destination path not allowed: " << dst_path.string()
              << std::endl;
    return 1;
  }

  if (!utils::is_path_allowed(src_path, main_user,
                              ctx.config.user.allowed_bases)) {
    std::cerr << "Source path not allowed: " << src_path.string() << std::endl;
    return 1;
  }

  // --- Dual ai-user detection ---
  // Detect ai-user from source path (file itself and its parent directory)
  std::string src_ai_user = core::PathResolver::detect_ai_user_from_path(
      src_path, main_user, ctx.config.user.prefix);
  if (src_ai_user.empty()) {
    src_ai_user = core::PathResolver::detect_ai_user_from_path(
        src_path.parent_path(), main_user, ctx.config.user.prefix);
  }
  // If still empty, try stat-based owner detection
  if (src_ai_user.empty()) {
    std::string src_owner = core::PathResolver::detect_owner_user(src_path);
    if (!src_owner.empty() &&
        validate_ai_user_ownership(src_owner, main_user,
                                   ctx.config.user.prefix)) {
      src_ai_user = src_owner;
    }
  }

  // Detect ai-user from destination path (path components first)
  std::string dst_ai_user = core::PathResolver::detect_ai_user_from_path(
      dst_path, main_user, ctx.config.user.prefix);
  // If dst is a directory, the file will be placed inside it — check directory
  // owner via stat
  if (dst_ai_user.empty() && fs::is_directory(dst_path)) {
    std::string dir_owner = core::PathResolver::detect_owner_user(dst_path);
    if (!dir_owner.empty() &&
        validate_ai_user_ownership(dir_owner, main_user,
                                   ctx.config.user.prefix)) {
      dst_ai_user = dir_owner;
    }
  }

  // --- Source ai-user security check ---
  // If src belongs to an ai-user, verify it belongs to the current main-user
  if (!src_ai_user.empty()) {
    if (!validate_ai_user_ownership(src_ai_user, main_user,
                                    ctx.config.user.prefix)) {
      std::cerr << "Source belongs to ai-user '" << src_ai_user
                << "' which does not belong to user '" << main_user << "'"
                << std::endl;
      return 1;
    }
  }

  // --- Destination ai-user security check ---
  if (!dst_ai_user.empty()) {
    if (!validate_ai_user_ownership(dst_ai_user, main_user,
                                    ctx.config.user.prefix)) {
      std::cerr << "Destination ai-user '" << dst_ai_user
                << "' does not belong to user '" << main_user << "'"
                << std::endl;
      return 1;
    }
  }

  // --- Cross main-user leak prevention (Scenario D) ---
  // If src is ai-user and dst is a different ai-user, ensure both belong to
  // same main-user
  if (!src_ai_user.empty() && !dst_ai_user.empty() &&
      src_ai_user != dst_ai_user) {
    // Both have already passed validate_ai_user_ownership against main_user,
    // so they belong to the same main-user. This is safe (Scenario B).
  }

  // --- Determine chown target ---
  // Scenario A: main→ai → chown to dst_ai_user
  // Scenario B: ai→ai (same main) → chown to dst_ai_user
  // Scenario C: ai→main → chown back to main_user
  // Scenario D: cross-main → already rejected above
  // Scenario E: main→main → no chown needed
  bool need_chown = false;
  std::string chown_user;

  if (!dst_ai_user.empty()) {
    // Scenarios A/B: destination is ai-user territory
    need_chown = true;
    chown_user = dst_ai_user;
  } else if (!src_ai_user.empty()) {
    // Scenario C: moving from ai-user to main-user territory
    need_chown = true;
    chown_user = main_user;
  }
  // else: Scenario E, no chown needed

  std::error_code ec;
  fs::rename(src_path, dst_path, ec);
  if (ec) {
    auto cp_result = utils::exec_safe({"cp", "-rP", "--no-preserve=mode",
                                       src_path.string(), dst_path.string()});
    if (cp_result.exit_code != 0) {
      std::cerr << "Copy failed: " << cp_result.stderr_output << std::endl;
      return 1;
    }

    if (need_chown) {
      fs::path chown_target = fs::is_directory(dst_path)
                                  ? dst_path / src_path.filename()
                                  : dst_path;
      if (!safe_chown_path(chown_target, chown_user)) {
        std::cerr << "Failed to set ownership after copy" << std::endl;
        return 1;
      }
    }

    struct stat src_stat;
    if (lstat(src_path.c_str(), &src_stat) != 0) {
      utils::get_logger()->warn("Failed to stat source after copy: {}",
                                strerror(errno));
    } else if (S_ISLNK(src_stat.st_mode)) {
      if (unlink(src_path.c_str()) != 0) {
        utils::get_logger()->warn("Failed to unlink symlink source: {}",
                                  strerror(errno));
      }
    } else if (S_ISDIR(src_stat.st_mode)) {
      int srcfd = open(src_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
      if (srcfd < 0) {
        if (errno == ELOOP) {
          utils::get_logger()->warn(
              "Source became symlink, refusing recursive delete: {}",
              src_path.string());
        } else {
          fs::remove_all(src_path, ec);
          if (ec) {
            utils::get_logger()->warn("Failed to remove source directory: {}",
                                      ec.message());
          }
        }
      } else {
        auto remove_result = fs::remove_all(src_path);
        if (remove_result == static_cast<std::uintmax_t>(-1)) {
          utils::get_logger()->warn("Failed to remove source directory");
        }
        close(srcfd);
      }
    } else {
      if (unlink(src_path.c_str()) != 0) {
        utils::get_logger()->warn("Failed to remove source file: {}",
                                  strerror(errno));
      }
    }

    if (verbose) {
      if (need_chown) {
        std::cout << "Moved (copy+delete): " << src_path.string() << " -> "
                  << dst_path.string() << " (owner: " << chown_user << ")"
                  << std::endl;
      } else {
        std::cout << "Moved (copy+delete): " << src_path.string() << " -> "
                  << dst_path.string() << std::endl;
      }
    }
    return 0;
  }

  if (need_chown) {
    fs::path chown_target =
        fs::is_directory(dst_path) ? dst_path / src_path.filename() : dst_path;
    if (!safe_chown_path(chown_target, chown_user)) {
      utils::get_logger()->error(
          "Rename succeeded but chown failed for {}, attempting rollback",
          chown_target.string());
      std::error_code rollback_ec;
      for (int retry = 0; retry < 3; ++retry) {
        fs::rename(dst_path, src_path, rollback_ec);
        if (!rollback_ec)
          break;
      }
      if (rollback_ec) {
        utils::get_logger()->error("Rollback failed after 3 retries: {} - "
                                   "MANUAL INTERVENTION REQUIRED for {}",
                                   rollback_ec.message(), dst_path.string());
      }
      std::cerr << "Failed to set ownership after atomic rename" << std::endl;
      return 1;
    }
  }

  if (verbose) {
    if (need_chown) {
      std::cout << "Moved (atomic): " << src_path.string() << " -> "
                << dst_path.string() << " (owner: " << chown_user << ")"
                << std::endl;
    } else {
      std::cout << "Moved (atomic): " << src_path.string() << " -> "
                << dst_path.string() << std::endl;
    }
  }
  return 0;
}

// 远端命令唯一构造入口：git safe.directory + cd + 交互 shell。
// 决策输出（_am_remote_cmd）与实际 execv 必须用同一字符串，否则 shell 侧
// eval 的命令与直接执行路径会分叉。单引号转义统一走 utils::shell_escape。
static std::string build_remote_cmd(const std::string &target_path) {
  const std::string quoted = utils::shell_escape(target_path);
  return "git config --global --add safe.directory " + quoted +
         " 2>/dev/null || true; cd " + quoted + " && exec bash -l";
}

// 交互 SSH 连接复用（issue 3a6cfe88）：ControlPath 目录与 socket。
// 目录必须是 euid 所有的真实目录（末端软链接拒绝）且 0700，避免同机其他
// 用户抢占或复用 socket；socket 按 ai_user 隔离。
static fs::path interactive_control_dir(const fs::path &home) {
  return home / ".ssh" / "am-ctl";
}

static fs::path interactive_control_path(const fs::path &home,
                                         const std::string &ai_user) {
  return interactive_control_dir(home) / (ai_user + ".sock");
}

/// 创建/收紧 ControlPath 目录。成功返回空字符串，失败返回原因。
static std::string prepare_control_dir(const fs::path &dir) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  struct stat st{};
  if (::lstat(dir.c_str(), &st) != 0)
    return std::string("stat ") + dir.string() + ": " + strerror(errno);
  if (!S_ISDIR(st.st_mode))
    return "not a directory (or is a symlink): " + dir.string();
  if (st.st_uid != ::geteuid())
    return "not owned by effective user: " + dir.string();
  if ((st.st_mode & 0077) != 0 && ::chmod(dir.c_str(), 0700) != 0)
    return std::string("chmod 0700 ") + dir.string() + ": " + strerror(errno);
  return {};
}

/// 当前进程 euid 的 home（wrapper 经 sudo 后为 /root）。直接 exec ssh 时
/// 复用 socket 必须与执行 ssh 的身份一致，不能用 SUDO_UID 的 home。
static fs::path process_euid_home() {
  const struct passwd *pw = ::getpwuid(::geteuid());
  if (pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/')
    return fs::path(pw->pw_dir);
  return {};
}

// Execute ssh in a forked child process, connecting stdin/stdout/stderr
// directly to the terminal. This replaces the old am.sh ssh -tt wrapper.
static int exec_ssh_interactive(const std::string &ai_user,
                                const std::string &target_path,
                                const std::string &ssh_key,
                                const std::string &known_hosts) {
  const std::string remote_cmd = build_remote_cmd(target_path);

  std::string host = ai_user + "@localhost";

  // Build argv: ssh -tt [ControlMaster options] -i key -o IdentitiesOnly=yes
  // -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile=... user@host
  // remote_cmd
  std::vector<std::string> args_str = {
      "/usr/bin/ssh", "-tt",
      "-o",           "ConnectTimeout=10",
      "-o",           "ConnectionAttempts=1",
      "-o",           "ServerAliveInterval=5",
      "-o",           "ServerAliveCountMax=3",
      "-i",           ssh_key,
      "-o",           "IdentitiesOnly=yes",
      "-o",           "StrictHostKeyChecking=accept-new",
      "-o",           "UserKnownHostsFile=" + known_hosts};
  // 连接复用：同一 AI 用户 60s 内复用一条传输，降低 TCP/认证开销。
  // 注意：复用不减少每次交互 channel 注册的 logind 会话数，会话上界由
  // cmd_cd 的闸门保证（见 core/logind_session.hpp）。
  const fs::path euid_home = process_euid_home();
  if (!euid_home.empty()) {
    const std::string ctl_err =
        prepare_control_dir(interactive_control_dir(euid_home));
    if (ctl_err.empty()) {
      args_str.push_back("-o");
      args_str.push_back("ControlMaster=auto");
      args_str.push_back("-o");
      args_str.push_back("ControlPath=" +
                         interactive_control_path(euid_home, ai_user).string());
      args_str.push_back("-o");
      args_str.push_back("ControlPersist=60");
    } else {
      // 目录不可安全使用：放弃复用，不阻断登录（fail-open 仅限传输层优化）。
      utils::get_logger()->warn("ssh connection reuse disabled: {}", ctl_err);
    }
  }
  args_str.push_back(host);
  args_str.push_back(remote_cmd);

  std::vector<char *> argv;
  argv.reserve(args_str.size() + 1);
  for (auto &a : args_str)
    argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);

  pid_t pid = ::fork();
  if (pid < 0) {
    std::cerr << "error: fork() failed: " << strerror(errno) << std::endl;
    return 1;
  }

  if (pid == 0) {
    // Child: exec ssh directly. stdin/stdout/stderr are inherited from parent.
    // No $() capture in shell function, so SSH has raw terminal access.
    ::execv("/usr/bin/ssh", argv.data());
    std::cerr << "error: execv(ssh) failed: " << strerror(errno) << std::endl;
    ::_exit(127);
  }

  // Parent: wait for ssh to finish (no timeout — user may stay logged in
  // indefinitely) Interactive SSH sessions have no time limit; let user decide
  // when to exit.
  int status = 0;
  ::waitpid(pid, &status, 0);

  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

// 输出 shell 赋值供 `am init bash` 的函数直接 eval。
// 值用单引号 shell 转义（shell_escape），路径中的引号/空格/美元符均安全；
// 相比 shell 侧调用 python3 解析 JSON，省掉一次解释器启动（实测 ~150ms）。
static void print_shell_decision(const nlohmann::json &j) {
  const std::string action = j.value("action", "");
  std::cout << "_am_action=" << utils::shell_escape(action) << "\n";
  std::cout << "_am_path=" << utils::shell_escape(j.value("path", "")) << "\n";
  // 诊断字段：只在决策为本地 cd 且有可疑情况（平台工作区别名路径未映射到
  // AI 用户）时出现。旧 shell 函数会忽略该字段；新函数把它打印到 stderr，
  // 让「没有切换用户」不再与「切换成功的静默远端会话」难以区分。
  const std::string note = j.value("note", "");
  if (!note.empty()) {
    std::cout << "_am_note=" << utils::shell_escape(note) << "\n";
  }
  if (action == "ssh") {
    std::cout << "_am_user=" << utils::shell_escape(j.value("user", ""))
              << "\n";
    std::cout << "_am_ssh_key=" << utils::shell_escape(j.value("ssh_key", ""))
              << "\n";
    std::cout << "_am_known_hosts="
              << utils::shell_escape(j.value("known_hosts", "")) << "\n";
    std::cout << "_am_remote_cmd="
              << utils::shell_escape(j.value("remote_cmd", "")) << "\n";
    std::cout << "_am_control_path="
              << utils::shell_escape(j.value("control_path", "")) << "\n";
  }
  // 拒绝新建会话（issue 3a6cfe88）：shell 函数把原因打到 stderr 并返回非 0。
  const std::string reason = j.value("reason", "");
  if (!reason.empty())
    std::cout << "_am_reason=" << utils::shell_escape(reason) << "\n";
}

// 目标是否位于平台工作区别名（/ai，或该别名的真实路径）之下。
// 只 lstat 别名本身（根目录下的本地软链接），不 stat 目标：stale bind mount
// 上的 stat 会进入不可中断 D 状态（issue 2026-06-23-stale-mount-d-state）。
static bool path_under_workspace_alias(const fs::path &target) {
  const fs::path alias(core::kWorkspaceAlias);
  if (core::path_is_under(target, alias)) {
    return true;
  }
  std::error_code ec;
  fs::path real = fs::read_symlink(alias, ec);
  if (ec || real.empty()) {
    return false;
  }
  if (real.is_relative()) {
    real = fs::path("/") / real;
  }
  return core::path_is_under(target, real);
}

/// 项目路径 → AI 用户查找结果。`matched_target` 是命中索引/状态的路径形态
/// （原始路径或 `kWorkspaceAlias` 真实路径），供后续 AI 用户路径映射使用。
struct AiUserLookup {
  std::optional<core::UserInfo> state;
  fs::path matched_target;
};

// 项目 → AI 用户：只读本机索引（/var/lib/ai-mirror/projects）、/home 下的
// .am_status 与 /etc/passwd，绝不触碰目标挂载点，因此不存在 stat 挂死风险。
// 平台工作区别名（kWorkspaceAlias，用户日常输入形态）与索引/状态登记的真实
// 路径可能不同；只按输入路径查找会全链 Miss，静默退化为本地 cd。两种形态
// 都查，命中后统一用命中形态做后续映射。
static AiUserLookup lookup_ai_user_for_path(const fs::path &target,
                                            const std::string &main_user) {
  const fs::path alias_target =
      core::PathResolver::resolve_alias_prefix(target, core::kWorkspaceAlias);
  std::vector<fs::path> lookup_targets{target};
  if (alias_target != target) {
    lookup_targets.push_back(alias_target);
  }

  auto find_state_in_ancestors = [](const fs::path &candidate) {
    for (fs::path probe = candidate;
         !probe.empty() && probe != "/" && probe != "/home";
         probe = probe.parent_path()) {
      if (auto hit = core::UserManager::read_state_for_path_no_stat(probe)) {
        return hit;
      }
    }
    return std::optional<core::UserInfo>{};
  };

  AiUserLookup result;
  for (const auto &candidate : lookup_targets) {
    if (auto hit = find_state_in_ancestors(candidate)) {
      result.state = std::move(hit);
      result.matched_target = candidate;
      return result;
    }
  }

  // legacy 布局（home == 项目目录）兜底：一次 passwd 扫描覆盖整条祖先链。
  // 覆盖 `..._<6hex>` 与人类可读 `<prefix><main_user>_<目录名>` 两种历史命名
  // （后者曾由读取项目目录内的 .am_status 命中，零 stat
  // 改造后必须靠名字结构）。
  for (const auto &candidate : lookup_targets) {
    if (auto hit = core::UserManager::find_legacy_ai_user_containing(
            candidate, main_user)) {
      result.state = std::move(hit);
      result.matched_target = candidate;
      return result;
    }
  }

  result.matched_target = target;
  return result;
}

int cmd_cd(const std::string &path, [[maybe_unused]] bool verbose, bool dry_run,
           bool shell_output) {
  std::string main_user = utils::get_effective_username();

  // 纯词法解析：不 stat 任何目标路径。stat 一个 stale BeeGFS bind mount
  // 目标会进入不可中断 D 状态，SIGKILL 与超时都无效（issue
  // 2026-06-23-stale-mount-d-state）。路径不存在时由 shell 的 builtin cd /
  // 远端 cd 报错，正是我们希望的最快失败方式。
  fs::path target = core::PathResolver::resolve_lexical(path, main_user);
  if (target.empty()) {
    std::cerr << "Cannot resolve path: " << path << std::endl;
    return 1;
  }

  std::string target_str = target.string();
  if (!utils::validate_path_no_shell_metachars(target_str)) {
    std::cerr << "Path contains disallowed characters" << std::endl;
    return 1;
  }

  if (target_str == "/") {
    std::cerr << "Path traversal detected: resolves to root directory"
              << std::endl;
    return 1;
  }

  // 项目 → AI 用户查找（只读本机索引/状态/passwd，不 stat 目标）。
  AiUserLookup lookup = lookup_ai_user_for_path(target, main_user);
  std::optional<core::UserInfo> state = std::move(lookup.state);
  const fs::path matched_target = lookup.matched_target;

  if (state) {
    auto config = core::ConfigParser::load_default();
    std::string prefix = config.user.prefix;
    std::string ai_user = state->username;

    // 归属校验：legacy 名字前缀或 .am_status 的 main_user 字段。
    if (!validate_ai_user_ownership(ai_user, main_user, prefix)) {
      std::cerr << "error: invalid AI user: '" << ai_user
                << "' (not managed by '" << main_user << "')" << std::endl;
      return 1;
    }

    // Validate SSH key exists（主用户自己的密钥路径，与项目挂载点无关）。
    std::string ssh_key = config.ssh.key_path.string();
    if (ssh_key.empty()) {
      std::cerr << "error: no SSH key configured" << std::endl;
      return 1;
    }
    std::error_code ec;
    if (!fs::exists(ssh_key, ec) || ec) {
      std::cerr << "error: SSH key missing: " << ssh_key << ". Run 'am update "
                << target_str << "' first." << std::endl;
      return 1;
    }

    // Known hosts file: use main user's ~/.ssh/known_hosts
    std::string known_hosts =
        (fs::path(utils::get_effective_home()) / ".ssh" / "known_hosts")
            .string();

    // 会话闸门（issue 3a6cfe88）：systemd v255 的 logind 会话上限硬编码
    // 8192，打满后整机新登录不再获得会话。am 侧在软上限（一半）即 fail-
    // closed，拒绝新建交互 SSH 会话，保留系统登录与运维余量。
    std::string session_err;
    const unsigned session_count =
        core::count_logind_sessions("/run/systemd/sessions", &session_err);
    if (!session_err.empty()) {
      // 状态未知不拒绝服务；如实告警，由闸门用 0 计数放行。
      utils::get_logger()->warn("Cannot count logind sessions ({}): {}",
                                "/run/systemd/sessions", session_err);
    }
    const bool session_allowed = core::allow_new_interactive_session(
        session_count, core::kLogindSessionSoftLimit);
    // shell 函数以调用者身份执行 ssh，复用 socket 必须落在调用者 home；
    // 直接 exec 路径由 exec_ssh_interactive 用 euid home 另行计算。
    const fs::path caller_home(utils::get_effective_home());
    const std::string control_path =
        caller_home.empty()
            ? std::string{}
            : interactive_control_path(caller_home, ai_user).string();

    if (!session_allowed) {
      const std::string reason = core::session_limit_reason(
          session_count, core::kLogindSessionSoftLimit);
      if (shell_output) {
        nlohmann::json j;
        j["action"] = "ssh-refused";
        j["path"] = target_str;
        j["reason"] = reason;
        j["session_count"] = session_count;
        j["session_limit"] = core::kLogindSessionSoftLimit;
        print_shell_decision(j);
        // 非 0 让 shell 包装层走错误路径：重新执行本命令打印原因，
        // 不 eval 决策、不建立 SSH 连接（验收要求退出码 1）。
        return 1;
      }
      if (dry_run) {
        nlohmann::json j;
        j["action"] = "ssh-refused";
        j["path"] = target_str;
        j["reason"] = reason;
        j["session_count"] = session_count;
        j["session_limit"] = core::kLogindSessionSoftLimit;
        std::cout << j.dump() << std::endl;
        return 1;
      }
      std::cerr << "error: " << reason << std::endl;
      return 1;
    }

    // Convert main user's target path to the path the AI user can access.
    fs::path ai_user_target = core::PathResolver::ai_user_access_path(
        matched_target, state->project_path, state->home_dir, ai_user,
        main_user);
    std::string ai_user_target_str = ai_user_target.string();

    // 远端命令与 exec_ssh_interactive 共用 build_remote_cmd()，保证
    // _am_remote_cmd 与实际执行完全一致。
    const std::string remote_cmd = build_remote_cmd(ai_user_target_str);

    // Dry-run / shell mode: output decision to stdout, do not exec SSH
    if (dry_run || shell_output) {
      nlohmann::json j;
      j["action"] = "ssh";
      j["user"] = ai_user;
      j["path"] = target_str;
      j["ai_user_path"] = ai_user_target_str;
      j["remote_cmd"] = remote_cmd;
      j["ssh_key"] = ssh_key;
      j["known_hosts"] = known_hosts;
      j["control_path"] = control_path;
      j["session_count"] = session_count;
      j["session_limit"] = core::kLogindSessionSoftLimit;
      if (shell_output) {
        print_shell_decision(j);
      } else {
        std::cout << j.dump() << std::endl;
      }
      return 0;
    }

    // Directly execute SSH in a forked child process
    // SSH connects to AI user, user gets interactive shell
    // This is the SSH path — we must fork+exec SSH directly
    return exec_ssh_interactive(ai_user, ai_user_target_str, ssh_key,
                                known_hosts);
  }

  // 未命中任何 AI 项目：本地 cd。
  // 不再做 detect_ai_user_from_path() 兜底 —— 它会对目标做 canonical/stat，
  // 在 stale bind mount 上会挂死；AI home 与 legacy 布局的识别已在
  // read_state_for_path_no_stat() 内以纯本机数据完成。
  {
    nlohmann::json j;
    j["action"] = "cd";
    j["path"] = target_str;
    // 「没有切换用户」此前是完全静默的：本地 cd 与切换成功在终端上无法区分，
    // 用户只能重复报告同一个现象（2026-12-01/02 连续三次）。平台工作区别名
    // /ai 之下的路径未映射到 AI 用户时，把原因写入 note，由 shell 函数打到
    // stderr；别名之外（普通目录）保持静默，避免污染日常 cd。
    if (path_under_workspace_alias(target)) {
      j["note"] = "no AI user is mapped to " + target_str + "; staying as '" +
                  main_user + "' with a local cd";
    }
    if (shell_output) {
      print_shell_decision(j);
    } else {
      std::cout << j.dump() << std::endl;
    }
  }
  return 0;
}

// 在 AI 项目内启动脱离 logind 会话 cgroup 的后台任务（issue 5443fe5f）。
// `am cd` 的 ssh 会话由 pam_systemd 注册，长任务留在 session-*.scope 会让
// 会话永久 closing；本命令由 root 侧创建 transient unit（ai-bg.slice），
// 保留 user@<uid>.service 的 /bin/false 锁定与禁用 linger。
int cmd_bg(const std::string &path, const std::string &command, bool verbose) {
  const std::string main_user = utils::get_effective_username();

  // 与 am cd 相同：纯词法解析，不 stat 目标路径（stale BeeGFS bind mount
  // 上的 stat 会进入不可中断 D 状态）。
  fs::path target = core::PathResolver::resolve_lexical(path, main_user);
  if (target.empty()) {
    std::cerr << "Cannot resolve path: " << path << std::endl;
    return 1;
  }
  const std::string target_str = target.string();
  if (!utils::validate_path_no_shell_metachars(target_str)) {
    std::cerr << "Path contains disallowed characters" << std::endl;
    return 1;
  }
  if (target_str == "/") {
    std::cerr << "Path traversal detected: resolves to root directory"
              << std::endl;
    return 1;
  }

  AiUserLookup lookup = lookup_ai_user_for_path(target, main_user);
  if (!lookup.state) {
    std::cerr << "error: no AI user is mapped to " << target_str << std::endl;
    return 1;
  }

  const auto config = core::ConfigParser::load_default();
  const std::string ai_user = lookup.state->username;
  if (!validate_ai_user_ownership(ai_user, main_user, config.user.prefix)) {
    std::cerr << "error: invalid AI user: '" << ai_user << "' (not managed by '"
              << main_user << "')" << std::endl;
    return 1;
  }

  // uid/gid 以 /etc/passwd 为准，避免 .am_status 与账号库不一致。
  const struct passwd *pw = ::getpwnam(ai_user.c_str());
  if (pw == nullptr) {
    std::cerr << "error: AI user '" << ai_user
              << "' is not present in /etc/passwd" << std::endl;
    return 1;
  }
  const fs::path home = (pw->pw_dir != nullptr && pw->pw_dir[0] == '/')
                            ? fs::path(pw->pw_dir)
                            : fs::path(lookup.state->home_dir);
  fs::path project = lookup.state->project_path;
  if (project.empty()) {
    project = lookup.matched_target;
  }

  const std::string nonce =
      std::to_string(::getpid()) + "-" +
      std::to_string(static_cast<unsigned long long>(
          std::chrono::system_clock::now().time_since_epoch().count()));

  core::BgUnitSpec spec;
  std::string error;
  if (!core::build_bg_unit_spec(ai_user, pw->pw_uid, pw->pw_gid, home, project,
                                command, nonce, &spec, &error)) {
    std::cerr << "error: " << error << std::endl;
    return 1;
  }

  const utils::ShellResult result = utils::exec_safe("systemd-run", spec.argv);
  if (result.timed_out) {
    std::cerr << "error: systemd-run timed out" << std::endl;
    return 1;
  }
  if (result.exit_code != 0) {
    std::cerr << "error: systemd-run failed (exit " << result.exit_code << ")";
    const std::string detail = !result.stderr_output.empty()
                                   ? result.stderr_output
                                   : result.stdout_output;
    if (!detail.empty()) {
      std::cerr << ": " << detail;
    }
    std::cerr << std::endl;
    return 1;
  }

  if (verbose) {
    utils::get_logger()->info("am bg started {} as {} (uid={}) in {}",
                              spec.unit_name, ai_user, pw->pw_uid,
                              project.string());
  }
  std::cout << "started " << spec.unit_name << "\n"
            << "  user: " << ai_user << " (uid=" << pw->pw_uid << ")\n"
            << "  cwd: " << project.string() << "\n"
            << "  logs: journalctl -u " << spec.unit_name << " -f\n";
  return 0;
}

int cmd_list(bool verbose) {
  auto ctx = make_context(verbose);
  auto users = ctx.user_mgr->list_ai_users();

  if (users.empty()) {
    std::cout << "No ai-mirror managed users found." << std::endl;
    return 0;
  }

  std::string main_user = utils::get_effective_username();
  std::string prefix = ctx.config.user.prefix;

  std::cout << "ai-mirror managed users:" << std::endl;
  for (const auto &u : users) {
    if (!is_ai_user_of(u, main_user, prefix))
      continue;
    auto mounts = ctx.graft->list_mounts(u.username);
    std::cout << "  " << u.username << " (uid=" << u.uid
              << ", home=" << u.home_dir << ", mounts=" << mounts.size() << ")"
              << std::endl;
  }
  return 0;
}

int cmd_health([[maybe_unused]] bool verbose) {
  auto ctx = make_context(verbose);
  daemon::HealthCheck hc(ctx.config.user.prefix);
  auto statuses = hc.check_all();

  // Stale mount detection: find mounts not in current config
  // For each ai-user, build configured_targets from config, then check all
  // their mounts against it. Mounts not in any user's config are stale.
  auto users = ctx.user_mgr->list_ai_users();
  std::string main_user = utils::get_effective_username();
  std::string prefix = ctx.config.user.prefix;

  // Build a map: ai-user home -> username (only for current main_user's
  // ai-users)
  std::vector<std::pair<std::string, std::string>> user_home_to_name;
  for (const auto &u : users) {
    if (!is_ai_user_of(u, main_user, prefix))
      continue;
    if (!u.home_dir.empty()) {
      user_home_to_name.emplace_back(u.home_dir, u.username);
    }
  }

  // For each ai-user, build configured_targets set
  std::map<std::string, std::set<std::string>> user_configured_targets;
  for (const auto &[home_dir, username] : user_home_to_name) {
    std::set<std::string> targets;
    for (const auto &spec : ctx.config.mount_specs()) {
      auto source_opt = core::PathResolver::resolve(spec.path.string());
      if (!source_opt)
        continue;
      fs::path source = *source_opt;
      if (!fs::exists(source))
        continue;
      fs::path target = core::PathResolver::to_ai_user_path(
          source, username, main_user, home_dir);
      targets.insert(target.string());
    }
    user_configured_targets[username] = std::move(targets);
  }

  // Get all mounts for each ai-user and check for stale ones
  for (const auto &[home_dir, username] : user_home_to_name) {
    auto user_mounts = ctx.graft->list_mounts(username);
    auto &configured = user_configured_targets[username];

    for (const auto &m : user_mounts) {
      std::string target_str = m.target.string();
      if (!configured.count(target_str)) {
        // This mount is not in current config — mark as stale
        daemon::HealthStatus stale_status;
        stale_status.mount_point = target_str;
        stale_status.healthy = false;
        stale_status.stale = true;
        stale_status.detail =
            "Not in current config (run 'am update' to clean)";
        statuses.push_back(stale_status);
      }
    }
  }

  // Shared read-only view (issue 3c0ef406): each read-only config entry is a
  // single global ro bind under shared_root, and every AI home carries a
  // symlink to it. Health here = bind present + link resolves; per-entity
  // bind mounts are no longer expected for these entries.
  const core::SharedHome shared_view(ctx.config.mount.shared_root,
                                     utils::get_home_dir(main_user));
  if (shared_view.enabled()) {
    const auto sources = shared_read_only_sources(ctx.config);
    std::set<std::string> share_paths;
    for (const auto &source : sources) {
      const fs::path sp = shared_view.share_path_for(source);
      if (sp.empty())
        continue;
      share_paths.insert(sp.string());
      if (core::SharedHome::layer_count(sp) == 0) {
        daemon::HealthStatus s;
        s.mount_point = sp.string();
        s.healthy = false;
        s.stale = true;
        s.detail = "shared view not mounted (run 'am update' or wait for "
                   "am-mount-watch)";
        statuses.push_back(s);
      }
    }
    std::size_t link_ok = 0;
    std::size_t link_bad = 0;
    for (const auto &[home_dir, username] : user_home_to_name) {
      for (const auto &entry : shared_view.plan(home_dir, sources)) {
        std::error_code stat_ec;
        const bool ok = core::SharedHome::is_shared_link(
                            entry.link_path, ctx.config.mount.shared_root) &&
                        fs::exists(entry.link_path, stat_ec) && !stat_ec;
        if (ok) {
          ++link_ok;
          continue;
        }
        ++link_bad;
        daemon::HealthStatus s;
        s.mount_point = entry.link_path.string();
        s.healthy = false;
        s.stale = true;
        s.detail = "shared view link missing (run 'am update <project>' for " +
                   username + ")";
        statuses.push_back(s);
      }
    }
    std::cout << "[INFO] shared view: " << share_paths.size()
              << " mount(s) expected, links ok=" << link_ok
              << " missing=" << link_bad << std::endl;
  }

  // [root.md §2.3] AM home permission check: warn if group write is PRESENT
  // AI user home MUST be 0755 (owner rwx, group/other r-x), NO g+w
  // Main user operates via SSH, not via shared group write permission
  for (const auto &[home_dir, username] : user_home_to_name) {
    struct stat st;
    if (stat(home_dir.c_str(), &st) == 0) {
      if ((st.st_mode & S_IWGRP) != 0) {
        daemon::HealthStatus perm_status;
        perm_status.mount_point = home_dir;
        perm_status.healthy = true; // Not unhealthy, just a warning
        perm_status.stale = false;
        perm_status.detail = "AM home has g+w (violates root.md §2.3, run 'am "
                             "auto-fix-all' to fix)";
        statuses.push_back(perm_status);
      }
    }
  }

  // Mount-table size observability (issue 20261208_mount-overload).
  // The reported regression target after collapsing per-file binds is
  // < 200 mount units on a host running ai-mirror.  This is an advisory
  // warning only — it never unmounts anything.
  {
    std::ifstream mountinfo("/proc/self/mountinfo");
    std::size_t total = 0;
    std::string line;
    while (std::getline(mountinfo, line))
      ++total;
    // [regression-guard] threshold source: server-manager issue
    // c09a76a6-5bd0-4abf-86dd-2ea98aff365e ("... 数量 < 200").
    constexpr std::size_t kMountTableWarnThreshold = 200;
    if (total > kMountTableWarnThreshold) {
      std::cout << "[WARN] mount table has " << total << " entries (> "
                << kMountTableWarnThreshold
                << "); per-file bind mounts likely need collapsing"
                << std::endl;
    } else {
      std::cout << "[INFO] mount table entries: " << total << std::endl;
    }
  }

  if (statuses.empty()) {
    std::cout << "No mounts to check." << std::endl;
    return 0;
  }

  int unhealthy = 0;
  for (const auto &s : statuses) {
    std::string status = s.stale ? "STALE" : (s.healthy ? "OK" : "FAIL");
    std::cout << "[" << status << "] " << s.mount_point << " - " << s.detail
              << std::endl;
    if (!s.healthy)
      unhealthy++;
  }

  // Permission warnings don't affect return code - they're advisory
  // Unhealthy mounts still cause return 1
  return unhealthy > 0 ? 1 : 0;
}

// Forward declaration (defined after cmd_force_destroy)
static bool terminate_user_processes(const std::string &username);

int cmd_force_destroy(const std::string &project_or_user, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror force-destroy requires root privileges"
              << std::endl;
    return 1;
  }

  std::string username = project_or_user;
  std::optional<core::UserInfo> state;
  fs::path resolved_project;
  if (!utils::validate_username(username)) {
    // Try reading from .am_status first (backward compatibility)
    auto proj_opt = core::PathResolver::resolve(project_or_user);
    if (proj_opt) {
      resolved_project = *proj_opt;
      state = core::UserManager::read_state(*proj_opt);
      if (state && !state->username.empty()) {
        username = state->username;
        utils::get_logger()->info(
            "cmd_force_destroy: using username '{}' from .am_status", username);
      } else if (!utils::validate_username(username)) {
        // 用户名随机生成，只能由本机索引回查；旧路径哈希候选由
        // ai_user_home_for_project 内部兜底。
        const std::string candidate =
            core::ai_user_home_for_project(*proj_opt).filename().string();
        if (!candidate.empty() && ctx.user_mgr->user_exists(candidate)) {
          username = candidate;
        }
      }
    }
    // If still not valid, derive from path hash
    if (!utils::validate_username(username)) {
      auto derived = ctx.user_mgr->derive_username(project_or_user);
      if (!derived) {
        std::cerr << "Cannot derive valid username for: " << project_or_user
                  << std::endl;
        return 1;
      }
      username = std::move(*derived);
    }
  }
  if (!ctx.user_mgr->user_exists(username)) {
    std::cerr << "User not found: " << username << std::endl;
    return 1;
  }

  std::string main_user = utils::get_effective_username();
  if (!validate_ai_user_ownership(username, main_user,
                                  ctx.config.user.prefix)) {
    std::cerr << "User '" << username << "' does not belong to '" << main_user
              << "'" << std::endl;
    return 1;
  }

  // Locate the project even when only a username was supplied, so ownership
  // can be returned before the AI user disappears.
  if (!state) {
    auto info = ctx.user_mgr->get_user_info(username);
    if (info) {
      state = core::UserManager::read_state_from_home(info->home_dir);
    }
  }
  if (resolved_project.empty() && state) {
    resolved_project = state->project_path;
  }
  std::string project_owner =
      (state && !state->main_user.empty()) ? state->main_user : main_user;

  utils::get_logger()->warn("Force destroying user: {}", username);

  // Terminate user processes (force-destroy must be aggressive)
  utils::get_logger()->info("Killing processes for user {}", username);
  terminate_user_processes(username);

  // Clear crontab to prevent respawn
  utils::exec_safe({"crontab", "-r", "-u", username});

  daemon::MountCleaner cleaner(ctx.config.user.prefix);
  cleaner.cleanup_for_user(username);

  // Return the project tree to its owner.  The AI user may own files created
  // during its lifetime; without this they become orphaned after userdel.
  if (!resolved_project.empty()) {
    std::error_code ec;
    if (fs::exists(resolved_project, ec)) {
      utils::get_logger()->info("Restoring project ownership to {}: {}",
                                project_owner, resolved_project.string());
      if (!safe_chown_path(resolved_project, project_owner)) {
        utils::get_logger()->warn("Failed to restore project ownership: {}",
                                  resolved_project.string());
      }
    }
  }

  if (!ctx.user_mgr->remove_ai_user(username, true)) {
    std::cerr << "Failed to remove user: " << username << std::endl;
    return 1;
  }

  std::cout << "Destroyed: " << username << std::endl;
  return 0;
}

static bool terminate_user_processes(const std::string &username) {
  auto logger = utils::get_logger();

  /// Round 1: graceful shutdown
  logger->info("Round 1: terminating processes of user {}", username);
  utils::exec_safe({"pkill", "-u", username});
  usleep(1000000); // 1s wait

  /// Check if processes remain
  auto ps_check = utils::exec_safe({"ps", "-u", username, "-o", "pid="});
  bool has_procs = (ps_check.exit_code == 0) && !ps_check.stdout_output.empty();

  if (!has_procs) {
    logger->info("All processes terminated for user {} after round 1",
                 username);
    return true;
  }

  logger->warn("Processes still running for user {}, force killing:\n{}",
               username, ps_check.stdout_output);

  /// Round 2: force kill stubborn processes
  utils::exec_safe({"pkill", "-9", "-u", username});
  usleep(1000000); // 1s wait

  // Final verification
  ps_check = utils::exec_safe({"ps", "-u", username, "-o", "pid="});
  has_procs = (ps_check.exit_code == 0) && !ps_check.stdout_output.empty();

  if (has_procs) {
    logger->warn("Unkillable processes remain for user {}:\n{}", username,
                 ps_check.stdout_output);
    return false;
  }

  logger->info("All processes terminated for user {} after force kill",
               username);
  return true;
}

int cmd_rm(const std::string &project_path, bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    utils::get_logger()->error("ai-mirror rm requires root privileges");
    std::cerr << "ai-mirror rm requires root privileges" << std::endl;
    return 1;
  }

  auto proj_opt = core::PathResolver::resolve(project_path);
  if (!proj_opt) {
    utils::get_logger()->error("Invalid project path: {}", project_path);
    std::cerr << "Invalid project path: " << project_path << std::endl;
    return 1;
  }
  fs::path proj = *proj_opt;

  // Priority 1: read username from .am_status (backward compatibility with old
  // format) Priority 2: derive username using new hash-based naming
  std::string username;
  std::string main_user = utils::get_effective_username();

  auto state = core::UserManager::read_state(proj);
  if (state && !state->username.empty()) {
    username = state->username;
    // Use main_user from state if available (more accurate)
    if (!state->main_user.empty()) {
      main_user = state->main_user;
    }
    utils::get_logger()->info("cmd_rm: using username '{}' from .am_status",
                              username);
  } else {
    // No .am_status.  Resolve the current-layout name from the local index
    // (random hash), falling back to the legacy path-hash name for projects
    // created before the layout change.
    const fs::path current_home = core::ai_user_home_for_project(proj);
    const std::string current_name = current_home.filename().string();
    if (!current_name.empty() && ctx.user_mgr->user_exists(current_name)) {
      username = current_name;
    } else {
      auto derived = ctx.user_mgr->derive_username(proj.string());
      if (!derived) {
        utils::get_logger()->error("Cannot derive AI username for project: {}",
                                   proj.string());
        std::cerr << "Cannot derive AI username for project: " << proj.string()
                  << std::endl;
        return 1;
      }
      username = std::move(*derived);
    }
    utils::get_logger()->info("cmd_rm: derived username '{}' from path hash",
                              username);
  }

  if (!validate_ai_user_ownership(username, main_user,
                                  ctx.config.user.prefix)) {
    utils::get_logger()->error("ai_user '{}' does not belong to user '{}'",
                               username, main_user);
    std::cerr << "ai_user '" << username << "' does not belong to user '"
              << main_user << "'" << std::endl;
    return 1;
  }

  if (!ctx.user_mgr->user_exists(username)) {
    utils::get_logger()->error(
        "AI user not found for project: {} (expected: {})", proj.string(),
        username);
    std::cerr << "AI user not found for project: " << proj.string()
              << std::endl;
    std::cerr << "Expected user: " << username << std::endl;
    return 1;
  }

  auto user_info = ctx.user_mgr->get_user_info(username);
  if (!user_info) {
    utils::get_logger()->error("Failed to get user info: {}", username);
    std::cerr << "Failed to get user info: " << username << std::endl;
    return 1;
  }

  fs::path ai_home(user_info->home_dir);

  utils::get_logger()->info("Removing project: {} (user: {}, home: {})",
                            proj.string(), username, ai_home.string());

  // Step 1: Terminate user processes (must be before unmount)
  utils::get_logger()->info("Step 1: Terminating processes for user {}",
                            username);
  if (!terminate_user_processes(username)) {
    utils::get_logger()->warn(
        "Some processes for user {} could not be killed, attempting userdel "
        "anyway",
        username);
  }

  // Step 1b: Clear user crontab (prevent process restart after kill)
  utils::get_logger()->info("Step 1b: Clearing crontab for user {}", username);
  utils::exec_safe({"crontab", "-r", "-u", username});

  // Step 2: Unmount bind mounts
  utils::get_logger()->info("Step 2: Unmounting bind mounts for {}", username);
  daemon::MountCleaner cleaner(ctx.config.user.prefix);
  int mounts_cleaned = cleaner.cleanup_for_user(username);
  utils::get_logger()->info("Unmounted {} mount(s) for {}", mounts_cleaned,
                            username);

  // Step 3: Remove Linux user (userdel)
  utils::get_logger()->info("Step 3: Removing Linux user {}", username);
  if (!ctx.user_mgr->remove_ai_user(username, false)) {
    std::cerr << "Failed to remove user: " << username << std::endl;
    return 1;
  }
  utils::get_logger()->info("User {} removed from system", username);

  // Step 4: Revoke write access on project directory (before deleting home)
  utils::get_logger()->info("Step 4: Revoking write access on project {}",
                            proj.string());
  if (!ctx.graft->revoke_write_access(proj, username)) {
    utils::get_logger()->warn(
        "Failed to revoke write access for user '{}' on project '{}'", username,
        proj.string());
  } else {
    utils::get_logger()->info("Write access revoked for {} on {}", username,
                              proj.string());
  }

  // Step 4b: Return the project tree to the main user.  Files created or
  // chowned to the AI user during its lifetime must not stay orphaned.
  utils::get_logger()->info("Step 4b: Restoring project ownership to {}",
                            main_user);
  if (!safe_chown_path(proj, main_user)) {
    utils::get_logger()->warn("Failed to restore project ownership: {}",
                              proj.string());
  } else {
    utils::get_logger()->info("Project ownership restored to {}: {}", main_user,
                              proj.string());
  }

  // Step 5: Clean up the AI user home directory.  Legacy layout used the
  // project directory as the home; never delete it (it holds user output).
  utils::get_logger()->info("Step 5: Cleaning up ai-user home: {}",
                            ai_home.string());
  if (core::path_key(ai_home) == core::path_key(proj)) {
    utils::get_logger()->info(
        "Legacy layout (home == project), keeping project directory {}",
        proj.string());
  } else {
    std::error_code ec;
    fs::remove_all(ai_home, ec);
    if (ec) {
      utils::get_logger()->warn("Failed to clean home dir {}: {}",
                                ai_home.string(), ec.message());
    } else {
      utils::get_logger()->info("Removed home directory: {}", ai_home.string());
    }
  }

  // Remove .am_status from project directory
  fs::path status_file = proj / ".am_status";
  if (fs::exists(status_file)) {
    std::error_code ec;
    fs::remove(status_file, ec);
    if (ec) {
      utils::get_logger()->warn("Failed to remove .am_status: {}",
                                ec.message());
    } else {
      utils::get_logger()->info("Removed .am_status from project: {}",
                                proj.string());
    }
  }

  std::cout << "Removed: " << username << std::endl;
  return 0;
}

int cmd_config([[maybe_unused]] bool verbose) {
  auto config = core::ConfigParser::load_default();

  std::cout << "Config file: " << config.config_path.string() << std::endl;
  std::cout << "User prefix: " << config.user.prefix << " (default)"
            << std::endl;

  if (!config.user.allowed_bases.empty()) {
    std::cout << "Allowed bases:" << std::endl;
    for (const auto &b : config.user.allowed_bases) {
      std::cout << "  - " << b.string() << std::endl;
    }
  }

  std::cout << "SSH key type: " << config.ssh.key_type << std::endl;
  std::cout << "SSH key path: " << config.ssh.key_path.string() << std::endl;
  std::cout << "SSH default key: " << config.ssh.ai_default_key.string()
            << std::endl;

  auto mount_specs = config.mount_specs();
  std::cout << "Mount paths (read-only):" << std::endl;
  for (const auto &spec : mount_specs) {
    if (!spec.read_only)
      continue;
    std::cout << "  - " << spec.path.string() << std::endl;
  }
  std::cout << "Mount paths (read-write):" << std::endl;
  for (const auto &spec : mount_specs) {
    if (spec.read_only)
      continue;
    std::cout << "  - " << spec.path.string() << std::endl;
  }
  // 共享只读视图根：read-only 项在此落 1 条全局 ro bind，各 home 内是
  // 指向它的符号链接（空值 = 已禁用，退回每实体 bind）。
  std::cout << "Shared read-only view root: "
            << (config.mount.shared_root.empty()
                    ? std::string("(disabled)")
                    : config.mount.shared_root.string())
            << std::endl;

  if (!config.ai_user.groups.empty()) {
    std::cout << "AI-user groups:" << std::endl;
    for (const auto &g : config.ai_user.groups) {
      std::cout << "  - " << g << std::endl;
    }
  }

  std::cout << "Loaded: " << (config.loaded ? "yes" : "no (using defaults)")
            << std::endl;

  return 0;
}
int cmd_status([[maybe_unused]] bool verbose) {
  auto ctx = make_context(verbose);
  auto users = ctx.user_mgr->list_ai_users();

  if (users.empty()) {
    std::cout << "No ai-mirror managed projects." << std::endl;
    return 0;
  }

  std::string main_user = utils::get_effective_username();
  std::string prefix = ctx.config.user.prefix;
  int unhealthy_count = 0;

  // Shared read-only view (issue 3c0ef406): status is per-link, not per-mount.
  const core::SharedHome shared_view(ctx.config.mount.shared_root,
                                     utils::get_home_dir(main_user));
  const auto shared_sources = shared_read_only_sources(ctx.config);

  for (const auto &u : users) {
    if (!is_ai_user_of(u, main_user, prefix))
      continue;
    std::cout << "Project: " << u.username << std::endl;
    std::cout << "  Home:  " << u.home_dir << std::endl;
    std::cout << "  UID:   " << u.uid << std::endl;
    if (!u.project_path.empty()) {
      std::cout << "  Path:  " << u.project_path << std::endl;
    }
    if (!u.path_hash.empty()) {
      std::cout << "  Hash:  " << u.path_hash << std::endl;
    }

    bool all_healthy = true;

    auto mounts = ctx.graft->list_mounts(u.username);
    if (mounts.empty()) {
      std::cout << "  Mounts: none" << std::endl;
    } else {
      std::cout << "  Mounts:" << std::endl;
      for (const auto &m : mounts) {
        std::string state = m.active ? "active" : "broken";
        std::string mode = m.read_only ? "ro" : "rw";
        std::cout << "    " << m.source.string() << " -> " << m.target.string()
                  << " (" << mode << ", " << state << ")" << std::endl;
        if (!m.active)
          all_healthy = false;
      }
    }

    fs::path key_path = ctx.config.ssh.key_path;
    if (key_path.string().size() >= 2 && key_path.string()[0] == '~' &&
        key_path.string()[1] == '/') {
      key_path =
          fs::path(utils::get_effective_home()) / key_path.string().substr(2);
    }
    std::error_code key_ec, pub_ec;
    bool ssh_ok = fs::exists(key_path, key_ec) &&
                  fs::exists(fs::path(key_path.string() + ".pub"), pub_ec);
    ssh_ok = ssh_ok && !key_ec && !pub_ec;
    std::cout << "  SSH:   " << (ssh_ok ? "ok" : "missing") << std::endl;
    if (!ssh_ok)
      all_healthy = false;

    // 【2026-08-31 issue 修复】fs::exists 无 error_code 重载在权限不足目录
    // 抛 fs::filesystem_error（"status: Permission denied"）→ am status 未捕获
    // 异常崩溃。改用 error_code 重载 + 区分存在性/缺失/权限隔离。
    // 【2026-08-31 回归修复】ai-user 的 .ssh/authorized_keys 为 0600 属主
    // 私有（权限隔离设计），maxx 非属主 stat 必然 EACCES —— 这是【正常隔离】
    // 而非故障，此前误判 unreadable + unhealthy 导致 11/11 全误报。修复：
    // EACCES/EPERM（permission_denied）时判为 private（权限设计正常）不计入
    // unhealthy；仅"真实存在判定下缺失"或"其它错误"才 unhealthy。
    fs::path auth_keys = fs::path(u.home_dir) / ".ssh" / "authorized_keys";
    std::error_code auth_ec;
    bool auth_ok = fs::exists(auth_keys, auth_ec);
    if (auth_ec == std::errc::permission_denied ||
        auth_ec == std::errc::operation_not_permitted) {
      // maxx 无法 stat（权限隔离设计）：无法验证 ≠ 故障，跳过健康判定
      std::cout << "  Auth:  private (owned by " << u.username
                << ", maxx can't read by isolation design)" << std::endl;
    } else if (auth_ec) {
      std::cout << "  Auth:  unreadable (" << auth_ec.message() << ")"
                << std::endl;
      all_healthy = false;
    } else {
      std::cout << "  Auth:  " << (auth_ok ? "ok" : "missing") << std::endl;
      if (!auth_ok)
        all_healthy = false;
    }

    if (mounts.empty())
      all_healthy = false;

    if (!all_healthy)
      unhealthy_count++;

    std::cout << "  Status: " << (all_healthy ? "healthy" : "unhealthy")
              << std::endl;
    std::cout << std::endl;
  }

  // healthy 判定：退出码与输出一致（2026-08-31，避免"报 unhealthy 却 EXIT=0"
  // 的伪成功，供自动化巡检/脚本正确判定）
  return unhealthy_count > 0 ? 1 : 0;
}

int cmd_update(const std::string &path, [[maybe_unused]] bool verbose) {
  auto ctx = make_context(verbose);

  auto target_opt = core::PathResolver::resolve(path);
  if (!target_opt) {
    std::cerr << "Cannot resolve path: " << path << std::endl;
    return 1;
  }
  fs::path proj = *target_opt;
  if (!fs::exists(proj)) {
    std::cerr << "Path does not exist: " << path << std::endl;
    return 1;
  }

  // Helper: extract main_user from AI username ({prefix}{user}_{hash})
  // Returns empty string if format is invalid.
  auto extract_main_user = [&](const std::string &ai_user) -> std::string {
    std::string p = ctx.config.user.prefix;
    if (ai_user.size() <= p.size() + 1)
      return {};
    auto pos = ai_user.find('_', p.size());
    if (pos == std::string::npos)
      return {};
    return ai_user.substr(p.size(), pos - p.size());
  };

  auto state = core::UserManager::read_state(proj);
  if (!state) {
    // read_state already logged the specific error.  Try recovery:
    // if .am_status exists but is corrupted, regenerate it from authoritative
    // sources: /etc/passwd (username/uid/gid), project path (path_hash),
    // /proc/mounts (mount list).
    std::error_code st_ec;
    auto st = fs::status(proj / ".am_status", st_ec);
    if (!st_ec && fs::exists(st)) {
      // Step 1: Find home_dir (parent with .am_status, may be proj itself)
      fs::path home_dir;
      {
        fs::path p2 = proj;
        while (p2.has_parent_path() && p2 != p2.parent_path()) {
          // error_code 重载：父目录链中任一目录无权限时不抛异常（2026-08-31，
          // 与 cmd_status/auth_keys 同类未捕获 filesystem_error 防护）
          std::error_code ec2;
          if (fs::exists(p2 / ".am_status", ec2) && !ec2) {
            home_dir = p2;
            break;
          }
          p2 = p2.parent_path();
        }
      }

      if (home_dir.empty()) {
        std::cerr << "  .am_status exists at " << proj.string()
                  << " but no parent directory has one (walk-up failed)"
                  << std::endl;
      } else {
        // Step 2: Find AI user by home directory in /etc/passwd
        std::string ai_username;
        setpwent();
        while (auto *pw = getpwent()) {
          if (home_dir == fs::path(pw->pw_dir)) {
            ai_username = pw->pw_name;
            break;
          }
        }
        endpwent();

        if (ai_username.empty()) {
          std::cerr << "  No AI user found in /etc/passwd with home="
                    << home_dir.string() << std::endl;
          std::cerr << "  The AI user may have been deleted manually."
                    << std::endl;
          std::cerr << "  Fix: run 'am create " << proj.string()
                    << "' to re-create." << std::endl;
        } else {
          // Step 3: Extract main_user from username format
          std::string main_user = extract_main_user(ai_username);
          if (main_user.empty()) {
            std::cerr << "  AI user '" << ai_username
                      << "' has unexpected format" << std::endl;
            std::cerr << "  Expected: " << ctx.config.user.prefix
                      << "{main_user}_{hash}" << std::endl;
            std::cerr << "  Fix: run 'am create " << proj.string()
                      << "' to re-create." << std::endl;
          } else if (!core::UserManager::rebuild_state(
                         home_dir, ai_username, main_user, proj,
                         ctx.config.user.prefix)) {
            std::cerr << "  Failed to rebuild .am_status for " << ai_username
                      << " (see log for details)" << std::endl;
            std::cerr << "  Fix: run 'am create " << proj.string()
                      << "' to re-create." << std::endl;
          } else {
            utils::get_logger()->info(
                "Recovered .am_status for {} from authoritative sources",
                ai_username);
            state = core::UserManager::read_state(proj);
          }
        }
      }
    }

    // Current layout: the state file lives in /home/ai_<hash> and may be
    // missing or corrupted independently of the project directory.  Rebuild it
    // from the project path, resolving the username from the local index
    // (random hash) with the legacy path-hash candidate as fallback.
    if (!state) {
      fs::path home = core::ai_user_home_for_project(proj);
      std::string ai_username = home.filename().string();
      if (!ai_username.empty() && ctx.user_mgr->user_exists(ai_username)) {
        std::string main_user = utils::get_effective_username();
        if (core::UserManager::rebuild_state(home, ai_username, main_user, proj,
                                             ctx.config.user.prefix)) {
          utils::get_logger()->info("Rebuilt .am_status for {} in {}",
                                    ai_username, home.string());
          state = core::UserManager::read_state(proj);
        }
      }
    }

    if (!state) {
      if (!fs::exists(st)) {
        std::cerr << "Not an ai-mirror project (no .am_status): "
                  << proj.string() << std::endl;
      } else {
        std::cerr << "Cannot recover .am_status for " << proj.string()
                  << std::endl;
      }
      return 1;
    }
  }

  std::string main_user = state->main_user.empty()
                              ? utils::get_effective_username()
                              : state->main_user;

  return do_configure(ctx, *state, proj, main_user);
}

// ============================================================================
// cmd_auto_fix_all: check all mounts and fix unhealthy ones via update
// ============================================================================

// Walk up from a mount target to the AI user home (which holds .am_status)
// and resolve the project path recorded there.  Legacy layout falls back to
// the directory containing .am_status (home == project).
static fs::path find_project_from_mount(const fs::path &mount_target) {
  fs::path p = mount_target;
  while (p.has_parent_path() && p != p.parent_path()) {
    std::error_code ec;
    if (fs::exists(p / ".am_status", ec)) {
      auto state = core::UserManager::read_state(p);
      if (state && !state->project_path.empty()) {
        return fs::path(state->project_path);
      }
      return p;
    }
    p = p.parent_path();
  }
  return {};
}

int cmd_auto_fix_all(bool verbose) {
  auto ctx = make_context(verbose);

  if (!utils::is_root()) {
    std::cerr << "ai-mirror auto-fix-all requires root privileges" << std::endl;
    return 1;
  }

  // Step 0: Unmount definitively stale binds before health_check() runs.
  // These are mounts whose bind source inode was unlinked ("//deleted"), whose
  // reconstructed source no longer exists, or whose home directory was
  // removed (orphaned sandbox).  They cannot be repaired by remounting and
  // would otherwise stay in the kernel mount table forever.
  {
    daemon::MountCleaner cleaner(ctx.config.user.prefix);
    auto stale = cleaner.find_stale_mounts();
    if (!stale.empty()) {
      std::cout << "Found " << stale.size() << " stale mount(s), unmounting."
                << std::endl;
      int cleaned = cleaner.force_cleanup(stale);
      std::cout << "Unmounted " << cleaned << " stale mount(s)." << std::endl;
    }
  }

  // Step 1: Get all unhealthy mounts (including stale mounts with inode
  // mismatch)
  core::Graft graft(ctx.config.user.prefix);
  auto unhealthy = graft.health_check();

  if (unhealthy.empty()) {
    std::cout << "All mounts healthy, nothing to fix." << std::endl;
    return 0;
  }

  std::cout << "Found " << unhealthy.size()
            << " unhealthy mount(s):" << std::endl;
  for (const auto &m : unhealthy) {
    std::cout << "  [FAIL] " << m.target.string() << std::endl;
  }

  // Step 2: Find unique project paths from unhealthy mount targets
  // NOTE: We do NOT unmount unhealthy mounts before fixing.
  // Unmounting first creates a race condition: if cmd_update fails,
  // the mount is already gone with no rollback.
  std::set<fs::path> projects_to_fix;
  for (const auto &m : unhealthy) {
    auto proj = find_project_from_mount(m.target);
    if (!proj.empty()) {
      projects_to_fix.insert(proj);
    } else {
      std::cerr << "Warning: cannot find project for mount target: "
                << m.target.string() << std::endl;
    }
  }

  if (projects_to_fix.empty()) {
    std::cerr << "No projects found to fix." << std::endl;
    return 1;
  }

  // Step 3: Fix each project's mounts via mount-only do_configure
  // [P1-performance] Use mount_only=true to skip SSH/groups/permissions setup.
  // auto-fix-all's sole job is fixing mounts — not reconfiguring the project.
  std::cout << "Fixing " << projects_to_fix.size()
            << " project(s) (mounts only):" << std::endl;
  int failures = 0;
  for (const auto &proj : projects_to_fix) {
    std::cout << "\n=== Fixing mounts for: " << proj.string()
              << " ===" << std::endl;
    auto state = core::UserManager::read_state(proj);
    if (!state) {
      std::error_code st_ec;
      fs::path state_path = core::ai_user_home_for_project(proj) / ".am_status";
      if (!fs::exists(state_path, st_ec)) {
        state_path = proj / ".am_status";
      }
      auto status = fs::status(state_path, st_ec);
      if (st_ec || !fs::exists(status)) {
        std::cerr << "  Skipped (no/inaccessible .am_status): " << proj.string()
                  << std::endl;
      } else {
        std::error_code sz_ec;
        auto sz = fs::file_size(state_path, sz_ec);
        if (sz == 0) {
          std::cerr << "  Skipped (empty .am_status): " << proj.string()
                    << std::endl;
        } else {
          std::cerr << "  Skipped (corrupted .am_status, see log): "
                    << proj.string() << std::endl;
        }
      }
      failures++;
      continue;
    }
    std::string main_user = state->main_user.empty()
                                ? utils::get_effective_username()
                                : state->main_user;
    if (do_configure(ctx, *state, proj, main_user, true) != 0) {
      std::cerr << "Failed to fix mounts for: " << proj.string() << std::endl;
      failures++;
    } else {
      std::cout << "Fixed mounts for: " << proj.string() << std::endl;
    }
  }

  // Step 4: Re-check health after fixes
  std::cout << "\n=== Re-checking health ===" << std::endl;
  graft.invalidate_cache();
  auto remaining = graft.health_check();
  if (remaining.empty()) {
    std::cout << "All mounts healthy after fix." << std::endl;
    return 0;
  }

  std::cout << remaining.size() << " mount(s) still unhealthy:" << std::endl;
  for (const auto &m : remaining) {
    std::cout << "  [FAIL] " << m.target.string() << std::endl;
  }
  return 1;
}

// ============================================================================
// cmd_watch: FTXUI-based real-time monitoring for ai-users
// ============================================================================

namespace {
using namespace ftxui;

// Format memory with auto unit selection
std::string format_memory(unsigned long mb) {
  unsigned long kb = mb * 1024;
  std::ostringstream ss;
  if (kb < 1024) {
    ss << kb << "K";
  } else if (kb < 1024 * 1024) {
    ss << std::fixed << std::setprecision(1) << (kb / 1024.0) << "M";
  } else {
    ss << std::fixed << std::setprecision(2) << (kb / (1024.0 * 1024.0)) << "G";
  }
  return ss.str();
}

// Pad string to fixed width (truncate if too long)
std::string pad_col(const std::string &s, size_t width) {
  if (s.size() >= width)
    return s.substr(0, width);
  return s + std::string(width - s.size(), ' ');
}

// Build FTXUI table from stats (sorted: active users first)
Element render_stats_table(std::vector<daemon::UserStats> stats) {
  // Sort: logged_in users first, then by CPU%
  std::stable_sort(stats.begin(), stats.end(),
                   [](const daemon::UserStats &a, const daemon::UserStats &b) {
                     if (a.logged_in != b.logged_in)
                       return a.logged_in > b.logged_in;
                     return a.cpu_percent > b.cpu_percent;
                   });

  // Column widths: Username=24, CPU%=8, Mem=10, Procs=6, SSH=8
  auto header = hbox({
      text(pad_col("Username", 24)) | bold,
      text(pad_col("CPU%", 8)) | bold,
      text(pad_col("Mem", 10)) | bold,
      text(pad_col("Procs", 6)) | bold,
      text(pad_col("SSH", 8)) | bold,
  });

  std::vector<Element> rows;
  rows.push_back(header);
  rows.push_back(text(std::string(56, '-')) | dim); // underline below header

  size_t row_idx = 0;
  for (const auto &s : stats) {
    std::ostringstream cpu_ss;
    cpu_ss << std::fixed << std::setprecision(1) << s.cpu_percent;

    // CPU color: gradient from gray → green → yellow → red
    Color cpu_color;
    if (s.cpu_percent > 80)
      cpu_color = Color::Red;
    else if (s.cpu_percent > 60)
      cpu_color = Color::OrangeRed1;
    else if (s.cpu_percent > 40)
      cpu_color = Color::Yellow;
    else if (s.cpu_percent > 20)
      cpu_color = Color::Green;
    else if (s.cpu_percent > 5)
      cpu_color = Color::GreenLight;
    else
      cpu_color = Color::GrayLight;

    // Username: bold if active
    auto name_elem = s.logged_in ? text(pad_col(s.username, 24)) | bold
                                 : text(pad_col(s.username, 24));

    // SSH: light green + bold if active
    Element ssh_elem = s.logged_in ? text(pad_col("active", 8)) |
                                         color(Color::GreenLight) | bold
                                   : text(pad_col("no", 8)) | dim;

    rows.push_back(hbox({
        name_elem,
        text(pad_col(cpu_ss.str(), 8)) | color(cpu_color),
        text(pad_col(format_memory(s.memory_mb), 10)),
        text(pad_col(std::to_string(s.process_count), 6)),
        std::move(ssh_elem),
    }));
    row_idx++;

    // Separator every 5 rows for visual grouping
    if (row_idx % 5 == 0 && row_idx < stats.size()) {
      rows.push_back(text(std::string(56, '-')) | dim);
    }
  }

  return vbox(rows) | border;
}
} // anonymous namespace

int cmd_watch(const std::string &watch_path, const std::string &watch_user,
              bool verbose) {
  auto ctx = make_context(verbose);
  std::string main_user = utils::get_effective_username();

  // Resolve optional path filter
  std::optional<std::string> path_filter;
  if (!watch_path.empty()) {
    auto resolved = core::PathResolver::resolve(watch_path);
    if (!resolved) {
      std::cerr << "Invalid path: " << watch_path << std::endl;
      return 1;
    }
    path_filter = resolved->string();
  }

  // Print startup message (for test compatibility)
  std::cout << "Starting ai-mirror watch... Press Ctrl+C to exit.\n";

  auto screen = ScreenInteractive::Fullscreen();

  // Shared state for periodic data refresh
  auto stats = std::make_shared<std::vector<daemon::UserStats>>();
  auto empty_msg = std::make_shared<bool>(true);
  auto refresh_interval = std::make_shared<int>(5); // Default 5 seconds

  // Cached user list — only refresh every 30s to avoid re-reading /etc/passwd
  constexpr auto user_list_ttl = std::chrono::seconds(30);
  auto cached_usernames = std::make_shared<std::vector<std::string>>();
  auto cached_uids = std::make_shared<std::vector<uid_t>>();
  auto last_user_refresh =
      std::make_shared<std::chrono::steady_clock::time_point>();

  // Periodic data refresh via a separate thread
  std::atomic<bool> running{true};
  std::thread refresh_thread([&]() {
    while (running) {
      auto now = std::chrono::steady_clock::now();

      // Refresh user list only every 30 seconds
      bool need_user_refresh =
          !last_user_refresh || (now - *last_user_refresh) >= user_list_ttl;

      if (need_user_refresh) {
        auto users = ctx.user_mgr->list_ai_users();
        std::vector<std::string> usernames;
        std::vector<uid_t> uids;

        for (const auto &u : users) {
          if (is_ai_user_of(u, main_user, ctx.config.user.prefix)) {

            // Filter by user name if provided
            if (!watch_user.empty() && u.username != watch_user) {
              continue;
            }

            // Filter by project path if provided
            if (path_filter) {
              const std::string &project =
                  u.project_path.empty() ? u.home_dir : u.project_path;
              if (project != *path_filter) {
                continue;
              }
            }

            usernames.push_back(u.username);
            uids.push_back(u.uid);
          }
        }

        *cached_usernames = std::move(usernames);
        *cached_uids = std::move(uids);
        *last_user_refresh = now;
      }

      if (cached_usernames->empty()) {
        *empty_msg = true;
        stats->clear();
      } else {
        *empty_msg = false;
        // Single /proc scan + single ps call for all users
        auto uid_stats = daemon::gather_all_uid_stats();
        *stats = daemon::build_user_stats(*cached_usernames, *cached_uids,
                                          uid_stats);
      }

      screen.PostEvent(Event::Custom);

      // Sleep with interrupt check (100ms granularity)
      for (int i = 0; i < *refresh_interval * 10 && running; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  });

  auto renderer = Renderer([&, stats, empty_msg, main_user, refresh_interval] {
    auto now = std::chrono::system_clock::now();
    auto now_c = std::chrono::system_clock::to_time_t(now);
    std::ostringstream time_ss;
    time_ss << std::put_time(std::localtime(&now_c), "%Y-%m-%d %H:%M:%S");

    if (*empty_msg) {
      return vbox({
                 text("No ai-users found for " + main_user) |
                     color(Color::Yellow) | bold | hcenter,
                 text("Create one with: am create <project_path>") | dim |
                     hcenter,
             }) |
             border | flex;
    }

    return vbox({
               hbox({
                   text("ai-mirror watch - " + main_user + "'s ai-users") |
                       bold | color(Color::Cyan),
                   filler(),
                   text("Press q/Esc to exit") | dim,
               }),
               separator(),
               render_stats_table(*stats),
               separator(),
               hbox({
                   text("Refresh: " + std::to_string(*refresh_interval) + "s") |
                       color(Color::Cyan),
                   text(" | "),
                   text(std::to_string(stats->size()) + " users") |
                       color(Color::Cyan),
                   text(" | "),
                   text("Last update: " + time_ss.str()) | color(Color::Cyan),
               }),
           }) |
           border | flex;
  });

  auto component = CatchEvent(renderer, [&](Event event) {
    if (event == Event::Character('q') || event == Event::Escape) {
      screen.Exit();
      return true;
    }
    // FTXUI handles Ctrl+C automatically (cleanup on interrupt)
    return false;
  });

  screen.Loop(component);

  running = false;
  refresh_thread.join();

  // Print exit message (for test compatibility)
  std::cout << "Watch stopped.\n";
  std::cout.flush();

  return 0;
}

// cmd_init: Output shell integration function (zoxide-style)
// Usage: eval "$(am init bash)"
//
// The shell function wraps the `am` binary:
// - For `am cd`: captures stdout, executes cd/ssh as needed
// - For all other commands: passes through to the binary directly
// - Handles newgrp hints
//
// Design: function name = binary name (same as pyenv/fzf)
// - No recursion: function uses absolute path to call binary
// - `am --type` shows diagnostic info
// - `unset -f am` restores raw binary
//
int cmd_init(const std::string &shell, [[maybe_unused]] bool verbose) {
  if (shell != "bash") {
    std::cerr << "error: unsupported shell: " << shell
              << " (only 'bash' is supported)" << std::endl;
    return 1;
  }

  // Output a self-contained shell function.
  // All logic lives in the C++ binary; this function is minimal glue.
  std::cout << R"DELIM(#!/usr/bin/env bash
# am shell integration — generated by 'am init bash'
# Install: add to ~/.bashrc:  eval "$(am init bash)"
#
# This function provides shell-level features that a binary cannot:
#   - 'am cd' local: changes directory in the current shell
#   - 'am cd' remote: SSH to ai-user and cd to target path (via remote_cmd)
#   - 'am --type': shows whether am is a function or binary
#
# Design: function overrides binary (same name). No recursion because
# function uses absolute path to call the wrapper binary.
# Restore binary: unset -f am

_am() {
	local _am_bin="/usr/local/bin/am"
	if [[ ! -x "$_am_bin" ]]; then
		echo "error: am binary not found at $_am_bin" >&2
		return 1
	fi
	# 'cd' never needs sudo: call the implementation binary directly and skip
	# the wrapper's extra exec (~2ms on this host).  ai-mirror-bin enforces the
	# same ai-mirror group gate.  Fall back to the wrapper if it is not beside
	# it (custom PREFIX layout).
	local _am_real_bin="${_am_bin%/*}/ai-mirror-bin"
	[[ -x "$_am_real_bin" ]] || _am_real_bin="$_am_bin"

	# Diagnostic: show what 'am' currently is
	if [[ "${1:-}" == "--type" ]]; then
		echo "am is a shell function (overrides ${_am_bin})"
		echo "  Binary:   ${_am_bin}"
		echo "  Wrapper:  /usr/local/bin/ai-mirror-bin"
		echo "  Remove:   unset -f am"
		return 0
	fi

	# Pass through to binary.
	# For 'cd': two-phase approach — dry-run gets JSON decision, then execute.
	#   No intermediate files, no /tmp/ operations, no stderr markers.
	# For other commands: pass through directly (preserves SSH raw terminal).
	if [[ "$1" == "cd" ]]; then
		# Phase 1+2: 一次调用拿到 shell 赋值并直接 eval（不启动解释器、无临时文件）。
		# 二进制用单引号转义所有值，路径含空格/引号也安全。
		local _am_action _am_path _am_user _am_ssh_key _am_known_hosts _am_remote_cmd _am_note
		local _am_control_path _am_reason
		local _am_shell_out
		_am_shell_out=$("$_am_real_bin" "$@" --dry-run --shell 2>/dev/null)
		local ret=$?

		if [[ $ret -ne 0 ]]; then
			# Binary reported error — re-run without --dry-run to show errors
			"$_am_real_bin" "$@"
			return $?
		fi
		eval "$_am_shell_out"

	if [[ "$_am_action" == "cd" ]]; then
			# 未切换身份时的诊断（仅工作区别名路径未映射到 AI 用户时出现）：
			# 静默本地 cd 无法与切换成功区分，必须让用户看到原因。
			[[ -n "$_am_note" ]] && echo "[am] $_am_note" >&2
			builtin cd "$_am_path" 2>/dev/null
			return 0
		elif [[ "$_am_action" == "ssh-refused" ]]; then
			# logind 会话耗尽保护（issue 3a6cfe88）：到软上限即拒绝新建，
			# 明确报错，不静默降级为无会话登录。
			echo "[am] $_am_reason" >&2
			return 1
		elif [[ "$_am_action" == "ssh" ]]; then
			echo "✨🌟🪄🔮🌀🔮🪄🌟✨"
			# Run SSH directly — raw terminal, no capture.
			# Do NOT use 'exec' (would replace shell, user loses session on exit).
			# Use remote_cmd from binary if available (has correct ai-user path),
			# otherwise construct from path (fallback for old binary)
			if [[ -z "$_am_remote_cmd" ]]; then
				local _am_escaped_path="${_am_path//\'/\'\\\'\'}"
				_am_remote_cmd="git config --global --add safe.directory '${_am_escaped_path}' 2>/dev/null || true; cd '${_am_escaped_path}' && exec bash -l"
			fi
			# 连接复用（issue 3a6cfe88）：同一 AI 用户 60s 内复用一条 SSH
			# 传输，降低 TCP/认证开销。socket 目录必须私有（0700）。
			local -a _am_ctl_opts=()
			if [[ -n "$_am_control_path" ]]; then
				local _am_ctl_dir="${_am_control_path%/*}"
				( umask 077; mkdir -p "$_am_ctl_dir" ) 2>/dev/null
				chmod 700 "$_am_ctl_dir" 2>/dev/null
				_am_ctl_opts=(-o ControlMaster=auto -o ControlPath="$_am_control_path" -o ControlPersist=60)
			fi
			ssh -tt "${_am_ctl_opts[@]}" -i "$_am_ssh_key" \
				-o ConnectTimeout=10 \
				-o ConnectionAttempts=1 \
				-o ServerAliveInterval=5 \
				-o ServerAliveCountMax=3 \
				-o IdentitiesOnly=yes \
				-o UserKnownHostsFile="$_am_known_hosts" \
				-o StrictHostKeyChecking=accept-new \
				"$_am_user@localhost" \
				"$_am_remote_cmd"
			local _am_ssh_ret=$?
			if [[ $_am_ssh_ret -ne 0 ]]; then
				echo "[fail] ssh exited with code $_am_ssh_ret"
			fi
			return $_am_ssh_ret
		else
			echo "[fail] unknown action: $_am_action"
			return 1
		fi
	else
		# Non-cd commands: pass through directly (preserves raw terminal)
		"$_am_bin" "$@"
		return $?
	fi
}

# Override 'am' as a function
am() { _am "$@"; }
export -f am
export -f _am
)DELIM";

  return 0;
}

} // namespace ai_mirror::cli

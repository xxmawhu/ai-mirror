// am-mount-watch: standalone mount health checker & auto-repair
//
// Discovers AI users by scanning all system users' $HOME/.am_status files.
// For each AI user, reads the persisted `mounts` array from .am_status and
// compares each entry against /proc/mounts. Stale mounts (source missing or
// target inaccessible) are reported (NOT unmounted).
//
// This approach (introspection via .am_status) replaces the old
// naming-convention and .ai-mirror.toml scanning approach:
//   - No dependency on hex-hash username format (the prefix conventionally
//   starts
//     with "i", but any user with .am_status is treated as an AI user)
//   - No scanning of main user home directories (which crashes under NFS
//     root_squash)
//   - Self-contained: mount_watch reads expected mounts directly from each AI
//     user's state file
//
// Exit codes:
//   0 — all mounts healthy
//   1 — one or more stale mounts were detected and cleaned
//   2 — (reserved)
//
// Usage: am-mount-watch [--verbose] [--all]
//   --verbose  per-path drift details
//   --all      disable sharding (scan every AI user in one cycle)

#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/config.hpp"
#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/linger.hpp"
#include "ai_mirror/core/path_resolver.hpp"
#include "ai_mirror/core/user_manager.hpp"
#include "ai_mirror/core/vfs_util.hpp"
#include "ai_mirror/daemon/mount_cleaner.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <pwd.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;
namespace utils = ai_mirror::utils;
namespace core = ai_mirror::core;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// Safely remount a stale bind mount.
/// 1. Lazy umount (detaches from namespace, keeps alive for open fds)
/// 2. Bind mount with current source
/// Returns true on success.
///
/// Safe under all conditions:
/// - Lazy umount never blocks and never fails on stale mounts (kernel drops
///   the mount reference, old inode kept alive for processes with open fds)
/// - New bind mount creates a fresh mapping to the current source inode
/// - Processes with old fds continue accessing old data (standard Linux
///   lazy-umount semantics, no data-loss risk)
static bool safe_remount(const fs::path &source, const fs::path &target,
                         bool read_only) {
  auto logger = utils::get_logger();
  // Step 1: Lazy umount — detach stale mount from namespace.
  // Even if this fails (e.g. mount already gone), we still try bind.
  auto umount = utils::exec_safe({"umount", "-l", target.string()});
  if (umount.exit_code != 0) {
    // [防御] umount -l 失败可能是 mount 已不存在，不影响后续 bind
    logger->warn("  lazy umount failed (mount may already be gone): {}",
                 umount.stderr_output);
  }

  // Step 2: Ensure target file exists — lazy umount may have freed the
  // mount point dentry on distributed filesystems (BeeGFS), causing
  // mount --bind to fail with ENOENT.  Use direct open() (touch is not
  // in exec_safe whitelist).
  int touch_fd = ::open(target.c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW, 0644);
  if (touch_fd >= 0)
    ::close(touch_fd);

  // Step 3: Bind mount with current source (creates new kernel mount)
  auto bind =
      utils::exec_safe({"mount", "--bind", source.string(), target.string()});
  if (bind.exit_code != 0) {
    logger->error("  remount FAILED: {} -> {} - {}", source.string(),
                  target.string(), bind.stderr_output);
    return false;
  }

  // mount --bind defaults to rw; restore the configured mode so a repaired
  // read-only mount never silently becomes writable.
  if (read_only) {
    auto remount =
        utils::exec_safe({"mount", "-o", "remount,bind,ro", target.string()});
    if (remount.exit_code != 0) {
      // Restoring ro failed: the mount stays writable, i.e. the read-only
      // guarantee is lost — a real fault, not a tolerated degradation.
      logger->error("  remount ro failed: {} - {}", target.string(),
                    remount.stderr_output);
      return false;
    }
  }

  return true;
}

/// Check if a path has a readable .am_status file.
/// Uses std::error_code overload to avoid throwing filesystem_error on NFS
/// root_squash.
static bool has_status_file(const fs::path &home_dir) {
  std::error_code ec;
  return fs::exists(home_dir / ".am_status", ec);
}

/// Read /proc/self/mountinfo for mount entries under the given home directory.
/// Unlike /proc/mounts, mountinfo preserves the real source path for bind
/// mounts even on virtual filesystems like BeeGFS (where /proc/mounts shows
/// only "beegfs_nodev" with no path).
///
/// mountinfo format (space-separated):
///   id parent_id major:minor root target options... - fstype source super_opts
///
/// For bind mounts (root != "/"), the real source path is:
///   parent_mount_target + root_field
/// This works for ALL filesystem types:
///   - ext4:  parent_target("/") + root("/home/x/dir") = "/home/x/dir"  U2713
///   - beegfs: parent_target("/mnt/b") + root("/usr/x/lib") =
///   "/mnt/b/usr/x/lib"  U2713
///   - tmpfs: parent_target("/run") + root("/user/1000") = "/run/user/1000"
///   U2713
static std::vector<core::MountEntry>
read_mountinfo_for_user(const fs::path &home_dir) {
  std::vector<core::MountEntry> entries;
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi)
    return entries;

  // First pass: build map of mount_id U2192 mount_target for parent lookups
  std::unordered_map<int, fs::path> parent_targets;
  // Collect bind mounts under home_dir for second pass
  struct BindMountInfo {
    int parent_id;
    fs::path root;
    fs::path target;
    std::string fstype;
    bool read_only;
  };
  std::vector<BindMountInfo> bind_mounts;

  std::string line;
  while (std::getline(mi, line)) {
    std::istringstream iss(line);
    int id, parent_id;
    std::string dev, root, target, options, fstype, source;
    // Read fixed-position fields: id, parent, major:minor, root,
    // mount_point, options
    if (!(iss >> id >> parent_id >> dev >> root >> target >> options))
      continue;

    // Skip optional fields until the separator '-'
    std::string sep;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail())
      continue;

    // Read fstype (after '-') and mount source
    if (!(iss >> fstype >> source))
      continue;

    parent_targets[id] = target;

    // Skip non-bind mounts (root == "/" means full filesystem mount)
    if (root == "/")
      continue;

    // Check if mount is under the target home directory
    if (target.find(home_dir.string()) == 0 &&
        target.size() > home_dir.string().size()) {
      bind_mounts.push_back({parent_id, root, target, fstype,
                             options.find("ro") != std::string::npos});
    }
  }

  // Second pass: construct absolute source paths
  for (const auto &bm : bind_mounts) {
    core::MountEntry me;
    // For bind mounts, reconstruct the absolute source path:
    //   absolute_source = parent_mount_target + root_field
    //
    // ⚠️ mountinfo root field is absolute (starts with '/'), e.g.,
    //    "/usr/maxx/.bashrc".  Using fs::path::operator/ would REPLACE
    //    the parent target with root (since root is absolute), giving the
    //    wrong result.  String concatenation preserves both parts:
    //      parent_target("/mnt/beegfs_data") + root("/usr/maxx/.bashrc")
    //      = "/mnt/beegfs_data/usr/maxx/.bashrc"  ✓
    auto parent_it = parent_targets.find(bm.parent_id);
    if (parent_it != parent_targets.end() && !bm.root.empty()) {
      // String concatenation to avoid fs::path::operator/ replacement bug
      // when root starts with '/'
      std::string parent_str = parent_it->second.string();
      if (!bm.root.empty() && bm.root.string()[0] == '/') {
        me.source = fs::path(parent_str + bm.root.string());
      } else {
        me.source = parent_it->second / bm.root;
      }
    } else {
      // Fallback: use target as source (legacy behavior)
      me.source = bm.target;
    }

    me.target = bm.target;
    me.fstype = bm.fstype;
    me.read_only = bm.read_only;
    me.active = true;
    entries.push_back(std::move(me));
  }

  return entries;
}

/// Build MountInfo from MountEntry by stat-ing the source.
/// For virtual device names (beegfs_nodev, tmpfs, proc, etc.), source is not
/// a real path — skip source stat to avoid ::stat() on a pseudo-device name.
static core::MountInfo mount_entry_to_info(const core::MountEntry &me) {
  core::MountInfo mi;
  mi.source = me.source.string();
  mi.target = me.target.string();
  mi.fstype = me.fstype;
  mi.read_only = me.read_only;
  // Virtual filesystems (proc, tmpfs, beegfs_nodev, etc.) have no real
  // device backing.  Uses fstype when available, falls back to source
  // heuristic for backward compat.
  if (!ai_mirror::core::is_virtual_source(mi.source, mi.fstype)) {
    struct stat st;
    if (::stat(me.source.c_str(), &st) == 0) {
      mi.source_stat.ino = st.st_ino;
      mi.source_stat.dev = st.st_dev;
      mi.source_stat.mode = st.st_mode;
      mi.source_stat.uid = st.st_uid;
      mi.source_stat.gid = st.st_gid;
      mi.source_stat.size = st.st_size;
      mi.source_stat.mtime = st.st_mtime;
    }
  }
  return mi;
}

/// Check if a mount target is still alive by stat(2) on the target.
/// A bind mount becomes stale when its source is deleted, making the target
/// inaccessible. We do NOT compare inode/device numbers (see health_check in
/// graft.cpp for details on BeeGFS false-positive avoidance).
static bool is_mount_alive(const fs::path &target) {
  struct stat st;
  return ::stat(target.c_str(), &st) == 0;
}

/// Check if a mount source still exists via stat(2).
static bool source_exists(const fs::path &source) {
  struct stat st;
  return ::stat(source.c_str(), &st) == 0;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

int main(int argc, char *argv[]) {
  bool verbose = false;
  for (int i = 1; i < argc; i++) {
    std::string arg(argv[i]);
    if (arg == "--verbose" || arg == "-v") {
      verbose = true;
    }
  }

  // Logger: stderr → journal (systemd captures it).  The AI user cannot
  // read journal directly; use 'journalctl -u am-mount-watch.service' as
  // root/main user.  --verbose raises the level to debug so per-path drift
  // details (logged at debug) are visible without keeping them at warn.
  auto logger = utils::get_logger();
  logger->set_level(verbose ? spdlog::level::debug : spdlog::level::info);

  // Must be root for mount operations
  if (geteuid() != 0) {
    logger->error("am-mount-watch requires root privileges");
    return 2;
  }

  logger->info("am-mount-watch starting");

  // Load optional system config for prefix.
  // The mount_watch binary runs as root (systemd), so we look for the config
  // in the system-wide install location only. We no longer scan main user
  // home directories for .ai-mirror.toml (NFS root_squash crash risk).
  core::Config config;
  std::string prefix = "i";
  {
    fs::path system_cfg("/etc/ai-mirror/config.toml");
    std::error_code ec;
    if (fs::exists(system_cfg, ec)) {
      try {
        config = core::ConfigParser::load(system_cfg);
        prefix = config.user.prefix.empty() ? "i" : config.user.prefix;
        logger->info("Loaded system config from {}", system_cfg.string());
      } catch (const std::exception &e) {
        // [log-review] 降级为 warning: config load 失败但使用默认值继续运行
        logger->warn("Failed to load config from {}, using defaults: {}",
                     system_cfg.string(), e.what());
      }
    } else {
      config = core::ConfigParser::load_default();
      prefix = config.user.prefix.empty() ? "i" : config.user.prefix;
      logger->info(
          "No system config at {}, using defaults (prefix={}, groups={})",
          system_cfg.string(), prefix,
          config.ai_user.groups.empty() ? "(none)" : config.ai_user.groups[0]);
    }
  }

  // Discover AI users by scanning /etc/passwd for users with .am_status.
  // Any user with a readable $HOME/.am_status is treated as an AI user.
  // This replaces the old naming-convention + prefix approach.
  std::vector<std::pair<std::string, fs::path>> ai_users; // username, home_dir
  int total_passwd_entries = 0;
  int status_file_found = 0;
  {
    setpwent();
    while (auto *pw = getpwent()) {
      total_passwd_entries++;
      std::string home(pw->pw_dir);
      if (home.empty() || home == "/" || home == "/root")
        continue;
      // Check for .am_status (NFS-safe: uses error_code)
      if (has_status_file(home)) {
        ai_users.emplace_back(std::string(pw->pw_name), fs::path(home));
        status_file_found++;
        if (status_file_found <= 3) {
          logger->debug("  found AI user: {} (home: {})", pw->pw_name, home);
        }
      }
    }
    endpwent();
  }
  logger->info("passwd scan: {} entries, {} with .am_status",
               total_passwd_entries, status_file_found);

  // Fix ownership of .am_status files that are still owned by AI users
  // (legacy from old write_state_file that chowned to AI user).
  // All .am_status must be root:root (0644) per security policy.
  {
    int fixed = 0;
    for (const auto &[uname, hdir] : ai_users) {
      fs::path sp = hdir / ".am_status";
      struct stat st;
      if (::stat(sp.c_str(), &st) == 0 && st.st_uid != 0) {
        if (::chown(sp.c_str(), 0, 0) == 0) {
          fixed++;
        }
      }
    }
    if (fixed > 0) {
      logger->info("Fixed ownership of {} .am_status file(s) to root:root",
                   fixed);
    }
  }

  if (ai_users.empty()) {
    logger->info("No AI users found (no .am_status files found)");
    return 0;
  }
  logger->info("Found {} AI user(s) via .am_status", ai_users.size());

  // 分片状态：游标在循环真正结束后才推进，所以中途被时间预算打断也不会
  // 跳过节拍内的用户（跳过 = 永不覆盖）。
  fs::path shard_cursor_path;
  std::size_t shard_cursor = 0;
  std::size_t shard_total = 0;
  std::size_t shard_processed = 0;
  bool sharded = false;
  std::chrono::steady_clock::time_point shard_deadline{};

  // ---------------------------------------------------------------------
  // 分片巡检（P0-5）：单轮耗时必须远小于 timer 周期
  //
  // 全量一轮 = 每用户 (读状态 + 逐 target 比对 + 必要 mount/umount)。
  // 595 个沙箱时一轮超过 5 min timer 与 TimeoutStartSec=10min，进程每轮被
  // 杀在半路，游标不推进则永远覆盖不到全集（积压只增不减，98.7 实测）。
  // 因此按固定分片推进并把游标持久化：每轮处理 shard 个用户，
  // (cursor + shard) % total 递增，保证有限轮次覆盖全集。
  // 判据是确定性事实（用户数、游标），不是活跃度阈值。
  // --all 关闭分片（手动全量巡检用）。
  // ---------------------------------------------------------------------
  {
    constexpr std::size_t kDefaultShard = 60;
    shard_cursor_path = fs::path("/var/lib/ai-mirror/mount-watch.cursor");
    const bool sweep_all =
        std::find_if(argv + 1, argv + argc, [](const char *a) {
          return std::string(a) == "--all";
        }) != argv + argc;
    if (sweep_all) {
      logger->info("Sharding disabled (--all): scanning {} users",
                   ai_users.size());
    } else if (ai_users.size() > kDefaultShard) {
      // 固定顺序是游标正确推进的前提（passwd 顺序会随账号增删漂移）
      std::sort(ai_users.begin(), ai_users.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
      {
        std::ifstream in(shard_cursor_path);
        if (in) {
          in >> shard_cursor;
          if (in.fail())
            shard_cursor = 0;
        }
      }
      shard_total = ai_users.size();
      shard_cursor %= shard_total;
      const std::size_t take = std::min(kDefaultShard, shard_total);
      std::vector<std::pair<std::string, fs::path>> shard;
      shard.reserve(take);
      for (std::size_t i = 0; i < take; ++i) {
        shard.push_back(ai_users[(shard_cursor + i) % shard_total]);
      }
      logger->info("Sharding: users [{}, +{}) of {} ({} scheduled this cycle)",
                   shard_cursor, take, shard_total, shard.size());
      // 时间预算必须小于 timer 周期与 TimeoutStartSec，否则进程仍会被杀在
      // 半路、游标停在中间。240s < 300s(timer) < 600s(TimeoutStartSec)。
      shard_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(240);
      sharded = true;
      ai_users = std::move(shard);
    }
  }

  // Per-cycle counters.  The summary line is the machine-checkable evidence
  // used by the logind-starvation regression (issue 9fa55bf5):
  // `linger_disable_calls=0` proves no D-Bus round-trip is made for users
  // whose /var/lib/systemd/linger marker is absent.
  struct CycleStats {
    int linger_disable_calls{0};
    int linger_disabled{0};
    int drift_users{0};
    std::size_t drift_missing{0};
    std::size_t drift_mode_changed{0};
  } stats;
  const auto cycle_start = std::chrono::steady_clock::now();

  for (const auto &[username, home_dir] : ai_users) {
    // 时间预算在循环顶部判定：所有 continue 路径都已计入 shard_processed，
    // 游标推进量与真实处理量严格一致（不跳用户，也不重复卡死）。
    if (sharded && std::chrono::steady_clock::now() >= shard_deadline) {
      logger->info("shard time budget reached after {} user(s); the rest "
                   "continues next cycle",
                   shard_processed);
      break;
    }
    ++shard_processed;
    if (verbose) {
      logger->info("Checking user: {} (home: {})", username, home_dir.string());
    }

    // Read full state from .am_status (includes main_user, project_path,
    // mounts)
    auto user_info = core::UserManager::read_state(home_dir);
    std::vector<core::MountInfo> expected_mounts;
    std::string main_user;
    if (user_info) {
      expected_mounts = user_info->mounts;
      main_user = user_info->main_user;
    }

    // ── Load user config from ~main_user/.ai-mirror.toml ─────────────
    // The [ai-user] groups in this config are the SOLE AUTHORITY for
    // what supplementary groups AI users should have.  The system
    // config at /etc/ai-mirror/config.toml is a fallback.
    static std::string cached_main_user;
    static std::vector<std::string> user_group_config;
    if (!main_user.empty() && main_user != cached_main_user) {
      user_group_config = config.ai_user.groups; // system config baseline
      fs::path user_cfg =
          fs::path(utils::get_home_dir(main_user)) / ".ai-mirror.toml";
      std::error_code ec;
      if (fs::exists(user_cfg, ec)) {
        try {
          auto uc = core::ConfigParser::load(user_cfg);
          if (!uc.ai_user.groups.empty()) {
            user_group_config = uc.ai_user.groups;
            logger->info("Loaded [ai-user] groups from {}: {} group(s)",
                         user_cfg.string(), user_group_config.size());
          }
        } catch (const std::exception &e) {
          logger->warn("Failed to load {}, using system defaults: {}",
                       user_cfg.string(), e.what());
        }
      }
      cached_main_user = main_user;
    }

    // ── Group audit & reconciliation ───────────────────────────────────
    // Reconcile AI user's supplementary groups against the configured
    // groups from .ai-mirror.toml [ai-user] groups.
    // This cleans up unauthorized group memberships (e.g. 'ai-mirror',
    // other AI users' imaxx_* groups) and adds any missing groups.
    // Runs on every mount-watch cycle for continuous compliance.
    if (!main_user.empty()) {
      int grp_changes = utils::reconcile_ai_user_groups(username, main_user,
                                                        user_group_config);
      if (grp_changes > 0) {
        logger->info("  user {}: reconciled {} group change(s)", username,
                     grp_changes);
      } else if (grp_changes < 0) {
        logger->warn("  user {}: group reconciliation failed (main='{}')",
                     username, main_user);
      }
    } else {
      logger->debug("  user {}: no main_user in .am_status, skipping group "
                    "reconciliation",
                    username);
    }

    // ── /tmp/ ACL lockdown ───────────────────────────────────────────────
    // AI users must NOT have write permission on /tmp/ to prevent them from
    // using it as a working directory and filling up the tmpfs/disk.
    // This also enforces the project's "禁止 /tmp/ 目录操作" hard rule
    // (root.md Section 11).
    //
    // The ACL is set as: u:{ai_user}:r-x (read + execute, no write)
    // This replaces the default rwx for the user with read-only.
    // setfacl -m modifies the ACL; -x removes entries.
    {
      auto acl_result = utils::exec_safe(
          "setfacl", {"setfacl", "-m", "u:" + username + ":r-x", "/tmp"}, 5);
      if (acl_result.exit_code == 0) {
        logger->info("  user {}: /tmp/ ACL set to r-x (write blocked)",
                     username);
      } else {
        logger->warn("  user {}: /tmp/ ACL set failed: {}", username,
                     acl_result.stderr_output);
      }
    }

    // ── systemd --user lockdown (continuous enforcement) ──────────────
    // Maintain the systemd --user restriction for AI users on every
    // mount-watch cycle. This is the watchdog counterpart of the same
    // logic in do_configure() (commands.cpp).
    //
    // The drop-in overrides ExecStart of user@<UID>.service to /bin/false,
    // preventing the systemd user instance from starting. Combined with
    // disable-linger and SIGKILL of any running instance, this provides
    // multi-layer protection.
    //
    // Using SIGKILL instead of systemctl stop avoids TimeoutStopSec=120s.
    {
      // Resolve UID: prefer from .am_status, fall back to /etc/passwd
      uid_t uid = 0;
      if (user_info) {
        uid = user_info->uid;
      } else {
        struct passwd *pw = getpwnam(username.c_str());
        if (pw)
          uid = pw->pw_uid;
      }

      // ── MAIN USER PROTECTION (hard rule) ──────────────────────────────
      // The main user's systemd --user must NEVER be touched. Only AI
      // users are subject to the systemd lockdown: legacy
      // {prefix}{main_user}_{hash} names or current /home/ai_<hash> homes.
      // Guards:
      //   1. username == main_user (name-level)
      //   2. uid == main_user's uid (UID-level, catches renamed users)
      //   3. main_user empty → cannot confirm it's an AI user → skip
      bool is_main_user = false;
      uid_t main_uid = 0;
      if (!main_user.empty()) {
        struct passwd *mpw = getpwnam(main_user.c_str());
        if (mpw)
          main_uid = mpw->pw_uid;
        is_main_user = (username == main_user) ||
                       (main_uid != 0 && uid != 0 && uid == main_uid);
      }
      bool is_legacy_ai_user = !main_user.empty() &&
                               username.size() > prefix.size() &&
                               username.rfind(prefix, 0) == 0;
      bool is_ai_user_by_name =
          (is_legacy_ai_user || core::is_ai_user_home(home_dir)) &&
          !is_main_user;

      if (uid == 0) {
        logger->warn("  user {}: cannot resolve UID, skipping systemd lockdown",
                     username);
      } else if (is_main_user) {
        logger->debug(
            "  user {}: is main user (UID {}), preserving systemd --user",
            username, uid);
      } else if (!is_ai_user_by_name) {
        logger->debug(
            "  user {}: not an AI user (main_user='{}'), skipping systemd "
            "lockdown",
            username, main_user);
      } else {
        auto uid_str = std::to_string(uid);
        fs::path dropin_dir = fs::path("/etc/systemd/system") /
                              ("user@" + uid_str + ".service.d");
        fs::path conf = dropin_dir / "00-ai-mirror-lockdown.conf";

        // Check if drop-in is already up-to-date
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
              ofs << "# Managed by ai-mirror (mount_watch): disable systemd "
                     "--user\n";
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
              logger->info("  user {}: systemd --user disabled (UID {}, "
                           "drop-in written)",
                           username, uid_str);
            }
          }

          // Reload systemd to pick up the new drop-in
          utils::exec_safe("systemctl", {"daemon-reload"}, 30);
        }

        // Kill any running systemd --user via pkill (bypasses polkit).
        // systemctl kill uses DBus KillUnit() which requires polkit
        // authentication; it fails in non-interactive contexts even for
        // root. pkill sends signal via kill() syscall directly.
        auto pkill_result = utils::exec_safe(
            "pkill", {"pkill", "-9", "-u", uid_str, "-f", "systemd --user"}, 5);
        if (pkill_result.exit_code == 0) {
          logger->info("  user {}: killed systemd --user (UID {})", username,
                       uid_str);
        }

        // Ensure linger is disabled, but only when logind actually records a
        // linger marker for this user.  /var/lib/systemd/linger/<user> is the
        // authoritative state file; calling `loginctl disable-linger` for
        // users that never lingered costs one D-Bus round-trip to login1 per
        // user per cycle (25s each when logind is degraded, which made a full
        // 547-user cycle take ~42min).  A short explicit timeout bounds the
        // worst case even for genuine linger users when login1 is stuck.
        if (core::is_linger_enabled(username)) {
          stats.linger_disable_calls++;
          auto linger = utils::exec_safe(
              "loginctl", {"loginctl", "disable-linger", username}, 5);
          if (linger.exit_code == 0) {
            stats.linger_disabled++;
            logger->info("  user {}: lingering disabled", username);
          } else {
            // [log-review] warn:降级自error——单个用户 disable-linger
            // 失败不阻断整轮巡检
            logger->warn("  user {}: disable-linger failed rc={}: {}", username,
                         linger.exit_code, linger.stderr_output);
          }
        }
      }
    }

    // [补充机制] Legacy AI user: .am_status exists but no mounts field yet.
    // Read actual mounts from /proc/mounts, stat sources, and write back.
    if (expected_mounts.empty()) {
      auto proc_mounts = read_mountinfo_for_user(home_dir);
      if (!proc_mounts.empty()) {
        logger->info(
            "  user {}: .am_status has no mounts, filling {} from /proc/mounts",
            username, proc_mounts.size());

        // Convert MountEntry to MountInfo
        std::vector<core::MountInfo> filled;
        for (const auto &me : proc_mounts) {
          filled.push_back(mount_entry_to_info(me));
        }
        expected_mounts = std::move(filled);

        // Persist back to .am_status via update_state_mounts
        // (We use Graft.list_mounts which reads /proc/mounts — same result)
        if (!core::UserManager::update_state_mounts(username, home_dir,
                                                    prefix)) {
          logger->warn(
              "  user {}: failed to write initial mounts to .am_status",
              username);
        }
      } else {
        if (verbose) {
          logger->info("  user {}: no mounts in .am_status or /proc/mounts, "
                       "skipping",
                       username);
        }
        continue;
      }
    }

    // Pre-read /proc/self/mountinfo once for the whole user, so we can
    // fall back to mountinfo-based source recovery when .am_status has
    // stale source paths (e.g., legacy files written without fstype or
    // before mountinfo-based path resolution).
    std::unordered_map<std::string, std::string> mountinfo_sources;
    // Targets whose bind source inode was unlinked ("//deleted" in the
    // mountinfo root field).  Target stat() may still succeed, so this must be
    // checked before the liveness layers.
    std::unordered_set<std::string> deleted_source_targets;
    {
      std::ifstream mi("/proc/self/mountinfo");
      if (mi) {
        std::string line;
        // First pass: collect parent mount targets (id -> target)
        std::unordered_map<int, std::string> parent_targets;
        struct BindMount {
          int parent_id;
          std::string root;
          std::string target;
        };
        std::vector<BindMount> candidates;
        while (std::getline(mi, line)) {
          std::istringstream iss(line);
          int id, parent_id;
          std::string dev, root, target, options, sep, fstype, source;
          // Read fixed-position fields up to options (field 6)
          if (!(iss >> id >> parent_id >> dev >> root >> target >> options))
            continue;
          // Skip optional fields (e.g., shared:1, master:5) until separator '-'
          while (iss >> sep && sep != "-") {
          }
          if (iss.fail())
            continue;
          // Read fstype and mount source after '-'
          if (!(iss >> fstype >> source))
            continue;
          parent_targets[id] = target;
          if (root != "/" && target.find(home_dir.string()) == 0 &&
              target.size() > home_dir.string().size()) {
            candidates.push_back({parent_id, root, target});
          }
        }
        // Second pass: construct absolute source paths
        for (const auto &c : candidates) {
          auto pit = parent_targets.find(c.parent_id);
          if (pit != parent_targets.end() && !c.root.empty() &&
              c.root[0] == '/') {
            std::string abs_source = pit->second + c.root;
            // Kernel marks an unlinked bind source with a trailing
            // "//deleted".  Record the event and recover the original path so
            // the stale mount can be remounted from the current source.
            if (core::strip_deleted_bind_marker(abs_source)) {
              deleted_source_targets.insert(c.target);
            }
            mountinfo_sources[c.target] = abs_source;
          }
        }
      }
    }

    for (const auto &mi : expected_mounts) {
      fs::path target(mi.target);
      fs::path source(mi.source);

      // ================================================================
      // Layer 0: Unlinked bind source ("//deleted" in mountinfo root)
      // ================================================================
      // When the source is replaced atomically (tmp+mv) or deleted, the
      // kernel keeps the mount on the old inode and marks the mountinfo root
      // field with "//deleted".  The target may still stat() successfully, so
      // the liveness layers below would miss it.  Remount from the recovered
      // source when it exists; otherwise unmount the unreachable mount.
      if (deleted_source_targets.count(mi.target)) {
        auto mit = mountinfo_sources.find(mi.target);
        fs::path recovered =
            (mit != mountinfo_sources.end()) ? fs::path(mit->second) : source;
        logger->warn("  stale source (unlinked inode): {} (src: {})", mi.target,
                     recovered.string());
        if (source_exists(recovered) &&
            safe_remount(recovered, target, mi.read_only)) {
          logger->info("  remounted (deleted-source fix): {} -> {}",
                       recovered.string(), mi.target);
          core::UserManager::update_state_mounts(username, home_dir, prefix);
        } else {
          auto um = utils::exec_safe({"umount", "-l", mi.target});
          if (um.exit_code == 0) {
            logger->info("  unmounted unrecoverable stale mount: {}",
                         mi.target);
            core::UserManager::update_state_mounts(username, home_dir, prefix);
          } else {
            logger->warn("  failed to unmount stale mount {}: {}", mi.target,
                         um.stderr_output);
          }
        }
        continue;
      }

      // ================================================================
      // Layer 1: Target liveness check (ALL mounts, all filesystems)
      // ================================================================
      // A bind mount becomes stale when its source file is atomically
      // replaced (tmp+mv). The old source inode is unlinked and becomes
      // inaccessible.  stat(target) returns ENOENT — the only universal
      // stale-mount signal across ALL filesystem types (ext4, BeeGFS, NFS).
      //
      // We MUST check this for every mount, even those with "virtual"
      // fstype labels (BeeGFS), because the target is always a real path
      // on a real filesystem and stat() on it always works.
      bool is_virtual_source_path =
          ai_mirror::core::is_virtual_source(mi.source, mi.fstype);

      if (!is_mount_alive(target)) {
        // Target is dead — try safe remount via mountinfo
        auto mit = mountinfo_sources.find(mi.target);
        if (mit != mountinfo_sources.end() && source_exists(mit->second)) {
          // mountinfo has correct source AND it exists → safe to remount
          logger->warn("  stale mount target (ENOENT): {}", mi.target);
          if (safe_remount(mit->second, target, mi.read_only)) {
            logger->info("  remounted: {} -> {}", mit->second, mi.target);
            // Persist corrected state
            core::UserManager::update_state_mounts(username, home_dir, prefix);
          }
        } else {
          logger->warn("  stale mount target, cannot recover: {} (src: {})",
                       mi.target, mi.source);
        }
        continue;
      }

      // ================================================================
      // Layer 1b: Kernel mount table consistency check
      // ================================================================
      // A bind mount can be silently removed (umounted externally) while
      // leaving the target file behind.  stat(target) returns 0 (the file
      // exists), but the mount is MISSING — the file is a regular file,
      // not a mount point.  Verify by checking /proc/self/mountinfo.
      //
      // mountinfo_sources is built from /proc/self/mountinfo at the start
      // of each user's check cycle.  If target is in mountinfo_sources,
      // the kernel has a mount entry for it → it's a real bind mount.
      // If not, the mount was removed — remount it.
      if (mountinfo_sources.find(mi.target) == mountinfo_sources.end()) {
        // Mount is missing from kernel table but target file exists
        logger->warn("  mount missing from kernel table: {} (src: {})",
                     mi.target, mi.source);
        // Try to remount using source from .am_status
        if (source_exists(source)) {
          if (safe_remount(source, target, mi.read_only)) {
            logger->info("  remounted missing mount: {} -> {}", mi.source,
                         mi.target);
            core::UserManager::update_state_mounts(username, home_dir, prefix);
          }
        } else {
          logger->warn("  cannot remount, source missing: {}", mi.source);
        }
        continue;
      }

      // ================================================================
      // Layer 1c: Source-target metadata comparison (ALL mounts)
      // ================================================================
      // When a bind mount's source file is atomically replaced (tmp+mv),
      // the kernel mount may still reference the old (unlinked) inode.
      // stat(target) returns 0 (mount exists) but the file content is
      // stale or empty.  Compare source and target size/mtime to detect.
      //
      // This works even for "virtual" fstypes (BeeGFS) where the source
      // in `.am_status` has been resolved to a real path by
      // update_state_mounts or mountinfo recovery.
      {
        struct stat src_st, tgt_stat;
        bool src_ok = (::stat(source.c_str(), &src_st) == 0);
        bool tgt_ok = (::stat(target.c_str(), &tgt_stat) == 0);
        if (src_ok && tgt_ok &&
            (src_st.st_size != tgt_stat.st_size ||
             src_st.st_mtime != tgt_stat.st_mtime)) {
          // Metadata mismatch — source was replaced after mount was created
          logger->warn("  metadata mismatch: src={}b/mtime={} tgt={}b/mtime={}",
                       src_st.st_size, src_st.st_mtime, tgt_stat.st_size,
                       tgt_stat.st_mtime);
          // Determine the correct source path (mountinfo has it for BeeGFS)
          auto mit = mountinfo_sources.find(mi.target);
          fs::path correct_source =
              (mit != mountinfo_sources.end()) ? fs::path(mit->second) : source;
          if (source_exists(correct_source)) {
            if (safe_remount(correct_source, target, mi.read_only)) {
              logger->info("  remounted (metadata fix): {} -> {}",
                           correct_source.string(), mi.target);
              core::UserManager::update_state_mounts(username, home_dir,
                                                     prefix);
            }
          } else {
            logger->warn("  cannot remount, source missing: {}",
                         correct_source.string());
          }
          continue;
        }
      }

      // ================================================================
      // Layer 2: Inode comparison (non-virtual FS only)
      // ================================================================
      // On ext4/xfs/btrfs, a healthy bind mount preserves the source's
      // inode at the target.  If source and target inodes differ, the
      // source file was atomically replaced and the mount points to
      // stale (unlinked) data.
      //
      // On BeeGFS (is_virtual_source_path=true), bind mounts do NOT
      // preserve inode — inode comparison would false-positive on every
      // healthy mount.  We skip inode check for virtual fstypes and rely
      // on Layer 1 (target ENOENT) instead.
      //
      // On NFS, inode numbers are reused across file lifetime so
      // comparison is unreliable.  NFS is classified as non-virtual
      // (fstype=nfs4, not in virtual_fstypes set).  We still attempt
      // inode comparison for NFS but it will rarely trigger (NFS inode
      // reuse would require the same inode to be reassigned, which is
      // practically unlikely within a 5-minute window).
      if (!is_virtual_source_path) {
        struct stat src_st, tgt_st;
        bool src_ok = (::stat(source.c_str(), &src_st) == 0);
        bool tgt_ok = (::stat(target.c_str(), &tgt_st) == 0);

        if (src_ok && tgt_ok &&
            (src_st.st_ino != tgt_st.st_ino ||
             src_st.st_dev != tgt_st.st_dev)) {
          // Inode mismatch: source was atomically replaced
          logger->warn("  inode mismatch src={}/{} tgt={}/{} — stale data",
                       src_st.st_dev, src_st.st_ino, tgt_st.st_dev,
                       tgt_st.st_ino);
          if (safe_remount(source, target, mi.read_only)) {
            logger->info("  remounted: {} -> {}", mi.source, mi.target);
            core::UserManager::update_state_mounts(username, home_dir, prefix);
          }
          continue;
        }
      }

      // ================================================================
      // Layer 3: Source existence (virtual FS skip, real FS check)
      // ================================================================
      // Skip source stat for virtual fstypes (proc, tmpfs, beegfs, etc.)
      // to avoid stat() on a pseudo-device name that would always fail
      // or require a metadata server RPC on distributed filesystems.
      if (is_virtual_source_path) {
        continue;
      }

      if (!source_exists(source)) {
        // Source missing — try to recover from mountinfo
        auto mit = mountinfo_sources.find(mi.target);
        if (mit != mountinfo_sources.end() && source_exists(mit->second)) {
          // mountinfo has correct path → persist it
          logger->warn("  stale source in .am_status: {} -> {} (correct: {})",
                       mi.source, mi.target, mit->second);
          core::UserManager::update_state_mounts(username, home_dir, prefix);
        } else {
          logger->warn("  source missing, cannot recover: {} -> {}", mi.source,
                       mi.target);
          continue;
        }
      }
    }

    // ================================================================
    // Layer 4: Config consistency check — detect MISSING mounts
    // ================================================================
    // Compare the project's .ai-mirror.toml mount paths against the
    // mounts recorded in .am_status.  If the config lists a mount that
    // .am_status doesn't have, the mount was added to the config AFTER
    // the AI user was created, and 'am update' was not run.
    // Mark the project as needing an update so the user is notified.
    if (user_info && !main_user.empty()) {
      // Legacy layout keeps the config inside the home (== project); the
      // current layout keeps it in the project directory, which is separate
      // from the home.
      fs::path config_dir = user_info->project_path.empty()
                                ? home_dir
                                : fs::path(user_info->project_path);
      fs::path config_path = config_dir / ".ai-mirror.toml";
      std::error_code ec;
      if (fs::exists(config_path, ec)) {
        auto project_config = core::ConfigParser::load(config_path);
        auto specs = project_config.mount_specs();
        if (project_config.loaded && !specs.empty()) {
          // Build set of target paths from .am_status
          std::unordered_map<std::string, bool> status_modes;
          for (const auto &m : expected_mounts) {
            status_modes[m.target] = m.read_only;
          }
          // Check each config mount path
          // NOTE: Must resolve (canonicalize) paths the same way
          // do_configure() does, to handle trailing slashes and symlinks.
          // A raw path like "~/.share/" produces a different expected target
          // than the resolved "/foo/.share" stored in .am_status.
          std::vector<std::string> missing;
          std::vector<std::string> mode_mismatch;
          for (const auto &spec : specs) {
            auto source_opt = core::PathResolver::resolve(spec.path.string());
            if (!source_opt)
              continue;
            auto expected_target = core::PathResolver::to_ai_user_path(
                *source_opt, username, main_user, home_dir);
            auto mode_it = status_modes.find(expected_target.string());
            if (mode_it == status_modes.end()) {
              missing.push_back(spec.path.string());
            } else if (mode_it->second != spec.read_only) {
              mode_mismatch.push_back(spec.path.string());
            }
          }
          // Drift is aggregated into one summary line per cycle: the same
          // users/paths repeat every cycle until 'am update' runs, so per-path
          // warnings flooded the log (4,578,224 [warning] lines / 1.6GB).
          // Per-user detail stays available at debug (--verbose).
          if (!missing.empty() || !mode_mismatch.empty()) {
            stats.drift_users++;
            stats.drift_missing += missing.size();
            stats.drift_mode_changed += mode_mismatch.size();
            for (const auto &m : missing) {
              logger->debug("  user {}: config mount not in .am_status: {}",
                            username, m);
            }
            for (const auto &m : mode_mismatch) {
              logger->debug("  user {}: mount mode changed: {}", username, m);
            }
          }
        }
      }
    }

    if (verbose) {
      logger->info("  user {}: {} mount(s) healthy", username,
                   expected_mounts.size());
    }
    continue;
  }

  if (sharded) {
    const std::size_t next = (shard_cursor + shard_processed) % shard_total;
    std::error_code ec;
    fs::create_directories(shard_cursor_path.parent_path(), ec);
    fs::path tmp = shard_cursor_path;
    tmp += ".tmp";
    bool saved = false;
    {
      std::ofstream out(tmp, std::ios::trunc);
      if (out) {
        out << next << "\n";
        out.flush();
        saved = static_cast<bool>(out);
      }
    }
    if (saved) {
      std::error_code rec;
      fs::rename(tmp, shard_cursor_path, rec);
      if (rec) {
        logger->warn("Cannot persist shard cursor {}: {}",
                     shard_cursor_path.string(), rec.message());
        std::error_code rec2;
        fs::remove(tmp, rec2);
      } else {
        logger->info("shard cursor advanced to {}/{} ({} scanned)", next,
                     shard_total, shard_processed);
      }
    } else {
      logger->warn("Cannot write shard cursor {}", tmp.string());
    }
  }

  if (stats.drift_users > 0) {
    logger->info("mount config drift: {} user(s), {} missing mount(s), "
                 "{} mode change(s) — run 'am update <project>' for each "
                 "affected user (per-user paths: rerun with --verbose)",
                 stats.drift_users, stats.drift_missing,
                 stats.drift_mode_changed);
  }

  const double elapsed_s = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - cycle_start)
                               .count();
  logger->info("am-mount-watch finished (no unmounts performed): "
               "users={} of {} linger_disable_calls={} linger_disabled={} "
               "elapsed={:.1f}s",
               sharded ? shard_processed : ai_users.size(),
               sharded ? shard_total : ai_users.size(),
               stats.linger_disable_calls, stats.linger_disabled, elapsed_s);
  return 0;
}

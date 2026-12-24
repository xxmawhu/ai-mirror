#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/chown_guard.hpp"
#include "ai_mirror/core/mountinfo.hpp"
#include "ai_mirror/core/vfs_util.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include "ai_mirror/utils/unique_fd.hpp"
#include <algorithm>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <map>
#include <pwd.h>
#include <set>
#include <sstream>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unordered_map>

namespace ai_mirror::core {

using security::safe_create_directories;

// Helper: chown all directories in path chain from target_parent up to (but not
// including) boundary_dir Only chown directories that don't already have the
// target ownership
static void chown_path_chain(const fs::path &target_parent,
                             const fs::path &boundary_dir, uid_t owner_uid,
                             gid_t owner_gid) {
  if (owner_uid == 0 && owner_gid == 0)
    return;
  if (!runtime_uid_gid_resolvable(owner_uid, owner_gid)) {
    utils::get_logger()->error(
        "chown_path_chain: refusing unresolvable uid:gid {}:{} for {}",
        owner_uid, owner_gid, target_parent.string());
    return;
  }
  if (!is_within_boundary(target_parent, boundary_dir)) {
    utils::get_logger()->error(
        "chown_path_chain: boundary {} is not an ancestor of {}; refusing",
        boundary_dir.string(), target_parent.string());
    return;
  }
  const auto protected_roots = protected_main_home_roots("");
  if (is_protected_home_root_or_ancestor(boundary_dir, protected_roots)) {
    utils::get_logger()->error(
        "chown_path_chain: refusing protected main-user home boundary {}",
        boundary_dir.string());
    return;
  }
  if (!is_safe_chown_target(target_parent, boundary_dir, owner_uid, owner_gid,
                            protected_roots)) {
    utils::get_logger()->error(
        "chown_path_chain: refusing unsafe chown target {} (boundary {})",
        target_parent.string(), boundary_dir.string());
    return;
  }

  // Walk from target_parent up, collecting paths to chown.
  // Stop at boundary_dir (do not chown boundary_dir itself or anything above).
  std::vector<fs::path> paths_to_chown;
  fs::path p = canonical_for_guard(target_parent);
  const std::string boundary_key = path_key(canonical_for_guard(boundary_dir));
  while (!p.empty() && p != "/" && path_key(p) != boundary_key) {
    if (is_protected_home_root_or_ancestor(p, protected_roots)) {
      utils::get_logger()->error(
          "chown_path_chain: rejecting protected path {}", p.string());
      return;
    }
    struct stat st;
    if (stat(p.c_str(), &st) == 0) {
      // Only add if ownership differs
      if (st.st_uid != owner_uid || st.st_gid != owner_gid) {
        paths_to_chown.push_back(p);
      }
    }
    p = p.parent_path();
  }

  // Chown from top (closest to boundary) down to target
  // This ensures parent directories are chowned before children
  for (auto it = paths_to_chown.rbegin(); it != paths_to_chown.rend(); ++it) {
    if (chown(it->c_str(), owner_uid, owner_gid) == 0) {
      utils::get_logger()->info("chown_path_chain: {} -> uid:{} gid:{}",
                                it->string(), owner_uid, owner_gid);
    } else {
      utils::get_logger()->warn("chown_path_chain: chown {} failed: {}",
                                it->string(), strerror(errno));
    }
  }
}

Graft::Graft(const std::string &user_prefix) : prefix_(user_prefix) {}

const std::vector<MountEntry> &Graft::get_mount_cache() const {
  auto now = std::chrono::steady_clock::now();
  if (cache_valid_ && (now - cache_time_) < cache_ttl_) {
    return mount_cache_;
  }
  mount_cache_ = parse_mount_table();
  cache_time_ = now;
  cache_valid_ = true;
  return mount_cache_;
}

void Graft::invalidate_cache() {
  cache_valid_ = false;
  mount_cache_.clear();
}

bool Graft::execute_mount(const fs::path &source, const fs::path &target,
                          bool read_only, uid_t owner_uid, gid_t owner_gid,
                          const fs::path &home_dir) {
  std::error_code ec;
  // Determine boundary: stop chown at home_dir, never chown above ai-user home
  if (home_dir.empty()) {
    utils::get_logger()->error("execute_mount: refusing mount without explicit "
                               "home boundary: {} -> {}",
                               source.string(), target.string());
    return false;
  }
  fs::path boundary = home_dir;

  if (owner_uid != 0 || owner_gid != 0) {
    if (!runtime_uid_gid_resolvable(owner_uid, owner_gid)) {
      utils::get_logger()->error(
          "execute_mount: refusing unresolvable owner {}:{} for {} -> {}",
          owner_uid, owner_gid, source.string(), target.string());
      return false;
    }
  }

  // Validate before any filesystem mutation (mkdir/chown): target must live
  // strictly under the AI home boundary and must not be a protected main-user
  // home root or ancestor, nor equal to the source.
  const auto protected_roots = protected_main_home_roots("");
  {
    const auto validation = security::validate_mount_paths(source, target);
    if (!validation.safe) {
      utils::get_logger()->error("Mount validation failed: {}",
                                 validation.reason);
      return false;
    }
    if (path_key(canonical_for_guard(source)) ==
        path_key(canonical_for_guard(target))) {
      utils::get_logger()->error(
          "execute_mount: refusing source == target after canonicalization: {}",
          target.string());
      return false;
    }
    if (!is_within_boundary(target, boundary) ||
        path_key(canonical_for_guard(target)) ==
            path_key(canonical_for_guard(boundary))) {
      utils::get_logger()->error(
          "execute_mount: target {} is outside/equal to boundary {}; refusing",
          target.string(), boundary.string());
      return false;
    }
    if (is_protected_home_root_or_ancestor(boundary, protected_roots)) {
      utils::get_logger()->error(
          "execute_mount: boundary {} is protected main-user home (or "
          "ancestor); refusing",
          boundary.string());
      return false;
    }
    if (is_protected_home_root_or_ancestor(target, protected_roots)) {
      utils::get_logger()->error(
          "execute_mount: target {} is protected main-user home (or ancestor); "
          "refusing",
          target.string());
      return false;
    }
  }

  if (!fs::exists(target, ec)) {
    if (fs::is_regular_file(source)) {
      fs::path parent = target.parent_path();
      if (!parent.empty() && !fs::exists(parent, ec)) {
        if (!safe_create_directories(parent)) {
          utils::get_logger()->error(
              "execute_mount: failed to create parent dir for {}",
              target.string());
          return false;
        }
        // Chown parent directories to ai-user, bounded by home_dir
        if (owner_uid != 0 || owner_gid != 0) {
          chown_path_chain(parent, boundary, owner_uid, owner_gid);
        }
      }
      utils::unique_fd ufd(
          open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644));
      if (!ufd) {
        utils::get_logger()->error(
            "execute_mount: create target file failed: {} ({})",
            target.string(), strerror(errno));
        return false;
      }
      if (owner_uid != 0 || owner_gid != 0) {
        if (fchown(ufd.get(), owner_uid, owner_gid) != 0) {
          utils::get_logger()->warn(
              "execute_mount: fchown file failed: {} ({})", target.string(),
              strerror(errno));
        }
      }
      ufd.reset();
    } else {
      // Create target directory and all parents (e.g.,
      // /home/ai_user/.local/bin)
      if (!safe_create_directories(target)) {
        utils::get_logger()->error(
            "execute_mount: failed to create target dir {}", target.string());
        return false;
      }
      if (owner_uid != 0 || owner_gid != 0) {
        // Chown all intermediate directories first (e.g., .local/ when mounting
        // .local/bin)
        fs::path parent = target.parent_path();
        if (!parent.empty()) {
          chown_path_chain(parent, boundary, owner_uid, owner_gid);
        }
        // Then chown the final target directory
        utils::unique_fd dir_fd(
            open(target.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
        if (dir_fd) {
          if (fchown(dir_fd.get(), owner_uid, owner_gid) != 0) {
            utils::get_logger()->warn(
                "execute_mount: fchown dir failed: {} ({})", target.string(),
                strerror(errno));
          }
        }
      }
    }
  } else if (owner_uid != 0 || owner_gid != 0) {
    // Target already exists — fix ownership of intermediate dirs and target
    // itself This handles the case where directories were created by root on
    // first run and am cd is called again (e.g., after a fix deployment)
    fs::path parent = target.parent_path();
    if (!parent.empty()) {
      chown_path_chain(parent, boundary, owner_uid, owner_gid);
    }
    // Fix target ownership only when target is a plain directory, never when
    // it is a mount point: a bind mount shares the source inode, so fchown
    // would silently change the main user's files (2026-12-16 incident).
    struct stat st;
    const bool mounted = is_mounted_live(target);
    if (!can_chown_existing_target(target, boundary, mounted, owner_uid,
                                   owner_gid, protected_roots)) {
      if (mounted) {
        utils::get_logger()->warn(
            "execute_mount: skip chown of mounted target {}", target.string());
      } else {
        utils::get_logger()->error(
            "execute_mount: refusing unsafe existing target {} (boundary {})",
            target.string(), boundary.string());
      }
    } else if (stat(target.c_str(), &st) == 0 &&
               (st.st_uid != owner_uid || st.st_gid != owner_gid)) {
      utils::unique_fd fd(
          open(target.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
      if (fd) {
        if (fchown(fd.get(), owner_uid, owner_gid) != 0) {
          utils::get_logger()->warn(
              "execute_mount: fix ownership failed for existing {}: {}",
              target.string(), strerror(errno));
        } else {
          utils::get_logger()->info(
              "execute_mount: fixed ownership of existing {}", target.string());
        }
      }
    }
  }

  if (read_only) {
    auto result = utils::exec_safe(
        {"mount", "--bind", "-o", "ro", source.string(), target.string()});
    if (result.exit_code == 0) {
      utils::get_logger()->info("Bind mounted {} -> {} (ro, single-step)",
                                source.string(), target.string());
      return true;
    }
    utils::get_logger()->warn("Single-step ro mount failed (kernel <5.12?), "
                              "falling back to two-step: {}",
                              result.stderr_output);
  }

  auto result =
      utils::exec_safe({"mount", "--bind", source.string(), target.string()});
  if (result.exit_code != 0) {
    if (result.stderr_output.find("busy") != std::string::npos ||
        result.stderr_output.find("EBUSY") != std::string::npos) {
      utils::get_logger()->info("Target already mounted (EBUSY): {}",
                                target.string());
      return true;
    }
    utils::get_logger()->error("mount --bind failed: {}", result.stderr_output);
    return false;
  }

  if (read_only) {
    auto remount_result =
        utils::exec_safe({"mount", "-o", "remount,bind,ro", target.string()});
    if (remount_result.exit_code != 0) {
      utils::get_logger()->warn("Failed to remount as read-only: {}",
                                remount_result.stderr_output);
    }
  }

  utils::get_logger()->info("Bind mounted {} -> {} (ro={})", source.string(),
                            target.string(), read_only);
  invalidate_cache();
  return true;
}

bool Graft::execute_umount(const fs::path &target, bool lazy) {
  std::vector<std::string> args;
  args.reserve(3);
  args.push_back("umount");
  if (lazy) {
    args.push_back("-l");
  }
  args.push_back(target.string());

  auto result = utils::exec_safe(args);
  if (result.exit_code != 0) {
    utils::get_logger()->error("umount failed for {}: {}", target.string(),
                               result.stderr_output);
    return false;
  }

  utils::get_logger()->info("Unmounted {} (lazy={})", target.string(), lazy);
  invalidate_cache();
  return true;
}

std::vector<MountEntry> Graft::parse_mount_table() const {
  std::vector<MountEntry> entries;

  // Collect AI user home directories
  std::vector<std::string> ai_homes;
  setpwent();
  while (auto *pw = getpwent()) {
    std::string name(pw->pw_name);
    bool legacy = name.length() > prefix_.length() &&
                  name.substr(0, prefix_.length()) == prefix_;
    bool current = is_ai_user_home(fs::path(pw->pw_dir));
    if ((legacy || current) && utils::validate_username(name) &&
        std::string(pw->pw_dir).find('/') == 0) {
      ai_homes.push_back(pw->pw_dir);
    }
  }
  endpwent();

  if (ai_homes.empty())
    return entries;

  // Read /proc/self/mountinfo which preserves the real source path for bind
  // mounts on all filesystem types (unlike /proc/mounts which shows virtual
  // device names like "beegfs_nodev" with no path).
  //
  // mountinfo format: id parent_id major:minor root target options - fstype
  // source super_opts For bind mounts (root != "/"), real source =
  // parent_mount_target + root_field
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi)
    return entries;

  // First pass: build parent target lookup (mount_id -> target path)
  std::unordered_map<int, fs::path> parent_targets;
  // Collect candidate mounts for second pass
  struct Candidate {
    int parent_id;
    std::string root;
    std::string target;
    std::string fstype;
    bool read_only;
  };
  std::vector<Candidate> candidates;
  std::set<std::string> seen_targets;

  std::string line;
  while (std::getline(mi, line)) {
    std::istringstream iss(line);
    int id, parent_id;
    std::string dev, root, target, options, fstype, source;
    // Read fixed-position fields (1-6): id, parent, major:minor, root,
    // mount_point, options
    if (!(iss >> id >> parent_id >> dev >> root >> target >> options))
      continue;

    // Skip optional fields (7+) until the separator '-'
    // mountinfo format: ... options <opt1> <opt2> ... - fstype source ...
    // The optional fields vary by mount (e.g., shared:X, master:X).
    std::string sep;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail())
      continue; // Malformed mountinfo — no separator found

    // Read fstype (after '-') and mount source (device name in /proc/mounts
    // column 1)
    if (!(iss >> fstype >> source))
      continue;

    parent_targets[id] = target;

    // Skip non-bind mounts (root == "/" means full filesystem mount)
    if (root == "/")
      continue;

    // Deduplicate by target (keep first occurrence, same as original logic)
    if (seen_targets.count(target))
      continue;

    // Check if this mount is under an AI user home directory
    bool is_ai_user_mount = false;
    for (const auto &home : ai_homes) {
      if (target.find(home) == 0) {
        std::string rest = target.substr(home.size());
        if (rest.empty() || rest[0] == '/') {
          is_ai_user_mount = true;
          break;
        }
      }
    }

    if (is_ai_user_mount) {
      candidates.push_back({parent_id, root, target, fstype,
                            options.find("ro") != std::string::npos});
      seen_targets.insert(target);
    }
  }

  // Second pass: construct MountEntry with properly resolved source path
  for (const auto &c : candidates) {
    MountEntry entry;
    entry.target = c.target;
    entry.fstype = c.fstype;
    entry.read_only = c.read_only;
    entry.active = true;

    // For bind mounts, reconstruct the absolute source path:
    //   absolute_source = parent_mount_target + root_field
    //
    // ⚠️ mountinfo root field is absolute (starts with '/'), e.g.,
    //    "/usr/maxx/.bashrc".  Using fs::path::operator/ would REPLACE
    //    the parent target with root (since root is absolute), giving the
    //    wrong result.  String concatenation preserves both parts:
    //      parent_target("/mnt/beegfs_data") + root("/usr/maxx/.bashrc")
    //      = "/mnt/beegfs_data/usr/maxx/.bashrc"  ✓
    auto parent_it = parent_targets.find(c.parent_id);
    if (parent_it != parent_targets.end() && !c.root.empty()) {
      // String concatenation to avoid fs::path::operator/ replacement bug
      // when root starts with '/'
      std::string parent_str = parent_it->second.string();
      if (!c.root.empty() && c.root[0] == '/') {
        entry.source = parent_str + c.root;
      } else {
        entry.source = (parent_it->second / c.root).string();
      }
    } else {
      // Fallback: keep root as source (rare edge case)
      entry.source = c.root;
    }

    entries.push_back(std::move(entry));
  }

  return entries;
}

bool Graft::bind_mount(const fs::path &source, const fs::path &target,
                       bool read_only, uid_t owner_uid, gid_t owner_gid,
                       const fs::path &home_dir) {
  if (!security::validate_mount_source(source)) {
    utils::get_logger()->error("Mount source rejected (system path): {}",
                               source.string());
    return false;
  }

  auto pre_mount_source = security::safe_canonical(source);
  if (pre_mount_source.empty()) {
    utils::get_logger()->error("Mount source canonical resolution failed: {}",
                               source.string());
    return false;
  }

  // 幂等性：目标已挂载时直接返回，不再叠一层 bind。
  //
  // DESIGN: Linux 允许对同一 mount point 反复 bind，内核会把它们叠成多层，
  // 每层各自一个 mountinfo 条目 / systemd mount unit，且 target 仍只显示
  // 最上层内容 —— 外观正常、规模持续膨胀（98.7 实测 57 个 target 累积
  // 58 层冗余，见 plan/20261208_mount-overload.md P0-4）。旧实现在此处只
  // 记日志不返回，因此每次 am update 都会再叠一层。
  // 归属修复由调用方（cmd_update 的 is_mounted 分支）在 continue 前完成，
  // 模式变更由 mode-change 分支先 umount 再调用本函数，故此处早退安全。
  if (is_mounted_live(target)) {
    utils::get_logger()->info("Target already mounted, skip bind: {}",
                              target.string());
    return true;
  }

  if (!security::validate_path_exists(source)) {
    utils::get_logger()->error(
        "Mount source path does not exist or is not regular/dir: {}",
        source.string());
    return false;
  }

  auto pre_exec_source = security::safe_canonical(source);
  if (pre_exec_source != pre_mount_source) {
    utils::get_logger()->error(
        "Mount source path changed between validation and execution: {}",
        source.string());
    return false;
  }

  return execute_mount(pre_exec_source, target, read_only, owner_uid, owner_gid,
                       home_dir);
}

bool Graft::unmount(const fs::path &target, bool lazy) {
  return execute_umount(target, lazy);
}

bool Graft::unmount_all(const std::string &username) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username for unmount_all: {}",
                               username);
    return false;
  }

  std::string prefix_check = prefix_ + utils::get_effective_username() + "_";
  bool legacy_match = username.length() > prefix_check.length() &&
                      username.substr(0, prefix_check.length()) == prefix_check;
  bool current_match = is_ai_user_home(fs::path(kAiUserHomeRoot) / username);
  if (!legacy_match && !current_match) {
    utils::get_logger()->error("Refusing to unmount_all non-ai-mirror user: {}",
                               username);
    return false;
  }

  auto mounts = get_mount_cache();
  bool all_ok = true;

  std::string user_home = utils::get_home_dir(username);
  for (const auto &m : mounts) {
    if (!user_home.empty() && m.target.string().find(user_home) == 0) {
      if (!unmount(m.target, false)) {
        all_ok = false;
      }
    }
  }

  return all_ok;
}

std::vector<MountEntry> Graft::list_mounts(const std::string &username) const {
  auto all = get_mount_cache();
  std::string user_home = utils::get_home_dir(username);

  std::vector<MountEntry> user_mounts;
  std::copy_if(all.begin(), all.end(), std::back_inserter(user_mounts),
               [&](const MountEntry &m) {
                 return !user_home.empty() &&
                        m.target.string().find(user_home) == 0;
               });

  return user_mounts;
}

bool Graft::is_mounted(const fs::path &target) const {
  auto canon_target = security::safe_canonical(target);
  // A path that cannot be resolved (typically: not created yet) cannot be a
  // mount point.  Without this guard an empty canonical form would compare
  // equal to another unresolvable target and report a phantom mount.
  if (canon_target.empty()) {
    return false;
  }
  for (const auto &m : get_mount_cache()) {
    if (security::safe_canonical(m.target) == canon_target) {
      return true;
    }
  }
  return false;
}

// Live check: bypass cache and read /proc/self/mountinfo directly (for critical
// mount operations).  /proc/mounts escapes spaces as \040; unescape before
// comparing, otherwise paths containing spaces never match.
bool Graft::is_mounted_live(const fs::path &target) const {
  auto canon_target = security::safe_canonical(target);
  if (canon_target.empty()) {
    return false;
  }
  std::ifstream mounts("/proc/self/mountinfo");
  std::string line;
  while (std::getline(mounts, line)) {
    std::istringstream iss(line);
    int id, parent_id;
    std::string dev, root, mount_point, options, sep, fs_type, source;
    if (!(iss >> id >> parent_id >> dev >> root >> mount_point >> options))
      continue;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail() || !(iss >> fs_type >> source))
      continue;
    if (security::safe_canonical(fs::path(
            core::unescape_mount_field(mount_point))) == canon_target) {
      return true;
    }
  }
  return false;
}

int Graft::cleanup_duplicate_mounts(const std::string &username) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error(
        "Invalid username for cleanup_duplicate_mounts: {}", username);
    return 0;
  }

  std::string user_home = utils::get_home_dir(username);
  if (user_home.empty()) {
    utils::get_logger()->warn("Cannot determine home for user {}", username);
    return 0;
  }

  std::ifstream mountinfo("/proc/self/mountinfo");
  if (!mountinfo.is_open()) {
    utils::get_logger()->error(
        "Cannot open /proc/self/mountinfo for duplicate cleanup");
    return 0;
  }

  // Count bind layers per target under this user's home.  mountinfo escapes
  // spaces (\040) and its fstype position shifts with optional fields, so the
  // separator '-' is located dynamically.
  std::map<std::string, int> layer_count;
  std::string line;
  while (std::getline(mountinfo, line)) {
    std::istringstream iss(line);
    int id, parent_id;
    std::string dev, root, mount_point, options, sep, fs_type, source;
    if (!(iss >> id >> parent_id >> dev >> root >> mount_point >> options))
      continue;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail() || !(iss >> fs_type >> source))
      continue;
    if (root == "/")
      continue; // base filesystem mount, not a bind layer
    std::string target = core::unescape_mount_field(mount_point);
    if (target.find(user_home) == 0 && (target.length() == user_home.length() ||
                                        target[user_home.length()] == '/')) {
      ++layer_count[target];
    }
  }

  int cleaned = 0;
  for (const auto &[target, layers] : layer_count) {
    if (layers <= 1)
      continue;

    // Drop every layer, not layers-1: umount always pops the TOP of the
    // stack, which is the newest layer — peeling only the surplus can leave
    // the oldest (possibly already unlinked) layer underneath.  The caller
    // (cmd_update mount-plan loop) remounts exactly one layer from the
    // current source afterwards.
    for (int j = 0; j < layers; ++j) {
      utils::get_logger()->info(
          "Removing duplicate mount layer {}/{} for {}: {}", j + 1, layers,
          username, target);
      std::string umount_err;
      if (lazy_umount(target, &umount_err)) {
        cleaned++;
      } else {
        utils::get_logger()->error("Failed to umount duplicate {}: {}", target,
                                   umount_err);
        break;
      }
    }
  }

  if (cleaned > 0) {
    invalidate_cache();
    utils::get_logger()->info("Cleaned up {} duplicate mount(s) for {}",
                              cleaned, username);
  }

  return cleaned;
}

bool Graft::ensure_group_exists(const std::string &groupname) {
  if (!utils::validate_username(groupname)) {
    utils::get_logger()->error("Invalid group name: {}", groupname);
    return false;
  }
  auto result = utils::exec_safe({"getent", "group", groupname});
  if (result.exit_code != 0) {
    result = utils::exec_safe({"groupadd", groupname});
    if (result.exit_code != 0) {
      utils::get_logger()->error("groupadd failed for {}: {}", groupname,
                                 result.stderr_output);
      return false;
    }
    utils::get_logger()->info("Created group: {}", groupname);
  }
  return true;
}

bool Graft::set_directory_group(const fs::path &path,
                                const std::string &groupname) {
  if (is_protected_home_root_or_ancestor(path, protected_main_home_roots(""))) {
    utils::get_logger()->error(
        "set_directory_group: refusing protected main-user home root/ancestor "
        "{}",
        path.string());
    return false;
  }
  struct group *gr = getgrnam(groupname.c_str());
  if (!gr) {
    utils::get_logger()->error("set_directory_group: group '{}' not found",
                               groupname);
    return false;
  }

  struct passwd *pw = getpwnam(groupname.c_str());
  if (!pw) {
    utils::get_logger()->error(
        "set_directory_group: user '{}' not found; refusing fchown", groupname);
    return false;
  }
  // 立即快照数值：runtime_uid_gid_resolvable 内部 getpwuid/getgrgid 可能复用
  // getpwnam/getgrnam 静态缓冲区（2026-12-24 事故根因）。
  const uid_t owner_uid = pw->pw_uid;
  const gid_t group_gid = gr->gr_gid;
  if (!runtime_uid_gid_resolvable(owner_uid, group_gid)) {
    utils::get_logger()->error(
        "set_directory_group: unresolvable uid:gid {}:{} for '{}'; refusing",
        owner_uid, group_gid, groupname);
    return false;
  }

  utils::unique_fd ufd(
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
  if (!ufd) {
    if (errno == ELOOP) {
      utils::get_logger()->error(
          "set_directory_group: path is a symlink, rejecting: {}",
          path.string());
      return false;
    }
    if (errno == ENOTDIR) {
      ufd.reset(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
      if (!ufd) {
        if (errno == ELOOP) {
          if (lchown(path.c_str(), owner_uid, group_gid) != 0) {
            utils::get_logger()->error(
                "set_directory_group: lchown failed for {}: {}", path.string(),
                strerror(errno));
            return false;
          }
          return true;
        }
        utils::get_logger()->error(
            "set_directory_group: open file failed for {}: {}", path.string(),
            strerror(errno));
        return false;
      }
    } else {
      utils::get_logger()->error("set_directory_group: open {} failed: {}",
                                 path.string(), strerror(errno));
      return false;
    }
  }

  int ret = fchown(ufd.get(), owner_uid, group_gid);
  ufd.reset();
  if (ret != 0) {
    utils::get_logger()->error("set_directory_group: fchown failed for {}: {}",
                               path.string(), strerror(errno));
    return false;
  }
  return true;
}

bool Graft::set_sgid(const fs::path &path) {
  utils::unique_fd ufd(
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
  if (!ufd) {
    if (errno == ELOOP) {
      utils::get_logger()->error("set_sgid: path is a symlink, rejecting: {}",
                                 path.string());
      return false;
    }
    if (errno == ENOTDIR) {
      ufd.reset(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
      if (!ufd) {
        if (errno == ELOOP) {
          struct stat st;
          if (lstat(path.c_str(), &st) == 0) {
            mode_t new_mode = st.st_mode | S_ISGID;
            if (fchmodat(AT_FDCWD, path.c_str(), new_mode,
                         AT_SYMLINK_NOFOLLOW) != 0) {
              utils::get_logger()->error(
                  "set_sgid: fchmodat symlink failed for {}: {}", path.string(),
                  strerror(errno));
              return false;
            }
            return true;
          }
        }
        utils::get_logger()->error("set_sgid: open file failed for {}: {}",
                                   path.string(), strerror(errno));
        return false;
      }
    } else {
      utils::get_logger()->error("set_sgid: open {} failed: {}", path.string(),
                                 strerror(errno));
      return false;
    }
  }

  struct stat st;
  if (fstat(ufd.get(), &st) != 0) {
    ufd.reset();
    utils::get_logger()->error("set_sgid: fstat failed for {}: {}",
                               path.string(), strerror(errno));
    return false;
  }

  mode_t new_mode = st.st_mode | S_ISGID;
  int ret = fchmod(ufd.get(), new_mode);
  ufd.reset();
  if (ret != 0) {
    utils::get_logger()->error("set_sgid: fchmod failed for {}: {}",
                               path.string(), strerror(errno));
    return false;
  }
  return true;
}

bool Graft::grant_write_access(const fs::path &path,
                               const std::string &username) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username for write access: {}",
                               username);
    return false;
  }

  if (!security::validate_mount_source(path)) {
    utils::get_logger()->error(
        "Grant write path rejected (system directory): {}", path.string());
    return false;
  }
  if (is_protected_home_root_or_ancestor(path, protected_main_home_roots(""))) {
    utils::get_logger()->error(
        "Grant write path rejected (main-user home root or ancestor): {}",
        path.string());
    return false;
  }

  if (!ensure_group_exists(username)) {
    return false;
  }

  // The AI user's home is an upper directory: never chmod/chown it here.
  // Legacy projects use home == project, so the project write grant would
  // otherwise turn the home group-writable and break sshd StrictModes.  The
  // AI user already owns its home, so no grant is needed.
  if (struct passwd *pw = getpwnam(username.c_str())) {
    std::error_code home_ec;
    const fs::path norm_path = fs::weakly_canonical(path, home_ec);
    const fs::path norm_home =
        home_ec ? fs::path() : fs::weakly_canonical(pw->pw_dir, home_ec);
    if (!home_ec && !norm_path.empty() && norm_path == norm_home) {
      utils::get_logger()->debug(
          "grant_write_access: {} is the AI user's home; permissions left "
          "untouched",
          path.string());
      return true;
    }
  }

  std::error_code ec;
  if (!fs::exists(path, ec)) {
    if (!safe_create_directories(path)) {
      utils::get_logger()->error("Failed to create directory (safe): {}",
                                 path.string());
      return false;
    }
  }

  // Idempotent fast path: if ownership, group ownership, group rwx bits and
  // the setgid bit (directories) already match, do not rewrite metadata.
  // am update runs on every project; an unconditional chown/fchmod here churns
  // BeeGFS metadata and re-triggers the "project dir chgrp on every update"
  // report even when nothing changes.  Symlinks deliberately skip this path so
  // the O_NOFOLLOW rejection below still applies.
  {
    struct stat pre_st;
    if (::lstat(path.c_str(), &pre_st) == 0 &&
        (S_ISDIR(pre_st.st_mode) || S_ISREG(pre_st.st_mode))) {
      struct passwd *pw = getpwnam(username.c_str());
      struct group *gr = getgrnam(username.c_str());
      if (pw && gr) {
        const mode_t group_bits = S_IRGRP | S_IWGRP | S_IXGRP;
        const bool group_ok = (pre_st.st_mode & group_bits) == group_bits;
        const bool sgid_ok =
            !S_ISDIR(pre_st.st_mode) || (pre_st.st_mode & S_ISGID) != 0;
        if (pre_st.st_uid == pw->pw_uid && pre_st.st_gid == gr->gr_gid &&
            group_ok && sgid_ok) {
          utils::get_logger()->debug(
              "grant_write_access: already granted for {} (group {})",
              path.string(), username);
          return true;
        }
      }
    }
  }

  if (!set_directory_group(path, username)) {
    return false;
  }

  utils::unique_fd ufd(
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
  if (!ufd) {
    if (errno == ELOOP) {
      utils::get_logger()->error(
          "grant_write_access: path is a symlink, rejecting: {}",
          path.string());
      return false;
    }
    if (errno == ENOTDIR) {
      ufd.reset(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
      if (!ufd) {
        if (errno == ELOOP) {
          utils::get_logger()->error(
              "grant_write_access: file path is symlink, rejecting: {}",
              path.string());
          return false;
        }
        utils::get_logger()->error(
            "grant_write_access: open file failed for {}: {}", path.string(),
            strerror(errno));
        return false;
      }
    } else {
      utils::get_logger()->error("grant_write_access: open {} failed: {}",
                                 path.string(), strerror(errno));
      return false;
    }
  }

  struct stat st;
  if (fstat(ufd.get(), &st) != 0) {
    ufd.reset();
    utils::get_logger()->error("grant_write_access: fstat failed for {}: {}",
                               path.string(), strerror(errno));
    return false;
  }

  mode_t new_mode = st.st_mode | (S_IRGRP | S_IWGRP | S_IXGRP);
  if (S_ISDIR(st.st_mode)) {
    new_mode |= S_IXGRP;
  }
  if (fchmod(ufd.get(), new_mode) != 0) {
    ufd.reset();
    utils::get_logger()->error("grant_write_access: fchmod failed for {}: {}",
                               path.string(), strerror(errno));
    return false;
  }
  ufd.reset();

  if (fs::is_directory(path)) {
    set_sgid(path);
  }

  utils::get_logger()->info("Granted group write access: {} -> group {}",
                            path.string(), username);
  return true;
}

bool Graft::revoke_write_access(const fs::path &path,
                                const std::string &username) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username for revoke: {}", username);
    return false;
  }

  utils::unique_fd ufd(
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW));
  bool is_dir = true;
  if (!ufd) {
    if (errno == ELOOP) {
      utils::get_logger()->error(
          "revoke_write_access: path is a symlink, rejecting: {}",
          path.string());
      return false;
    }
    if (errno == ENOTDIR) {
      is_dir = false;
      ufd.reset(::open(path.c_str(), O_RDONLY | O_NOFOLLOW));
      if (!ufd) {
        if (errno == ELOOP) {
          utils::get_logger()->error(
              "revoke_write_access: file path is symlink, rejecting: {}",
              path.string());
          return false;
        }
        utils::get_logger()->warn(
            "revoke_write_access: open file failed for {}: {}", path.string(),
            strerror(errno));
      }
    } else {
      utils::get_logger()->warn("revoke_write_access: open {} failed: {}",
                                path.string(), strerror(errno));
    }
  }

  bool ok = true;

  if (ufd) {
    struct stat st;
    if (fstat(ufd.get(), &st) == 0) {
      mode_t new_mode = st.st_mode;
      if (is_dir) {
        new_mode &= ~S_ISGID;
      }
      new_mode &= ~(S_IRGRP | S_IWGRP | S_IXGRP);
      if (fchmod(ufd.get(), new_mode) != 0) {
        utils::get_logger()->warn(
            "revoke_write_access: fchmod failed for {}: {}", path.string(),
            strerror(errno));
        ok = false;
      }
    }
    ufd.reset();
  }

  // User/group cleanup must be idempotent.  cmd_rm removes the Linux user and
  // its primary group in Step 3 before calling revoke_write_access() in Step 4,
  // so the group is normally already gone here.  Running gpasswd -d against a
  // deleted group fails with "group ... does not exist in /etc/group" and used
  // to emit a misleading warning even though the desired end state (no group
  // membership, no write access) was already reached.
  const bool user_exists = (getpwnam(username.c_str()) != nullptr);
  struct group *gr = getgrnam(username.c_str());
  if (!gr) {
    utils::get_logger()->debug(
        "Group '{}' already removed; skipping group membership cleanup",
        username);
  } else {
    if (user_exists) {
      auto gpasswd_result =
          utils::exec_safe({"gpasswd", "-d", username, username});
      if (gpasswd_result.exit_code != 0) {
        // [log-review] warn:降级自error——组仍存在但用户已不在成员列表属幂等
        // 预期场景，项目权限已撤销；保留 warning 以暴露未清理的组成员状态，
        // 下次 am rm 或人工可重试
        utils::get_logger()->warn(
            "gpasswd -d did not remove '{}' from group '{}' (exit={}): {}",
            username, username, gpasswd_result.exit_code,
            gpasswd_result.stderr_output);
      }
    } else {
      utils::get_logger()->debug(
          "User '{}' already removed; skipping gpasswd -d", username);
    }

    // Safety check: only delete group if it has no other members.  An attacker
    // could add themselves or another user to the ai-user's group before
    // revoke, causing groupdel to fail or remove a legitimate group used by
    // others.  This prevents accidental DoS on shared groups.
    bool has_others = false;
    for (char **mem = gr->gr_mem; *mem != nullptr; ++mem) {
      if (std::string(*mem) != username) {
        has_others = true;
        break;
      }
    }
    if (has_others) {
      utils::get_logger()->warn("Group '{}' has other members besides '{}', "
                                "skipping groupdel to avoid DoS",
                                username, username);
    } else {
      utils::exec_safe({"groupdel", username});
    }
  }

  utils::get_logger()->info("Revoked write access: {} from group {}",
                            path.string(), username);
  return ok;
}

std::vector<MountEntry> Graft::health_check() const {
  auto mounts = get_mount_cache();
  std::vector<MountEntry> issues;

  for (const auto &m : mounts) {
    std::error_code ec;

    // Virtual filesystems (proc, tmpfs, beegfs_nodev, etc.) have no real
    // device backing — check target existence since source is not a real
    // path.  Detection uses fstype when available, falls back to source
    // heuristic for backward compat.
    bool is_virtual_device = is_virtual_source(m.source.string(), m.fstype);

    if (is_virtual_device) {
      // Virtual device: check if target (mount point) exists and is accessible
      if (!fs::exists(m.target, ec)) {
        MountEntry broken = m;
        broken.active = false;
        issues.push_back(broken);
      }
    } else {
      // Real path source: check if source exists
      if (!fs::exists(m.source, ec)) {
        MountEntry broken = m;
        broken.active = false;
        issues.push_back(broken);
        continue;
      }

      // Stale mount detection.
      // Background: a bind mount becomes stale when its source is deleted.
      // The reliable, filesystem-agnostic signal is that stat() on the target
      // fails (target becomes inaccessible). We intentionally do NOT compare
      // inode/device numbers: on distributed filesystems such as BeeGFS, bind
      // mount targets do not preserve the source's inode, so an inode
      // comparison would flag every healthy BeeGFS mount as stale and trigger
      // spurious umount + mount-point removal (data-loss risk). See issue
      // 2026-06-23-2026-06-23-09-10-42-810-info-Stale-mount.md for the
      // false-positive that destroyed /mnt/beegfs_data/.../.local/bin.
      struct stat target_st;
      bool target_stat_ok = (stat(m.target.c_str(), &target_st) == 0);

      if (!target_stat_ok) {
        // Target inaccessible — truly stale mount (all filesystems).
        MountEntry broken = m;
        broken.active = false;
        issues.push_back(broken);
      }
    }
  }

  return issues;
}

} // namespace ai_mirror::core

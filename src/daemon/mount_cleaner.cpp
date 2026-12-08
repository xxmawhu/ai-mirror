// DESIGN BACKGROUND
// mount_cleaner 负责识别并清理无法再通过路径访问的 bind 挂载：源 inode 被
// 原子替换后内核在 mountinfo root 字段标记 "//deleted"，或源路径已不存在，
// 或沙箱 home 被删除导致挂载点父目录消失。旧实现读 /proc/mounts，其 device
// 列是 "beegfs_nodev" 虚拟名，无法重建源路径，且会把所有 beegfs bind 误判为
// 陈旧。 DESIGN RATIONALE
// 统一改读 /proc/self/mountinfo 并用 parent_target + root 重建真实源路径，
// 判据全部是内核给出的事实（"//deleted" 标记、路径存在性），不使用活跃度
// 经验阈值。 EVIDENCE
// issue 20261208_mount-overload（98.7 顶层挂载点 6033，255 条源已删除 bind）；
// log/mount-stale-snapshot.20261208.txt 记录清理前快照。
#include "ai_mirror/daemon/mount_cleaner.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/vfs_util.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include <algorithm>
#include <fstream>
#include <pwd.h>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>

namespace fs = std::filesystem;

namespace ai_mirror::daemon {

namespace {
bool is_path_under(const std::string &path, const std::string &prefix) {
  if (path.find(prefix) != 0)
    return false;
  return path.length() == prefix.length() || path[prefix.length()] == '/';
}
} // namespace

MountCleaner::MountCleaner(const std::string &user_prefix)
    : prefix_(user_prefix) {}

std::vector<fs::path> MountCleaner::find_stale_mounts() {
  std::vector<fs::path> stale;

  // Collect ai-user home directories with validate_username check
  // (same logic as Graft::parse_mount_table for consistency)
  std::vector<std::string> ai_homes;
  setpwent();
  while (auto *pw = getpwent()) {
    std::string name(pw->pw_name);
    bool legacy = name.length() > prefix_.length() &&
                  name.substr(0, prefix_.length()) == prefix_;
    bool current = core::is_ai_user_home(fs::path(pw->pw_dir));
    if ((legacy || current) && utils::validate_username(name) &&
        std::string(pw->pw_dir).find('/') == 0) {
      ai_homes.push_back(pw->pw_dir);
    }
  }
  endpwent();

  auto under_ai_home = [&ai_homes](const std::string &path) {
    for (const auto &home : ai_homes) {
      if (path.size() > home.size() &&
          path.compare(0, home.size(), home) == 0 && path[home.size()] == '/') {
        return true;
      }
    }
    return false;
  };

  // Read /proc/self/mountinfo: it carries the reconstructed bind source in the
  // root field, unlike /proc/mounts whose device column is the virtual
  // "beegfs_nodev" name.  A mount is stale when:
  //   1. the kernel marked the source inode unlinked ("//deleted"), or
  //   2. the reconstructed source path does not exist, or
  //   3. the mount target's parent directory no longer exists (orphaned
  //      sandbox whose home was removed).
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi)
    return stale;

  std::unordered_map<int, std::string> parent_targets;
  struct Candidate {
    int parent_id;
    std::string root;
    std::string target;
  };
  std::vector<Candidate> candidates;

  std::string line;
  while (std::getline(mi, line)) {
    std::istringstream iss(line);
    int id, parent_id;
    std::string dev, root, target, options, sep, fstype, source;
    if (!(iss >> id >> parent_id >> dev >> root >> target >> options))
      continue;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail() || !(iss >> fstype >> source))
      continue;
    parent_targets[id] = target;
    if (root != "/" && under_ai_home(target)) {
      candidates.push_back({parent_id, root, target});
    }
  }

  for (const auto &c : candidates) {
    auto pit = parent_targets.find(c.parent_id);
    if (pit == parent_targets.end() || c.root.empty() || c.root[0] != '/')
      continue;
    std::string abs_source = pit->second + c.root;
    bool unlinked = core::strip_deleted_bind_marker(abs_source);

    struct stat src_st;
    bool src_ok = (::stat(abs_source.c_str(), &src_st) == 0);

    // Parent of the mount target must still exist; if it was removed the
    // mount is orphaned and can never be reached through its path.
    fs::path parent = fs::path(c.target).parent_path();
    std::error_code ec;
    bool parent_ok = fs::is_directory(parent, ec);

    if (unlinked || !src_ok || !parent_ok) {
      stale.push_back(fs::path(c.target));
      utils::get_logger()->warn(
          "Stale mount: target={} source={} unlinked={} source_exists={} "
          "parent_exists={}",
          c.target, abs_source, unlinked, src_ok, parent_ok);
    }
  }

  return stale;
}

int MountCleaner::force_cleanup(const std::vector<fs::path> &mounts) {
  std::vector<std::string> ai_homes;
  setpwent();
  while (auto *pw = getpwent()) {
    std::string name(pw->pw_name);
    bool legacy = name.length() > prefix_.length() &&
                  name.substr(0, prefix_.length()) == prefix_;
    bool current = core::is_ai_user_home(fs::path(pw->pw_dir));
    if ((legacy || current) && utils::validate_username(name) &&
        std::string(pw->pw_dir).find('/') == 0) {
      ai_homes.push_back(pw->pw_dir);
    }
  }
  endpwent();

  int cleaned = 0;
  for (const auto &m : mounts) {
    std::string ms = m.string();

    bool is_ai_user_mount = false;
    for (const auto &home : ai_homes) {
      if (ms.find(home) == 0 &&
          (ms.length() == home.length() || ms[home.length()] == '/')) {
        is_ai_user_mount = true;
        break;
      }
    }
    if (!is_ai_user_mount) {
      utils::get_logger()->warn("Skipping non-ai-user mount in cleanup: {}",
                                ms);
      continue;
    }

    auto result = utils::exec_safe({"umount", "-l", ms});
    if (result.exit_code == 0) {
      cleaned++;
      utils::get_logger()->debug("Lazy unmounted: {}", ms);
    } else {
      utils::get_logger()->error("Failed to unmount {}: {}", ms,
                                 result.stderr_output);
    }
  }
  return cleaned;
}

int MountCleaner::cleanup_for_user(const std::string &username) {
  if (!utils::validate_username(username))
    return 0;

  std::vector<fs::path> user_mounts;

  std::ifstream mounts("/proc/mounts");
  std::string line;
  std::string user_home = utils::get_home_dir(username);
  if (user_home.empty()) {
    utils::get_logger()->warn("Cannot determine home for user {}", username);
    return 0;
  }

  while (std::getline(mounts, line)) {
    std::istringstream iss(line);
    std::string device, mount_point;
    iss >> device >> mount_point;

    if (is_path_under(mount_point, user_home)) {
      user_mounts.push_back(fs::path(mount_point));
    }
  }

  return force_cleanup(user_mounts);
}

} // namespace ai_mirror::daemon

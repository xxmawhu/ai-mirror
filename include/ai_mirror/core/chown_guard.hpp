#pragma once

#include "ai_mirror/core/mountinfo.hpp"
#include "ai_mirror/core/path_key.hpp"
#include "ai_mirror/utils/shell.hpp"

#include <filesystem>
#include <fstream>
#include <grp.h>
#include <pwd.h>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 规范化路径用于安全比较，缺失尾部按词法补齐，失败时返回空。
/// @param p 待规范化路径
/// @return 规范化路径键；无法解析时返回空路径
inline fs::path canonical_for_guard(const fs::path &p) {
  if (p.empty()) {
    return {};
  }
  std::error_code ec;
  fs::path resolved = fs::weakly_canonical(fs::absolute(p, ec), ec);
  if (ec) {
    resolved = fs::absolute(p, ec);
    if (ec) {
      return {};
    }
  }
  return fs::path(path_key(resolved));
}

/// 返回禁止整体改属主的主用户 home 根列表。
/// @param main_user 主用户名；空时取生效用户
/// @return 规范化 home 根列表（去重）
inline std::vector<fs::path>
protected_main_home_roots(const std::string &main_user) {
  std::vector<fs::path> roots;
  auto add = [&roots](const std::string &home) {
    if (home.empty()) {
      return;
    }
    fs::path canon = canonical_for_guard(fs::path(home));
    if (canon.empty()) {
      return;
    }
    for (const auto &existing : roots) {
      if (path_key(existing) == path_key(canon)) {
        return;
      }
    }
    roots.push_back(canon);
  };
  std::string user = main_user;
  if (user.empty()) {
    user = utils::get_effective_username();
  }
  if (!user.empty()) {
    add(utils::get_home_dir(user));
  }
  add(utils::get_effective_home());
  return roots;
}

/// 判断候选路径是否等于主用户 home 根或为其祖先，根目录始终受保护。
/// @param candidate 待判定路径
/// @param protected_roots 主用户 home 根列表
/// @return 命中受保护根/祖先或输入不可解析时为 true
inline bool is_protected_home_root_or_ancestor(
    const fs::path &candidate, const std::vector<fs::path> &protected_roots) {
  fs::path canon = canonical_for_guard(candidate);
  const std::string key = path_key(canon);
  if (key.empty() || key == "/") {
    return true;
  }
  for (const auto &root : protected_roots) {
    const std::string root_key = path_key(canonical_for_guard(root));
    if (root_key.empty() || root_key == "/") {
      continue;
    }
    if (path_is_under(root_key, key)) {
      return true;
    }
  }
  return false;
}

/// 判断目标路径是否等于或位于边界目录下，根目录与空值拒绝。
/// @param target 目标路径
/// @param boundary 边界目录
/// @return 严格受边界包含时为 true
inline bool is_within_boundary(const fs::path &target,
                               const fs::path &boundary) {
  fs::path canon_target = canonical_for_guard(target);
  fs::path canon_boundary = canonical_for_guard(boundary);
  const std::string target_key = path_key(canon_target);
  const std::string boundary_key = path_key(canon_boundary);
  if (target_key.empty() || boundary_key.empty() || boundary_key == "/") {
    return false;
  }
  return path_is_under(target_key, boundary_key);
}

/// 运行期校验 uid/gid 能被本地 passwd/group 数据库解析。
/// @param uid 用户 uid
/// @param gid 用户 gid
/// @return 两者均可解析时为 true
inline bool runtime_uid_gid_resolvable(uid_t uid, gid_t gid) {
  return getpwuid(uid) != nullptr && getgrgid(gid) != nullptr;
}

/// 将用户名对应的 uid/gid 立即复制为数值。
/// @param username 用户名
/// @param uid 输出用户 uid
/// @param gid 输出用户 gid
/// @return 用户存在时为 true，否则为 false 且不改输出
inline bool resolve_user_uid_gid(const std::string &username, uid_t &uid,
                                 gid_t &gid) {
  struct passwd *pw = getpwnam(username.c_str());
  if (!pw) {
    return false;
  }
  uid = pw->pw_uid;
  gid = pw->pw_gid;
  return true;
}

/// 从 mountinfo 文本解析挂载点路径键集合。
/// @param in mountinfo 输入流
/// @return 规范化挂载点键集合
inline std::unordered_set<std::string>
parse_mount_point_keys(std::istream &in) {
  std::unordered_set<std::string> keys;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    int id = 0;
    int parent_id = 0;
    std::string dev;
    std::string root;
    std::string mount_point;
    std::string options;
    if (!(iss >> id >> parent_id >> dev >> root >> mount_point >> options)) {
      continue;
    }
    const fs::path canon =
        canonical_for_guard(fs::path(unescape_mountinfo_field(mount_point)));
    if (!canon.empty()) {
      keys.insert(path_key(canon));
    }
  }
  return keys;
}

/// 读取当前进程的挂载点快照。
/// @return /proc/self/mountinfo 的挂载点键集合；打开失败返回空集
inline std::unordered_set<std::string> collect_mount_point_keys() {
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi) {
    return {};
  }
  return parse_mount_point_keys(mi);
}

/// 判断路径是否为挂载点，挂载点共享源 inode 不得 chown/chmod。
/// @param p 待判定路径
/// @param keys 挂载点键集合
/// @return 命中挂载点时为 true
inline bool is_mount_point_key(const fs::path &p,
                               const std::unordered_set<std::string> &keys) {
  const fs::path canon = canonical_for_guard(p);
  if (canon.empty()) {
    return false;
  }
  return keys.count(path_key(canon)) != 0;
}

/// 组合校验 chown 目标：身份可解析、位于边界内且不触碰受保护根/祖先。
/// @param target 目标路径
/// @param boundary 边界目录
/// @param owner_uid 目标 uid
/// @param owner_gid 目标 gid
/// @param protected_roots 主用户 home 根列表
/// @return 全部校验通过时为 true
inline bool is_safe_chown_target(const fs::path &target,
                                 const fs::path &boundary, uid_t owner_uid,
                                 gid_t owner_gid,
                                 const std::vector<fs::path> &protected_roots) {
  if (!runtime_uid_gid_resolvable(owner_uid, owner_gid)) {
    return false;
  }
  if (!is_within_boundary(target, boundary)) {
    return false;
  }
  if (is_protected_home_root_or_ancestor(boundary, protected_roots)) {
    return false;
  }
  if (is_protected_home_root_or_ancestor(target, protected_roots)) {
    return false;
  }
  return true;
}

/// 判断已存在的目标是否允许执行 fchown，已挂载目标共享源 inode 必须跳过。
/// @param target 目标路径
/// @param boundary 边界目录
/// @param mounted 目标是否为挂载点
/// @param owner_uid 目标 uid
/// @param owner_gid 目标 gid
/// @param protected_roots 主用户 home 根列表
/// @return 允许 fchown 时为 true
inline bool
can_chown_existing_target(const fs::path &target, const fs::path &boundary,
                          bool mounted, uid_t owner_uid, gid_t owner_gid,
                          const std::vector<fs::path> &protected_roots) {
  if (mounted) {
    return false;
  }
  return is_safe_chown_target(target, boundary, owner_uid, owner_gid,
                              protected_roots);
}

} // namespace ai_mirror::core

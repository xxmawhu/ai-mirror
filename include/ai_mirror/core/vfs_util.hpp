#pragma once

#include <string>
#include <string_view>
#include <unordered_set>

namespace ai_mirror::core {

/// Known virtual/pseudo filesystem types from /proc/mounts column 3.
/// These filesystems have no real device backing them — their "source"
/// column is a virtual device name (proc, tmpfs, none, etc.) rather than
/// a device path or network path.  Source is from Linux kernel docs
/// (Documentation/filesystems/) and common practice.
///
/// ⚠️ IMPORTANT: This is the FSTYPE column (column 3) of /proc/mounts,
/// NOT the device column (column 1).  For example, BeeGFS has:
///   device=beegfs_nodev, fstype=beegfs
/// So "beegfs" goes in this list, NOT "beegfs_nodev".
///
/// When a mount has one of these fstypes, we skip ::stat() on its source
/// and omit source_stat from serialized output.
inline const std::unordered_set<std::string> &virtual_fstypes() {
  static const std::unordered_set<std::string> types{
      "proc",    "tmpfs",   "devtmpfs",    "sysfs",       "cgroup",
      "cgroup2", "devpts",  "none",        "binfmt_misc", "configfs",
      "debugfs", "tracefs", "securityfs",  "pstore",      "hugetlbfs",
      "mqueue",  "fusectl", "efivarfs",    "bpf",         "autofs",
      "overlay", "aufs",    "fuse.portal", "beegfs",
  };
  return types;
}

/// Returns true if the given fstype is a known virtual filesystem.
/// Virtual filesystems have no real device backing — stat() on their
/// "source" column would fail or return all-zero stat data.
inline bool is_virtual_fstype(const std::string &fstype) {
  return virtual_fstypes().count(fstype) > 0;
}

/// Fallback heuristic: if fstype is unknown/empty, check if the source
/// path looks like a real path (starts with '/') or a network path
/// (contains ':').  Returns false for empty source and virtual device
/// names (proc, tmpfs, etc.).
inline bool is_virtual_source_fallback(const std::string &source) {
  // Empty source → virtual (cleared by update_state_mounts)
  if (source.empty())
    return true;
  // Real paths start with '/', network paths like //server/share start with '/'
  if (source[0] == '/')
    return false;
  // Network filesystems (NFS: server:/path, CIFS: //server/share)
  // // is handled above (starts with '/'), so remaining non-'/' sources
  // are virtual device names like proc, tmpfs, beegfs_nodev, or NFS paths.
  // NFS sources (server:/path) do not start with '/' — we rely on fstype
  // to distinguish NFS (nfs4, nfs) from virtual devices.
  // Without fstype, assume virtual (conservative: skip stat rather than
  // stat a pseudo-device name that would always fail).
  return true;
}

/// Combined check: use fstype if available, fall back to source heuristic.
///
/// Logic:
/// 1. If fstype is a known virtual type (proc, tmpfs, beegfs, ...) → virtual
/// 2. If fstype is empty → use source heuristic (source.empty() ||
/// source[0]!='/')
/// 3. Otherwise (known non-virtual fstype like ext4, nfs4) → not virtual
///
/// ⚠️ When adding a new virtual filesystem, add its FSTYPE (column 3 of
/// /proc/mounts) to virtual_fstypes(), NOT its device name (column 1).
/// For BeeGFS: device=beegfs_nodev, fstype=beegfs → add "beegfs".
inline bool is_virtual_source(const std::string &source,
                              const std::string &fstype) {
  if (!fstype.empty()) {
    return is_virtual_fstype(fstype);
  }
  return is_virtual_source_fallback(source);
}

/// 还原 /proc/self/mountinfo 的八进制转义（空格写成 \040 等）。
///
/// mountinfo 的第 4/5 字段对空格、制表、换行、反斜杠做八进制转义，
/// 直接与真实路径比较会漏判含空格的挂载点，故统一还原后再比较。
/// @param field mountinfo 原始字段
/// @return 还原后的路径
inline std::string unescape_mount_field(const std::string &field) {
  std::string out;
  out.reserve(field.size());
  for (std::size_t i = 0; i < field.size(); ++i) {
    if (field[i] == '\\' && i + 3 < field.size() && field[i + 1] >= '0' &&
        field[i + 1] <= '7' && field[i + 2] >= '0' && field[i + 2] <= '7' &&
        field[i + 3] >= '0' && field[i + 3] <= '7') {
      out.push_back(static_cast<char>(((field[i + 1] - '0') << 6) |
                                      ((field[i + 2] - '0') << 3) |
                                      (field[i + 3] - '0')));
      i += 3;
    } else {
      out.push_back(field[i]);
    }
  }
  return out;
}

/// 去除 bind 源路径末尾的内核 "//deleted" 标记。
///
/// /proc/self/mountinfo 在 bind 源 inode 被 unlink 后于 root 字段追加该标记。
/// 返回去掉标记后的原路径；调用方据此判断重挂或卸载。
/// @param path 待处理的绝对源路径，命中时原地修改
/// @return 命中并去除标记返回 true，否则 false
inline bool strip_deleted_bind_marker(std::string &path) {
  static const std::string marker = "//deleted";
  if (path.size() >= marker.size() &&
      path.compare(path.size() - marker.size(), marker.size(), marker) == 0) {
    path.erase(path.size() - marker.size());
    return true;
  }
  return false;
}

} // namespace ai_mirror::core

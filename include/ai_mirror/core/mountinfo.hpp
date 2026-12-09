#pragma once

#include <cerrno>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mount.h>
#include <system_error>
#include <vector>

namespace ai_mirror::core {

/// /proc/self/mountinfo 的单行记录。
struct MountinfoEntry {
  int id{0};
  int parent{0};
  std::string dev;    ///< major:minor 设备号
  std::string root;   ///< bind 根路径，相对文件系统根
  std::string target; ///< 挂载点
  std::string options;
  std::string fstype;
  std::string source;
};

/// 还原 mountinfo 对 root/target 字段的八进制转义（空格写作 \040）。
/// @param field mountinfo 原始字段
/// @return 还原后的路径
inline std::string unescape_mountinfo_field(const std::string &field) {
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

/// 判断选项列表中是否含指定完整选项（"ro,relatime" 含 "ro"，
/// "errors=remount-ro" 不含）。
/// @param options 逗号分隔的挂载选项
/// @param option 待查选项名
/// @return 命中返回 true
inline bool has_mount_option(const std::string &options,
                             const std::string &option) {
  std::size_t pos = 0;
  while (pos <= options.size()) {
    std::size_t end = options.find(',', pos);
    if (end == std::string::npos)
      end = options.size();
    std::size_t eq = options.find('=', pos);
    std::size_t value_end = (eq != std::string::npos && eq < end) ? eq : end;
    if (value_end - pos == option.size() &&
        options.compare(pos, option.size(), option) == 0) {
      return true;
    }
    if (end == options.size())
      break;
    pos = end + 1;
  }
  return false;
}

/// 解析 mountinfo 文本，跳过格式错误行。
/// @param text mountinfo 全部内容
/// @return 按出现顺序的记录列表
inline std::vector<MountinfoEntry> parse_mountinfo(const std::string &text) {
  std::vector<MountinfoEntry> entries;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream iss(line);
    MountinfoEntry e;
    std::string sep;
    if (!(iss >> e.id >> e.parent >> e.dev >> e.root >> e.target >> e.options))
      continue;
    while (iss >> sep && sep != "-") {
    }
    if (iss.fail() || !(iss >> e.fstype >> e.source))
      continue;
    e.root = unescape_mountinfo_field(e.root);
    e.target = unescape_mountinfo_field(e.target);
    entries.push_back(std::move(e));
  }
  return entries;
}

/// 按路径剥离最上面一层挂载。
/// 用 umount2(2) 而非 `umount -l`：util-linux 先按路径匹配自身挂载表，对
/// BeeGFS 文件级 bind 恒报 "not mounted"（2026-12-09 实测 462/462 失败）。
/// @param target 挂载点路径
/// @param error 失败原因（成功或已非挂载点时不清空）
/// @return 该路径已不是挂载点返回 true；权限不足等其他错误返回 false
inline bool lazy_umount(const std::string &target,
                        std::string *error = nullptr) {
  if (::umount2(target.c_str(), MNT_DETACH) == 0)
    return true;
  const int err = errno;
  // EINVAL/ENOENT：该路径已不是挂载点（已剥离或本无挂载）
  if (err == EINVAL || err == ENOENT)
    return true;
  if (error != nullptr)
    *error = std::error_code(err, std::generic_category()).message();
  return false;
}

/// 统计同一路径上的挂载层数。
/// @param target 挂载点路径
/// @return 层数，0 表示该路径无挂载
inline int mount_layer_count(const std::string &target) {
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi)
    return 0;
  std::stringstream buf;
  buf << mi.rdbuf();
  int n = 0;
  for (const auto &e : parse_mountinfo(buf.str())) {
    if (e.target == target)
      ++n;
  }
  return n;
}

/// 重建 bind 挂载项的绝对源路径。
/// @param entries 同一 mountinfo 的全部记录
/// @param bind 待重建的 bind 记录
/// @return 绝对源路径；同设备无 root 为 "/" 的挂载点时返回空串
inline std::string bind_source_of(const std::vector<MountinfoEntry> &entries,
                                  const MountinfoEntry &bind) {
  if (bind.root.empty() || bind.root[0] != '/')
    return {};
  for (const auto &e : entries) {
    if (e.dev == bind.dev && e.root == "/") {
      std::string base = e.target;
      if (!base.empty() && base.back() == '/')
        base.pop_back();
      return base + bind.root;
    }
  }
  return {};
}

} // namespace ai_mirror::core

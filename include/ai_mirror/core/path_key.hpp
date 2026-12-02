#pragma once

#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 路径键规范化：lexically_normal 后去除尾斜杠，保留根 "/"。
/// @param p 待规范化路径，可为空
/// @return 规范化字符串；空输入返回空串
inline std::string path_key(const fs::path &p) {
  if (p.empty()) {
    return {};
  }
  std::string key = p.lexically_normal().string();
  while (key.size() > 1 && key.back() == '/') {
    key.pop_back();
  }
  return key;
}

/// 纯词法前缀判定：path 等于 prefix 或位于其下，以 '/' 为边界。
/// @param path 待判定路径
/// @param prefix 前缀路径；空串返回 false，"/" 覆盖任意绝对路径
/// @return path 位于 prefix 之下（含相等）时为 true
inline bool path_is_under(const fs::path &path, const fs::path &prefix) {
  const std::string prefix_key = path_key(prefix);
  if (prefix_key.empty()) {
    return false;
  }
  const std::string path_str = path_key(path);
  if (prefix_key == "/") {
    return !path_str.empty() && path_str.front() == '/';
  }
  if (path_str.size() < prefix_key.size() ||
      path_str.compare(0, prefix_key.size(), prefix_key) != 0) {
    return false;
  }
  return path_str.size() == prefix_key.size() ||
         path_str[prefix_key.size()] == '/';
}

} // namespace ai_mirror::core

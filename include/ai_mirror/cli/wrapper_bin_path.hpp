// am wrapper 的实现二进制解析规则。
//
// 背景（issue 1f953ce5）：`install.sh` 先装 wrapper `am` 后装 `ai-mirror-bin`，
// 窗口内登录 shell 的 `eval "$(am init bash)"` 会命中 wrapper 并向 stderr 打印
// `ai-mirror binary not found`，污染调用方日志。因此 wrapper 解析实现二进制时
// 优先自身同目录：安装顺序正确时两者同目录；窗口内 wrapper 尚不存在，
// `command -v am` 直接失败，不再产生噪声。
#pragma once

#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>

namespace ai_mirror::cli {

// 解析 am wrapper 要 exec 的实现二进制：
//   1) `<wrapper 路径>/../ai-mirror-bin`（与 wrapper
//   同目录，随安装/升级原子替换） 2) 固定安装路径 fallback（自定义 PREFIX
//   或历史布局）
// 两处都不存在时返回空字符串，由调用方静默失败。
inline std::string resolve_real_bin(const std::filesystem::path &wrapper_path,
                                    const std::string &fallback) {
  auto usable = [](const std::filesystem::path &p) {
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || ec) {
      return false;
    }
    return ::access(p.c_str(), X_OK) == 0;
  };
  if (!wrapper_path.empty()) {
    auto candidate = wrapper_path.parent_path() / "ai-mirror-bin";
    if (usable(candidate)) {
      return candidate.string();
    }
  }
  if (usable(fallback)) {
    return fallback;
  }
  return {};
}

} // namespace ai_mirror::cli

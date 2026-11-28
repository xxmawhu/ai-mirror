// DESIGN BACKGROUND
// am-mount-watch 与 do_configure 每轮对每个 AI 用户调用
// `loginctl disable-linger <user>`，以持续压制 linger 自启。本机
// 547 个 AI 用户中实际只有 1 个 linger 标记文件，绝大多数调用是空转。
// logind 不可用时单次 D-Bus 调用会等满 service_start_timeout=25000ms
// （实测 `loginctl show-user maxx` 25.019s），逐用户串行使一轮巡检从
// 分钟级放大到 39-42 分钟，并持续向 login1 施压，拖慢 pam_systemd
// 建会话（ssh / am cd 卡 25-30s）。
// DESIGN RATIONALE
// linger 状态的唯一权威是 logind 自己维护的
// /var/lib/systemd/linger/<user> 标记文件（enable-linger 创建、
// disable-linger 删除），读一次本地文件即可判定，无需 D-Bus 往返。
// 只在标记文件存在时才调用 disable-linger，既保留 linger 防护语义，
// 又把每轮调用数从 547 降到真实 linger 用户数（本机 1，且主用户被
// 跳过 → 0）。
// EVIDENCE
// 节点 98.7（2026-11-28）：`/var/lib/systemd/linger` 仅 maxx 一个
// 0 字节文件；`loginctl show-user maxx` rc=1 耗时 25.019s；
// mount-watch.log 中相邻 starting→finished 为 39m50s/41m24s/42m48s。
// tests/unit/test_linger_state.cpp 覆盖存在/缺失/非法用户名/错误目录。

#include "ai_mirror/core/linger.hpp"

#include <cstddef>
#include <system_error>

namespace ai_mirror::core {

namespace {

/// 用户名可安全拼接为单级文件名的最长长度。
constexpr std::size_t kMaxUsernameLength = 64;

/// 判断用户名能否安全拼进 linger 目录（单级文件名）。
/// ALGORITHM: 拒绝空串/超长/`.`/`..`/路径分隔符/控制字符。
/// RATIONALE: 用户名来自 /etc/passwd，仍按最小信任校验，避免拼出
///            目录穿越路径。
bool is_safe_username(const std::string &username) {
  if (username.empty() || username.size() > kMaxUsernameLength) {
    return false;
  }
  if (username == "." || username == "..") {
    return false;
  }
  for (const char c : username) {
    const auto uc = static_cast<unsigned char>(c);
    if (uc < 0x20 || uc == 0x7f || c == '/' || c == '\\') {
      return false;
    }
  }
  return true;
}

} // namespace

/// ALGORITHM: 校验用户名 → stat linger_dir/username → 返回 exists。
/// EDGE CASES:
///   - 非法用户名：返回 true（保守，宁可多调一次 disable-linger）
///   - stat 报错（EACCES/EIO 等）：返回 true（不能判定就不放宽防护）
///   - ENOENT：exists 返回 false 且 ec 为空 → 正常返回 false
bool is_linger_enabled_in(const std::string &username,
                          const std::filesystem::path &linger_dir) {
  if (!is_safe_username(username)) {
    return true;
  }
  std::error_code ec;
  const bool exists = std::filesystem::exists(linger_dir / username, ec);
  if (ec) {
    return true;
  }
  return exists;
}

bool is_linger_enabled(const std::string &username) {
  return is_linger_enabled_in(username, std::filesystem::path(kLingerStateDir));
}

} // namespace ai_mirror::core

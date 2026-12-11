// DESIGN BACKGROUND
// `am cd` 每次调用 `ssh -tt <ai_user>@localhost`，pam_systemd 每次都注册一个
// logind 会话。systemd v255 的全局上限硬编码 8192（logind-core.c），打满后
// 所有新登录不再获得会话（issue 3a6cfe88：2026-12-07 数小时产生 7647 个）。
//
// 为什么会泄漏：am 把 AI 用户的 user@<uid>.service 覆盖为 ExecStart=/bin/false
// 并禁用 linger，logind 的 session scope 立即 abandoned；关闭时 systemd v255
// 无法完成 stop job，会话永久停在 closing（实测 8192 个会话中 7988 个
// closing，仅 58 个仍有 scope 单元）。
//
// DESIGN RATIONALE
// 1. am 侧无法阻止每次交互 SSH 注册会话（ssh -tt 语义 + root.md 的 SSH-only
//    操作通道），但可以设置上界：达到硬上限一半即拒绝新建，先失败在 am 侧，
//    保留系统登录与运维余量（fail-closed，不静默降级）。
// 2. 计数以 `/run/systemd/sessions` 状态文件为权威（与 issue 复现口径一致），
//    不解析 loginctl 输出（D-Bus 在会话耗尽时同样不可用）。
// 3. 纯函数便于单测；目录可注入，测试不依赖本机 logind 状态。

#include "ai_mirror/core/logind_session.hpp"

#include <system_error>

namespace ai_mirror::core {
namespace fs = std::filesystem;

unsigned count_logind_sessions(const fs::path &dir, std::string *error) {
  unsigned count = 0;
  std::error_code ec;
  fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied,
                            ec);
  if (ec) {
    if (error != nullptr)
      *error = ec.message();
    return 0;
  }
  for (const auto &entry : it) {
    const std::string name = entry.path().filename().string();
    // `<id>.ref` 是 logind 的引用计数文件，不是会话本身。
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".ref") == 0)
      continue;
    std::error_code sec;
    if (!fs::is_regular_file(entry.path(), sec))
      continue;
    ++count;
  }
  return count;
}

bool allow_new_interactive_session(unsigned session_count,
                                   unsigned soft_limit) {
  return session_count < soft_limit;
}

std::string session_limit_reason(unsigned session_count, unsigned soft_limit) {
  return "logind sessions " + std::to_string(session_count) + "/" +
         std::to_string(kLogindSessionHardLimit) + " reached am soft limit " +
         std::to_string(soft_limit) +
         "; refusing to create another `am cd` SSH session. Stale sessions are "
         "not reclaimed by am (systemd v255 keeps them in 'closing'); ask the "
         "operator to restart systemd-logind "
         "(server-manager: scripts/restart-logind-clear-stale-sessions.sh).";
}

} // namespace ai_mirror::core

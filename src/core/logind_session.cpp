// DESIGN BACKGROUND
// `am cd` 每次调用 `ssh -tt <ai_user>@localhost`，pam_systemd 每次都注册一个
// logind 会话。systemd v255 的全局上限硬编码 8192（logind-core.c），打满后
// 所有新登录不再获得会话（issue 3a6cfe88：2026-12-07 数小时产生 7647 个）。
//
// 为什么会泄漏：`ssh -tt` 的每个 pty 由 pam_systemd 注册为 logind 会话，会话
// 进程位于 `session-<id>.scope`。会话关闭时 systemd v255 先
// manager_abandon_scope()；`KillUserProcesses=no`（默认）不排 stop job。只要
// scope 的 cgroup 内还有进程，logind 就把会话留在 closing，session_may_gc()
// 因 scope 仍 active 恒返回 false，状态文件不可回收（logind-session.c
// session_stop_scope() / session_may_gc()）。
//
// am 把 AI 用户的 user@<uid>.service 覆盖为 ExecStart=/bin/false 并禁用
// linger： 这不会触发会话关闭（实测失败的用户服务与会话 active 并存
// 2h+），但取消了 AI 用户用 systemd --user / systemd-run --user
// 把长任务移出会话 cgroup 的唯一 手段；`setsid nohup` 只换 session id，cgroup
// 不变，因此它是泄漏的放大器。 重启 logind 只丢弃会话状态文件记录，不动 scope
// 与进程（实测 38 个 scope 的 会话记录已消失、进程仍活）。
//
// DESIGN RATIONALE
// 1. am 侧无法阻止每次交互 SSH 注册会话（ssh -tt 语义 + root.md 的 SSH-only
//    操作通道），但可以设置上界：达到硬上限一半即拒绝新建，先失败在 am 侧，
//    保留系统登录与运维余量（fail-closed，不静默降级）。
// 2. 计数以 `/run/systemd/sessions` 状态文件为权威（与 issue 复现口径一致），
//    不解析 loginctl 输出（D-Bus 在会话耗尽时同样不可用）。
// 3. 纯函数便于单测；目录可注入，测试不依赖本机 logind 状态。

#include "ai_mirror/core/logind_session.hpp"

#include <fstream>
#include <string>
#include <system_error>

namespace ai_mirror::core {
namespace fs = std::filesystem;

namespace {

/// 会话状态文件是否为 `STATE=closing`。
/// ALGORITHM: 逐行读取直至匹配 `STATE=` 前缀；文件在扫描与打开之间被
///           logind 回收时按非 closing 处理（下一轮重新计数）。
bool is_closing_session_file(const fs::path &path) {
  std::ifstream in(path);
  if (!in)
    return false;
  std::string line;
  // 终止：每次迭代消费一行，输入流有限；getline 在 EOF 返回 false。
  while (std::getline(in, line)) {
    if (line.rfind("STATE=", 0) == 0)
      return line == "STATE=closing";
  }
  return false;
}

} // namespace

SessionSnapshot snapshot_logind_sessions(const fs::path &dir,
                                         std::string *error) {
  SessionSnapshot snapshot;
  std::error_code ec;
  fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied,
                            ec);
  if (ec) {
    if (error != nullptr)
      *error = ec.message();
    return snapshot;
  }
  snapshot.readable = true;
  for (const auto &entry : it) {
    const std::string name = entry.path().filename().string();
    // `<id>.ref` 是 logind 的引用计数文件，不是会话本身。
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".ref") == 0)
      continue;
    std::error_code sec;
    if (!fs::is_regular_file(entry.path(), sec))
      continue;
    ++snapshot.total;
    if (is_closing_session_file(entry.path()))
      ++snapshot.closing;
  }
  return snapshot;
}

unsigned count_logind_sessions(const fs::path &dir, std::string *error) {
  return snapshot_logind_sessions(dir, error).total;
}

bool allow_new_interactive_session(unsigned session_count,
                                   unsigned soft_limit) {
  return session_count < soft_limit;
}

std::string session_limit_reason(unsigned session_count, unsigned soft_limit) {
  return "logind sessions " + std::to_string(session_count) + "/" +
         std::to_string(kLogindSessionHardLimit) + " reached am soft limit " +
         std::to_string(soft_limit) +
         "; refusing to create another `am cd` SSH session. Sessions stay in "
         "'closing' while their session-*.scope still has processes; "
         "restarting "
         "systemd-logind only drops session records, not the pinned scopes or "
         "processes (server-manager: "
         "scripts/restart-logind-clear-stale-sessions.sh).";
}

} // namespace ai_mirror::core

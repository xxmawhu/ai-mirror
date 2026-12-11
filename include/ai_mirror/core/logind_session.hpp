#pragma once

#include <filesystem>
#include <string>

namespace ai_mirror::core {

/// systemd v255 硬编码的全局会话上限（`logind-core.c` sessions_max）。
inline constexpr unsigned kLogindSessionHardLimit = 8192;

/// am 侧会话软上限：达到即拒绝新建交互 SSH 会话。
inline constexpr unsigned kLogindSessionSoftLimit = kLogindSessionHardLimit / 2;

/// 会话快照：巡检侧观测用，只读本地状态文件，不调用 D-Bus。
/// 会话耗尽时 login1 本身不可用，只有文件口径还能给出水位。
struct SessionSnapshot {
  unsigned total = 0;    ///< 会话状态文件数（跳过 `<id>.ref`）
  unsigned closing = 0;  ///< `STATE=closing` 的会话数（被 scope 钉住的候选）
  bool readable = false; ///< 目录是否成功打开
};

/// 读取会话快照。
/// @param dir 会话目录（生产 `/run/systemd/sessions`，测试可注入）
/// @param error 目录读取失败原因（成功时不清空）
/// @return 快照；目录打不开时 `readable=false`、计数为 0
SessionSnapshot snapshot_logind_sessions(const std::filesystem::path &dir,
                                         std::string *error = nullptr);

/// 统计 logind 会话状态文件数量（跳过 `<id>.ref`）。
/// @param dir 会话目录（生产 `/run/systemd/sessions`，测试可注入）
/// @param error 读取失败原因（失败返回 0；未出错时不清空）
/// @return 会话数
unsigned count_logind_sessions(const std::filesystem::path &dir,
                               std::string *error = nullptr);

/// 会话准入判定：会话数低于软上限才允许新建。
/// @param session_count 当前会话数
/// @param soft_limit 软上限
/// @return 允许新建返回 true
bool allow_new_interactive_session(unsigned session_count, unsigned soft_limit);

/// 拒绝原因文本（水位、软上限、处置建议）。
/// @param session_count 当前会话数
/// @param soft_limit 软上限
/// @return 面向用户的拒绝说明
std::string session_limit_reason(unsigned session_count, unsigned soft_limit);

} // namespace ai_mirror::core

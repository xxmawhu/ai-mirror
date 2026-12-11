#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace ai_mirror::core {

/// logind 记录用户 linger 状态的权威目录，每用户一个标记文件。
inline constexpr std::string_view kLingerStateDir = "/var/lib/systemd/linger";

/// linger 标记目录是否可用于逐用户判定。
/// @return 目录不存在（没有 linger 用户）或可遍历时为 true；
///         stat 失败、非目录、无法打开时为 false
bool linger_state_available();

/// 同上，但使用指定 linger 目录，供测试注入临时目录。
/// @param linger_dir linger 标记目录
/// @return 目录不存在或可遍历时为 true；否则 false
bool linger_state_available_in(const std::filesystem::path &linger_dir);

/// 判断用户当前是否处于 linger 状态。
/// @param username 用户名，含路径分隔符/控制字符或超长时按保守策略返回 true
/// @return 用户 linger 标记文件存在时为 true；无法判定（stat 出错）时返回 true
bool is_linger_enabled(const std::string &username);

/// 同上，但使用指定 linger 目录，供测试注入临时目录。
/// @param username 用户名
/// @param linger_dir linger 标记目录
/// @return 标记文件存在时为 true；无法判定时返回 true
bool is_linger_enabled_in(const std::string &username,
                          const std::filesystem::path &linger_dir);

} // namespace ai_mirror::core

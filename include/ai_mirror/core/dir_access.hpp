#pragma once

#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 按 POSIX 权限位判断主用户能否进入目录并在其中创建子项。
/// @param dir 目标目录（必须已存在）
/// @param main_user 主用户名
/// @param reason 不具备权限时写入原因（可为空）
/// @return true 具备遍历与创建权限
bool main_user_can_use_dir(const fs::path &dir, const std::string &main_user,
                           std::string *reason);

/// 判断主用户能否遍历到目录（每层目录都需要执行位 x），不要求写权限。
/// 用于 update：项目目录属主为 ai-user，主用户只需能进入即可。
/// @param dir 目标目录（必须已存在）
/// @param main_user 主用户名
/// @param reason 不具备权限时写入原因（可为空）
/// @return true 可遍历
bool main_user_can_traverse(const fs::path &dir, const std::string &main_user,
                            std::string *reason);

/// 找到 target 最近的已存在祖先，判断主用户能否在其中创建目录。
/// @param target 待创建目录路径
/// @param main_user 主用户名
/// @param reason 不具备权限时写入原因（可为空）
/// @return true 可以创建
bool main_user_can_create_under(const fs::path &target,
                                const std::string &main_user,
                                std::string *reason);

} // namespace ai_mirror::core

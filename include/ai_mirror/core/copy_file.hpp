#pragma once

#include <filesystem>
#include <string>
#include <sys/types.h>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 文件复制结果。
enum class CopyOutcome { unchanged, copied, failed };

/// 把主用户文件复制到 AI 用户路径：属主为主用户、权限无写位、内容与源一致。
/// 目标上的旧挂载先剥离，再以临时文件 + rename 原子替换。
/// @param source 主用户侧源文件（普通文件）
/// @param target AI 用户侧目标路径
/// @param owner_uid 目标文件属主 UID（主用户）
/// @param owner_gid 目标文件属组 GID（主用户）
/// @param error 失败原因（失败时写入）
/// @return unchanged 已正确；copied 已更新；failed 失败
CopyOutcome ensure_copy(const fs::path &source, const fs::path &target,
                        uid_t owner_uid, gid_t owner_gid, std::string *error);

/// 按主用户 home 展开 "~" 与 "~/..."。
/// @param raw 配置原始路径
/// @param home 主用户 home
/// @return 展开后的路径（非 ~ 开头按原样返回）
fs::path expand_against_home(const std::string &raw, const fs::path &home);

} // namespace ai_mirror::core

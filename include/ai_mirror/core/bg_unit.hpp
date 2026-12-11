#pragma once

#include <filesystem>
#include <string>
#include <sys/types.h>
#include <vector>

namespace ai_mirror::core {

/// `am bg` 的 transient unit 规格。
struct BgUnitSpec {
  std::string unit_name;         ///< systemd unit 名
  std::vector<std::string> argv; ///< 传给 systemd-run 的完整 argv
};

/// 构造在 ai-bg.slice 中运行 AI 用户命令的 systemd-run 参数。
/// @param ai_user 目标 AI 用户名（仅字母/数字/下划线）
/// @param uid 目标 UID
/// @param gid 目标 GID
/// @param home AI 用户 home（绝对路径，写入 HOME）
/// @param project 工作目录（绝对路径，不得为 `/`）
/// @param command shell 命令（非空，原样传给 bash -lc）
/// @param nonce unit 名唯一后缀（字母/数字/下划线/点/连字符）
/// @param spec 输出规格
/// @param error 失败原因（成功时不清空）
/// @return 成功返回 true
bool build_bg_unit_spec(const std::string &ai_user, uid_t uid, gid_t gid,
                        const std::filesystem::path &home,
                        const std::filesystem::path &project,
                        const std::string &command, const std::string &nonce,
                        BgUnitSpec *spec, std::string *error);

} // namespace ai_mirror::core

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ai_mirror::core {

/// 部署戳 / 构建戳的字段集合（`key=value`，一行一项）。
using StampFields = std::map<std::string, std::string>;

/// 解析 `key=value` 文本：忽略空行与 `#` 注释，无 `=` 的行跳过，
/// 同名键后者覆盖前者；值两侧空白会去掉，值内 `=` 保留。
StampFields parse_stamp(std::string_view text);

/// 序列化戳文件：键按字典序输出，每行 `key=value`，末尾带换行；
/// 含 `=`/换行/空键的字段被跳过（不产生歧义内容）。
std::string format_stamp(const StampFields &fields);

/// 本机部署戳路径：`<data_dir>/deployed.<hostname>`。
/// hostname 仅允许字母/数字/`.`/`-`/`_`，为空或含其他字符时返回 nullopt。
std::optional<std::filesystem::path>
deploy_stamp_path(const std::filesystem::path &data_dir,
                  std::string_view hostname);

/// 部署收敛判定：expected 与 installed 都非空且不相等才需要部署。
/// 任一侧缺失返回 false（fail-closed：不基于缺失数据触发部署）。
bool deploy_drift(std::string_view expected, std::string_view installed);

/// 构造 `install.sh --deploy-only` 的 systemd-run argv（transient unit，
/// 独立 cgroup，避免部署过程重启 am-mount-watch 时被自身 cgroup 杀死）。
/// 固定 unit 名使并发触发天然互斥；`--collect` 结束后自动回收。
/// @param release_dir 共享 release worktree（绝对路径，非 `/`）
/// @param unit_name transient unit 名（仅字母/数字/`.`/`-`/`_`）
/// @param log_path 追加日志（绝对路径）
/// @param error 失败原因（成功时清空）
/// @return 成功返回完整 argv；失败返回空 vector
std::vector<std::string> build_deploy_converge_argv(
    const std::filesystem::path &release_dir, const std::string &unit_name,
    const std::filesystem::path &log_path, std::string *error);

} // namespace ai_mirror::core

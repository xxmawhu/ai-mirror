#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace ai_mirror::core {

/// Drop-in 文件名（与 mount_watch / do_configure 写入侧一致）。
inline constexpr const char *kLockdownDropinFile = "00-ai-mirror-lockdown.conf";
/// 首行管理标记：只有首行命中才认定为本项目产物。
inline constexpr const char *kLockdownManagedMarker = "# Managed by ai-mirror";

/// 从 `user@<uid>.service.d` 目录名解析 UID。
/// @return 格式不符（缺前缀/后缀、非全数字、溢出）时返回 nullopt
std::optional<uid_t> parse_user_service_uid(std::string_view dir_name);

/// 首行是否为本项目的管理标记（只认首行，正文里出现不算）。
bool has_managed_marker(std::string_view content);

/// 悬空 drop-in 的判定结果（纯结构事实，无时间/数量阈值）。
enum class OrphanDropinDecision {
  remove,               ///< UID 已不存在且目录完全由本项目管理
  skip_root,            ///< UID 0（root）永不动
  skip_uid_alive,       ///< 账号仍存在（含主用户与现存 AI 用户）
  skip_symlink,         ///< 目录是符号链接（防写穿/误删）
  skip_foreign_entries, ///< 目录内有其他条目（他人手工 drop-in）
  skip_unmanaged,       ///< 文件首行没有本项目标记
};

/// 纯判定函数：所有输入均为已采集的结构事实。
OrphanDropinDecision decide_orphan_dropin(uid_t uid, bool uid_alive,
                                          bool dir_is_symlink,
                                          bool only_managed_file,
                                          bool managed_content);

struct OrphanDropinScan {
  std::vector<std::string> removed; ///< 已删除（dry-run 时=将删除）
  std::vector<std::string> skipped; ///< `<原因> <路径>`，原因见 decide 分支
  std::string error;                ///< 扫描根目录失败原因（成功时为空）
};

/// UID 存活判据回调（生产用 getpwuid，测试可注入）。
using UidAliveFn = std::function<bool(uid_t)>;

/// 扫描并回收 `systemd_dir` 下 `user@<uid>.service.d` 的悬空锁定 drop-in。
/// 删除前对 UID 做二次复核，避免「账号正在重建」的竞态。
/// @param dry_run true 时只报告将删除项，不触碰文件系统
OrphanDropinScan
prune_orphan_lockdown_dropins(const std::filesystem::path &systemd_dir,
                              const UidAliveFn &uid_alive, bool dry_run);

} // namespace ai_mirror::core

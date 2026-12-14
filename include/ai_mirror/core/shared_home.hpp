#pragma once

#include <filesystem>
#include <string>
#include <sys/types.h>
#include <vector>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 共享只读视图默认根目录（root:root 0755）。
///
/// 设计（issue 3c0ef406）：每个只读配置项只做 **1 条全局 ro bind**，
/// 各 AI 用户 home 内用符号链接指向该视图。每实体挂载数从 8 条降到 0 条，
/// 挂载总量 = 系统挂载 + 配置项数，不随实体数增长。
/// 只读性由 bind 的 `ro` 保证：写穿符号链接命中只读挂载返回 EROFS，
/// 与每实体 ro bind 的行为一致；源目录的 group 写权限不会暴露给 AI 用户。
inline constexpr const char *kDefaultShareRoot = "/var/lib/ai-mirror/share";

/// 一个共享项：主用户源、共享视图路径、AI 用户 home 内的链接路径。
struct SharedEntry {
  fs::path source;     ///< 主用户侧真实源（canonical）
  fs::path share_path; ///< 共享只读视图路径（share_root 之下）
  fs::path link_path;  ///< AI 用户 home 内的符号链接路径
  fs::path home;       ///< 该 AI 用户的 home（链接父目录边界）
};

/// 共享只读视图：`share_root` 下每条配置项一个 bind，AI 用户 home 内一个链接。
///
/// 术语：**共享视图** = share_root 之下的只读 bind 集合；
/// **链接** = AI 用户 home 内指向共享视图的符号链接。
class SharedHome {
public:
  /// @param share_root 共享视图根；空表示未启用（退回每实体 bind）
  /// @param main_home 主用户 home（源必须位于其下才能映射为共享视图）
  SharedHome(fs::path share_root, fs::path main_home);

  /// 配置是否启用共享视图。
  bool enabled() const;

  /// 把主用户 home 下的源映射为共享视图路径。
  /// @param source 主用户侧源（已 canonical）
  /// @return 共享视图路径；源不在主用户 home 下或映射越界返回空路径
  fs::path share_path_for(const fs::path &source) const;

  /// 判断源是否禁止共享视图、必须逐实体只读 bind。
  /// @param source 主用户侧源（已 canonical）
  /// @return true 表示 `.config` 及其任意子项，只能逐实体 bind
  bool direct_mount_only(const fs::path &source) const;

  /// 组装某一 AI 用户 home 的全部共享项。
  /// @param ai_home AI 用户 home
  /// @param sources 只读配置源列表
  /// @return 可映射项的共享项列表（不可映射的源被跳过，由调用方回退 bind）
  std::vector<SharedEntry> plan(const fs::path &ai_home,
                                const std::vector<fs::path> &sources) const;

  /// 确保共享视图挂载存在且为只读（幂等）。
  /// 已挂载且 ro 时直接返回；层数不为 1 时先剥离全部旧层再重建。
  /// @param error 失败原因（失败时写入）
  /// @return 成功返回 true
  bool ensure_mount(const SharedEntry &entry, std::string *error);

  /// 把链接路径迁移为指向共享视图的符号链接（幂等）。
  /// 步骤：剥离该路径上的 bind 层 → 处理既有实体文件/目录（空则删除，
  /// 非空则改名备份）→ 建立符号链接并 lchown 到 AI 用户。
  /// @param action 非空时写入动作：none / unmounted / replaced / linked
  /// @param error 失败原因（失败时写入）
  /// @return 成功返回 true
  bool ensure_link(const SharedEntry &entry, uid_t uid, gid_t gid,
                   std::string *action, std::string *error);

  /// 判断路径是否为指向共享视图的符号链接。
  static bool is_shared_link(const fs::path &link_path,
                             const fs::path &share_root);

  /// 删除指向共享视图的符号链接（回滚用）；其它形态不改动。
  static bool remove_shared_link(const fs::path &link_path,
                                 const fs::path &share_root);

  /// 目标路径上的 bind 层数（0 = 无挂载）。
  static int layer_count(const fs::path &target);

private:
  /// 源相对主用户 home 的路径；不可映射返回空串。
  std::string relative_of(const fs::path &source) const;

  fs::path share_root_;
  fs::path main_home_;
};

} // namespace ai_mirror::core

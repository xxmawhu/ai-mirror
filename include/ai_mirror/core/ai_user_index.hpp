#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 项目路径 → AI 用户名的本机索引根目录。
/// 索引只存在本机，不随项目路径派生：多台服务器上同一项目路径各自登记
/// 不同的 AI 用户。目录需对主用户可读（0755/0644），写入由 root 身份的
/// am create/update/rm 完成。
inline constexpr std::string_view kAiUserIndexRoot =
    "/var/lib/ai-mirror/projects";

/// 索引条目：注册时记录的项目路径与对应的 AI 用户名。
struct AiUserIndexEntry {
  std::string project_path; ///< 注册时的规范绝对项目路径
  std::string username;     ///< AI 用户名（ai_<12 位 base36 随机哈希>）
};

/// 默认索引根目录（/var/lib/ai-mirror/projects）。
fs::path ai_user_index_root();

/// 按项目路径查询索引。
/// 纯本机索引读取：只访问索引文件，不 stat 目标项目路径（stale BeeGFS
/// bind mount 上 stat 会进入不可中断 D 状态）。索引键为路径词法规范化后的
/// SHA-256，未登记返回 nullopt。
/// @param project_path 项目路径（绝对/相对均可，内部词法规范化）
/// @param index_root 索引根目录，测试可注入
std::optional<AiUserIndexEntry>
ai_user_index_lookup(std::string_view project_path,
                     const fs::path &index_root = ai_user_index_root());

/// 登记（或更新）项目路径 → AI 用户名。
/// 原子写：临时文件 + rename；非 root 写入失败返回 false（调用方继续工作）。
/// @param project_path 项目路径；与规范路径不同时调用方应分别登记别名
/// @param username AI 用户名
/// @param index_root 索引根目录，测试可注入
bool ai_user_index_register(std::string_view project_path,
                            std::string_view username,
                            const fs::path &index_root = ai_user_index_root());

/// 删除所有指向该 AI 用户的索引条目（用户销毁时调用）。
/// @param username AI 用户名
/// @param index_root 索引根目录，测试可注入
bool ai_user_index_unregister_user(
    std::string_view username,
    const fs::path &index_root = ai_user_index_root());

/// 扫描 home 根目录下 ai_<hash> 的 .am_status，按 project_path 反查用户。
/// 仅用于索引缺失时的兜底（升级前用户 / 索引被清理），只读 home 根目录，
/// 不触碰项目路径本身。
/// @param project_path 项目路径
/// @param home_root AI 用户 home 根目录（默认 /home）
std::optional<AiUserIndexEntry>
ai_user_index_scan(std::string_view project_path,
                   const fs::path &home_root = "/home");

/// 路径词法规范化（供索引键与比对使用，不做任何 stat）。
/// 去掉重复/尾部斜杠与 "."、".."，根目录保留 "/"。
std::string ai_user_index_normalize_path(std::string_view path);

} // namespace ai_mirror::core

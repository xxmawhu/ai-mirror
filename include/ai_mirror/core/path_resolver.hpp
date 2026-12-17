#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace fs = std::filesystem;

namespace ai_mirror::core {

/// 平台工作区别名：用户日常输入的路径形态，指向真实工作区目录。
/// 只允许这一处定义；查找侧用 resolve_alias_prefix 解析后再比较。
inline constexpr const char *kWorkspaceAlias = "/ai";

class PathResolver {
public:
  static std::optional<fs::path> resolve(const fs::path &p);

  /// 纯词法解析：~ 展开 + 绝对化 + lexically_normal，不做任何 stat。
  /// `am cd` 快速路径专用（stat 目标 stale bind mount 会挂死）。
  /// @param p 用户输入路径
  /// @param main_user 主用户（用于 ~ 展开，空则用当前有效用户）
  /// @return 规范化绝对路径；输入为空或无法绝对化时返回空路径
  static fs::path resolve_lexical(const fs::path &p,
                                  const std::string &main_user = {});

  /// 把平台别名前缀替换为软链接真实目标，只 readlink 别名本身。
  /// @param p 已规范化的绝对路径
  /// @param alias 平台别名绝对路径（如 /ai）
  /// @return 命中别名前缀时返回真实路径，否则原样返回
  static fs::path resolve_alias_prefix(const fs::path &p,
                                       const fs::path &alias);
  /// @return 映射到 AI home 的路径；无法映射（不在 AI home/main_home 下或
  ///         解析失败）时返回空路径，调用方必须 fail-closed 跳过挂载
  static fs::path to_ai_user_path(const fs::path &main_path,
                                  const std::string &ai_user,
                                  const std::string &main_user,
                                  const fs::path &ai_user_home = {});

  /// 映射挂载来源到 AI home，真实路径映射失败时回退到配置声明路径。
  /// @param resolved 来源的真实路径（软链已解析）
  /// @param declared 配置中声明的路径（~ 已展开）
  /// @param ai_user AI 用户登录名
  /// @param main_user 主用户登录名
  /// @param ai_user_home AI 用户 home 目录
  /// @return 映射到 AI home 的路径；均无法映射时返回空路径
  static fs::path to_ai_user_path_with_declared(
      const fs::path &resolved, const fs::path &declared,
      const std::string &ai_user, const std::string &main_user,
      const fs::path &ai_user_home = {});

  /// 计算 AI 用户访问目标路径时的实际可见路径。
  /// @param target 主用户视角的目标绝对路径
  /// @param project_path 项目根路径，空表示未知
  /// @param home_dir AI 用户 home 目录
  /// @param ai_user AI 用户登录名
  /// @param main_user 主用户登录名
  /// @return 当前布局且目标在项目内返回原路径，否则返回 home 镜像路径
  static fs::path ai_user_access_path(const fs::path &target,
                                      const fs::path &project_path,
                                      const fs::path &home_dir,
                                      const std::string &ai_user,
                                      const std::string &main_user);
  static std::string detect_owner_user(const fs::path &p);
  static std::string detect_ai_user_from_path(const fs::path &p,
                                              const std::string &main_user,
                                              const std::string &prefix);
  static std::optional<fs::path> find_project_root(const fs::path &p);
};

} // namespace ai_mirror::core

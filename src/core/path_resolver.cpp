#include "ai_mirror/core/path_resolver.hpp"
#include "ai_mirror/core/ai_user_hash.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/utils/shell.hpp"
#include <algorithm>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ai_mirror::core {

std::optional<fs::path> PathResolver::resolve(const fs::path &p) {
  if (p.empty())
    return std::nullopt;

  fs::path expanded = p;

  if (p.string().substr(0, 2) == "~/") {
    expanded = fs::path(utils::get_home_dir(utils::get_effective_username())) /
               p.string().substr(2);
  } else if (p.string() == "~") {
    expanded = utils::get_home_dir(utils::get_effective_username());
  }

  if (expanded.empty())
    return std::nullopt;

  std::error_code ec;
  auto canonical = fs::canonical(expanded, ec);
  if (!ec)
    return canonical;

  auto weak = fs::weakly_canonical(expanded, ec);
  if (ec)
    return std::nullopt;

  for (const auto &part : weak) {
    if (part == "..")
      return std::nullopt;
  }

  return weak;
}

fs::path PathResolver::resolve_lexical(const fs::path &p,
                                       const std::string &main_user) {
  if (p.empty()) {
    return {};
  }

  const std::string raw = p.string();
  fs::path expanded = p;
  if (raw == "~" || raw.rfind("~/", 0) == 0) {
    std::string home = utils::get_effective_home();
    if (home.empty() && !main_user.empty()) {
      home = utils::get_home_dir(main_user);
    }
    if (home.empty()) {
      return {};
    }
    expanded = raw == "~" ? fs::path(home) : fs::path(home) / raw.substr(2);
  }

  if (expanded.is_relative()) {
    std::error_code ec;
    expanded = fs::absolute(expanded, ec);
    if (ec) {
      return {};
    }
  }

  std::string normalized = expanded.lexically_normal().string();
  while (normalized.size() > 1 && normalized.back() == '/') {
    normalized.pop_back();
  }
  return fs::path(normalized);
}

fs::path PathResolver::resolve_alias_prefix(const fs::path &p,
                                            const fs::path &alias) {
  // 平台工作区别名（/ai → /home/ai-workspace）是用户日常输入的路径形态，
  // 而索引与状态文件按创建时的真实路径登记。只 readlink 别名本身（根目录
  // 本地路径，无 stale mount 风险），不对目标做任何 stat。
  const std::string path_str = p.lexically_normal().string();
  const std::string alias_str = alias.lexically_normal().string();
  if (alias_str.empty() || alias_str == "/") {
    return p;
  }
  const bool under_alias =
      path_str == alias_str ||
      (path_str.size() > alias_str.size() &&
       path_str.compare(0, alias_str.size(), alias_str) == 0 &&
       path_str[alias_str.size()] == '/');
  if (!under_alias) {
    return p;
  }

  std::error_code ec;
  const fs::path link = fs::read_symlink(alias, ec);
  if (ec || link.empty()) {
    return p;
  }
  const fs::path resolved =
      link.is_absolute() ? link : alias.parent_path() / link;
  if (path_str == alias_str) {
    return resolved.lexically_normal();
  }
  return (resolved / path_str.substr(alias_str.size() + 1)).lexically_normal();
}

fs::path PathResolver::to_ai_user_path(const fs::path &main_path,
                                       const std::string &ai_user,
                                       const std::string &main_user,
                                       const fs::path &ai_user_home) {
  std::string main_home = utils::get_effective_home();
  if (main_home.empty()) {
    main_home = utils::get_home_dir(main_user);
  }
  std::string ai_home = ai_user_home.empty() ? utils::get_home_dir(ai_user)
                                             : ai_user_home.string();

  auto main_str = main_path.string();

  // CRITICAL FIX: If the path is already under ai_user's home directory,
  // return it as-is. The ai-user's home is the project root (from .am_status),
  // and paths under it are directly accessible without transformation.
  // This prevents double-prefixing when ai_home is under main_home.
  // Example: main_home=/home/user, ai_home=/home/user/project,
  //          main_path=/home/user/project/subdir
  //          → return /home/user/project/subdir (not
  //          /home/user/project/project/subdir)
  if (!ai_home.empty() && main_str.length() >= ai_home.length() &&
      main_str.substr(0, ai_home.length()) == ai_home) {
    // Verify it's a proper prefix (not just string match)
    if (main_str.length() == ai_home.length() ||
        main_str[ai_home.length()] == '/') {
      return main_path;
    }
  }

  // Otherwise, compute relative path from main_home and append to ai_home
  if (!main_home.empty() && main_str.length() >= main_home.length() &&
      main_str.substr(0, main_home.length()) == main_home) {
    std::string relative = main_str.substr(main_home.length());
    if (!relative.empty() && relative[0] == '/') {
      relative = relative.substr(1);
    }
    return fs::path(ai_home) / relative;
  }

  return main_path;
}

fs::path PathResolver::ai_user_access_path(const fs::path &target,
                                           const fs::path &project_path,
                                           const fs::path &home_dir,
                                           const std::string &ai_user,
                                           const std::string &main_user) {
  // Pure lexical comparison: never stat the target.  stat() on a stale BeeGFS
  // bind mount target can block in uninterruptible sleep (D state).
  if (!project_path.empty()) {
    const fs::path project = project_path.lexically_normal();
    const fs::path normalized = target.lexically_normal();
    const std::string project_str = project.string();
    const std::string target_str = normalized.string();
    const bool under_project =
        target_str == project_str ||
        (target_str.size() > project_str.size() &&
         target_str.compare(0, project_str.size(), project_str) == 0 &&
         target_str[project_str.size()] == '/');
    // Current layout keeps the project at its original path and only mirrors
    // config files into the home; legacy layout (home == project) has no
    // directly accessible project tree, so it keeps the mirrored path.
    if (under_project && home_dir.lexically_normal() != project) {
      return normalized;
    }
  }
  return to_ai_user_path(target, ai_user, main_user, home_dir);
}

std::string PathResolver::detect_owner_user(const fs::path &p) {
  struct stat st = {};
  if (stat(p.c_str(), &st) != 0) {
    return "";
  }

  auto *pw = getpwuid(st.st_uid);
  return pw ? pw->pw_name : "";
}

std::string PathResolver::detect_ai_user_from_path(const fs::path &p,
                                                   const std::string &main_user,
                                                   const std::string &prefix) {
  if (main_user.empty() && prefix.empty())
    return "";

  std::string expected_prefix = prefix + main_user + "_";
  std::error_code ec;

  // Check if a username matches AI user format and exists in system (via
  // getpwnam) This works for any home directory location (including BeeGFS,
  // NFS, etc.)
  auto check_component = [&](const fs::path &component) -> std::string {
    std::string name = component.string();

    bool legacy = name.length() > expected_prefix.length() &&
                  name.substr(0, expected_prefix.length()) == expected_prefix;
    bool current = is_ai_user_home(fs::path(kAiUserHomeRoot) / name);
    if (!legacy && !current)
      return "";
    if (!utils::validate_username(name))
      return "";
    // Check user exists via passwd lookup (not hardcoded /home/ path)
    struct passwd *pw = getpwnam(name.c_str());
    if (pw != nullptr) {
      return name;
    }
    return "";
  };

  fs::path resolved = fs::canonical(p, ec);
  if (ec) {
    resolved = fs::weakly_canonical(p, ec);
    if (ec)
      return "";
  }
  std::string resolved_str = resolved.string();

  for (auto it = resolved.begin(); it != resolved.end(); ++it) {
    std::string result = check_component(*it);
    if (!result.empty())
      return result;
  }

  fs::path parent = resolved;
  while (!parent.empty() && parent != "/") {
    auto component = parent.filename();
    std::string result = check_component(component);
    if (!result.empty())
      return result;
    parent = parent.parent_path();
  }

  if (!resolved_str.empty()) {
    for (size_t i = 1; i < resolved_str.size(); ++i) {
      if (resolved_str[i] == '/') {
        std::string segment = resolved_str.substr(0, i);
        fs::path seg_path(segment);
        std::string seg_name = seg_path.filename().string();
        std::string result = check_component(seg_name);
        if (!result.empty())
          return result;
      }
    }
  }

  return "";
}

std::optional<fs::path> PathResolver::find_project_root(const fs::path &p) {
  auto resolved = resolve(p);
  if (!resolved)
    return std::nullopt;

  fs::path current = *resolved;
  while (!current.empty() && current != "/") {
    if (fs::exists(current / ".git") ||
        fs::exists(current / ".ai-mirror.toml")) {
      return current;
    }
    current = current.parent_path();
  }

  return std::nullopt;
}

bool PathResolver::is_under_project(const fs::path &path,
                                    const fs::path &project_root) {
  auto resolved_path_opt = resolve(path);
  auto resolved_root_opt = resolve(project_root);
  if (!resolved_path_opt || !resolved_root_opt)
    return false;

  auto path_str = resolved_path_opt->string();
  auto root_str = resolved_root_opt->string();

  if (path_str.length() < root_str.length())
    return false;
  return path_str.substr(0, root_str.length()) == root_str;
}

} // namespace ai_mirror::core

#include "ai_mirror/core/path_resolver.hpp"
#include "ai_mirror/core/ai_user_hash.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/path_key.hpp"
#include "ai_mirror/utils/shell.hpp"
#include <algorithm>
#include <cstdlib>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

  return fs::path(path_key(expanded));
}

fs::path PathResolver::resolve_alias_prefix(const fs::path &p,
                                            const fs::path &alias) {
  // 平台工作区别名 /ai 是用户日常输入的路径形态，而索引与状态文件按创建时
  // 的真实路径登记。只 readlink 别名本身（根目录本地路径，无 stale mount
  // 风险），不对目标做任何 stat。
  const std::string path_str = path_key(p);
  const std::string alias_str = path_key(alias);
  if (alias_str.empty() || alias_str == "/" || !path_is_under(p, alias)) {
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
    return fs::path(path_key(resolved));
  }
  return fs::path(path_key(resolved / path_str.substr(alias_str.size() + 1)));
}

fs::path PathResolver::to_ai_user_path(const fs::path &main_path,
                                       const std::string &ai_user,
                                       const std::string &main_user,
                                       const fs::path &ai_user_home) {
  if (main_path.empty()) {
    return {};
  }
  // 主用户 home 可能以软链形式存在（如 /home/maxx ->
  // /mnt/beegfs_data/usr/maxx），而配置里的路径由 PathResolver::resolve()
  // 解析成真实路径。两者做纯词法比较会失配，导致 ~/.config 等项被
  // "cannot map source ... into AI home" 跳过（2026-12-17
  // cumpute-server-98-6 实测）。这里收集所有候选 home 形态（passwd、
  // 有效 home、$HOME 及其 canonical 形式），取最长匹配；只做路径归一，
  // 不修改任何文件。
  std::vector<std::string> home_candidates;
  auto add_home_candidate = [&home_candidates](const std::string &raw) {
    if (raw.empty()) {
      return;
    }
    if (std::find(home_candidates.begin(), home_candidates.end(), raw) ==
        home_candidates.end()) {
      home_candidates.push_back(raw);
    }
    std::error_code home_ec;
    const fs::path canonical_home = fs::canonical(raw, home_ec);
    if (!home_ec && !canonical_home.empty()) {
      const std::string canonical_str = canonical_home.string();
      if (std::find(home_candidates.begin(), home_candidates.end(),
                    canonical_str) == home_candidates.end()) {
        home_candidates.push_back(canonical_str);
      }
    }
  };
  add_home_candidate(utils::get_effective_home());
  add_home_candidate(utils::get_home_dir(main_user));
  if (const char *env_home = std::getenv("HOME"); env_home != nullptr) {
    add_home_candidate(env_home);
  }

  std::string ai_home = ai_user_home.empty() ? utils::get_home_dir(ai_user)
                                             : ai_user_home.string();
  if (ai_home.empty()) {
    return {};
  }
  {
    std::error_code ai_ec;
    const fs::path canonical_ai_home = fs::canonical(ai_home, ai_ec);
    if (!ai_ec && !canonical_ai_home.empty()) {
      ai_home = canonical_ai_home.string();
    }
  }

  const std::string main_str = path_key(main_path);

  // CRITICAL FIX: If the path is already under ai_user's home directory,
  // return it as-is. The ai-user's home is the project root (from .am_status),
  // and paths under it are directly accessible without transformation.
  // This prevents double-prefixing when ai_home is under main_home.
  // Example: main_home=/home/user, ai_home=/home/user/project,
  //          main_path=/home/user/project/subdir
  //          → return /home/user/project/subdir (not
  //          /home/user/project/project/subdir)
  if (!ai_home.empty() && path_is_under(main_path, ai_home)) {
    return main_path;
  }

  // Otherwise, compute relative path from the longest matching home candidate
  // and append it to ai_home.
  std::string best_home;
  for (const auto &candidate : home_candidates) {
    if (!path_is_under(main_path, candidate)) {
      continue;
    }
    if (best_home.empty() ||
        path_key(candidate).size() > path_key(best_home).size()) {
      best_home = candidate;
    }
  }
  if (!best_home.empty()) {
    std::string relative = main_str.substr(path_key(best_home).size());
    if (!relative.empty() && relative.front() == '/') {
      relative.erase(0, 1);
    }
    return fs::path(ai_home) / relative;
  }

  // Fail-closed: 路径既不在 AI home 也不在 main_home 下时拒绝映射。
  // 2026-12-16 事故：回退返回 main_path 使 mount target == source，后续
  // execute_mount 对 target/source 及父链执行 chown，误改主用户 home 属主。
  return {};
}

fs::path PathResolver::to_ai_user_path_with_declared(
    const fs::path &resolved, const fs::path &declared,
    const std::string &ai_user, const std::string &main_user,
    const fs::path &ai_user_home) {
  // 主用户 home 的子目录可能是软链（如 /home/maxx/.config ->
  // /mnt/beegfs_data/usr/maxx/.config）。挂载来源经 resolve() 解析后落在
  // home 之外，无法直接映射；此时用配置中声明的路径（仍在 home 下）
  // 推导 AI home 内的落点，覆盖 "cannot map source ... skipping"
  // （2026-12-17 cumpute-server-98-6 实测）。
  fs::path target = to_ai_user_path(resolved, ai_user, main_user, ai_user_home);
  if (!target.empty()) {
    return target;
  }
  if (declared.empty() || path_key(declared) == path_key(resolved)) {
    return {};
  }
  return to_ai_user_path(declared, ai_user, main_user, ai_user_home);
}

fs::path PathResolver::ai_user_access_path(const fs::path &target,
                                           const fs::path &project_path,
                                           const fs::path &home_dir,
                                           const std::string &ai_user,
                                           const std::string &main_user) {
  // Pure lexical comparison: never stat the target.  stat() on a stale BeeGFS
  // bind mount target can block in uninterruptible sleep (D state).
  if (!project_path.empty()) {
    // Current layout keeps the project at its original path and only mirrors
    // config files into the home; legacy layout (home == project) has no
    // directly accessible project tree, so it keeps the mirrored path.
    if (path_is_under(target, project_path) &&
        path_key(home_dir) != path_key(project_path)) {
      return fs::path(path_key(target));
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

} // namespace ai_mirror::core

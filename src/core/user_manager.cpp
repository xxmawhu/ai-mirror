#include "ai_mirror/core/user_manager.hpp"
#include "ai_mirror/core/mountinfo.hpp"
#include "ai_mirror/core/ai_user_hash.hpp"
#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/ai_user_index.hpp"
#include "ai_mirror/core/chown_guard.hpp"
#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/vfs_util.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include "ai_mirror/utils/unique_fd.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <grp.h>
#include <nlohmann/json.hpp>
#include <pwd.h>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace ai_mirror::core {

// 6 位路径哈希（legacy 命名与状态校验用）唯一实现：sha256_hex 取前 6 位。
// 曾有三处自行 .substr(0, 6)，成员 compute_path_hash() 亦委托此处。
static std::string short_path_hash(const fs::path &path) {
  return sha256_hex(path.string()).substr(0, 6);
}

// 随机用户名：不依赖项目路径，保证多台服务器上同一项目得到不同账号。
// 随机源失败或连续碰撞（122 位空间内几乎不可能）时返回空串，由调用方拒绝
// 创建，绝不复用已存在的账号。
static std::string new_random_ai_username() {
  for (int attempt = 0; attempt < 32; ++attempt) {
    const std::string hash = make_random_ai_user_hash();
    if (hash.empty()) {
      return {};
    }
    const std::string name = std::string(kAiUserHomePrefix) + hash;
    if (getpwnam(name.c_str()) != nullptr) {
      continue;
    }
    std::error_code ec;
    if (fs::exists(fs::path(kAiUserHomeRoot) / name, ec) && !ec) {
      continue;
    }
    return name;
  }
  return {};
}

// 登记 项目路径 → AI 用户名；用户输入路径与规范路径不一致时同时登记别名，
// 使 am cd 可以用相对路径/尾斜杠形式命中（查找侧同样做词法规范化）。
static void register_project_index(const fs::path &canonical_project,
                                   const fs::path &input_project,
                                   const std::string &username) {
  ai_user_index_register(canonical_project.string(), username);
  const std::string alias =
      ai_user_index_normalize_path(input_project.string());
  if (!alias.empty() &&
      alias != ai_user_index_normalize_path(canonical_project.string())) {
    ai_user_index_register(alias, username);
  }
}

static nlohmann::ordered_json build_source_stat_json(const MountStatInfo &st) {
  return {{"ino", st.ino},    {"dev", st.dev}, {"mode", st.mode},
          {"uid", st.uid},    {"gid", st.gid}, {"size", st.size},
          {"mtime", st.mtime}};
}

static nlohmann::ordered_json
make_mounts_json(const std::vector<MountInfo> &mounts) {
  auto arr = nlohmann::ordered_json::array();
  for (const auto &m : mounts) {
    nlohmann::ordered_json mj;
    mj["source"] = m.source;
    mj["target"] = m.target;
    mj["fstype"] = m.fstype;
    mj["read_only"] = m.read_only;
    // source_stat: include when either:
    // 1. Not a virtual filesystem (fstype+source combo is real), OR
    // 2. source is a real path (starts with '/') and stat data is
    //    populated (non-zero ino) — handles virtual filesystems
    //    (BeeGFS) whose source has been resolved to a real path by
    //    update_state_mounts.
    bool skip_stat = is_virtual_source(m.source, m.fstype);
    if (skip_stat && !m.source.empty() && m.source[0] == '/') {
      // Virtual fstype with a real path source — stat was done by
      // update_state_mounts after mountinfo resolution. Include
      // source_stat only if it has actual data.
      skip_stat = (m.source_stat.ino == 0);
    }
    if (!skip_stat) {
      mj["source_stat"] = build_source_stat_json(m.source_stat);
    }
    arr.push_back(std::move(mj));
  }
  return arr;
}

static std::string make_state_content(const UserInfo &info,
                                      const std::string &main_user) {
  // Build JSON fresh without timestamp — PoW (md5 nonce) was removed because
  // it had no security value and caused am update to reject valid files when
  // the md5 prefix didn't match (e.g., after a concurrent rewrite).
  nlohmann::ordered_json j;
  j["username"] = info.username;
  j["uid"] = info.uid;
  j["gid"] = info.gid;
  j["home_dir"] = info.home_dir;
  j["main_user"] = main_user;
  j["project_path"] = info.project_path;
  j["path_hash"] = info.path_hash;
  j["mounts"] = make_mounts_json(info.mounts);
  return j.dump(2) + "\n";
}

void UserManager::fix_home_dir_permissions(const fs::path &home_dir,
                                           const std::string &main_user) {
  // Home directory mode is left at the system default (useradd's value);
  // am does not chmod it.  Only the group owner is normalised below.
  // g+w is stripped later for sshd StrictModes compatibility when needed.

  // chgrp to main user's primary group (for read access via group
  // membership). Fail-closed: never fall back to a raw numeric gid and never
  // touch the main user's home root or its ancestors.
  if (is_protected_home_root_or_ancestor(home_dir,
                                         protected_main_home_roots(""))) {
    utils::get_logger()->error(
        "fix_home_dir_permissions: refusing protected path {}",
        home_dir.string());
    return;
  }
  struct passwd *main_pw = getpwnam(main_user.c_str());
  if (!main_pw) {
    utils::get_logger()->error(
        "fix_home_dir_permissions: main user '{}' not resolvable; skipping",
        main_user);
    return;
  }
  struct group *main_grp = getgrgid(main_pw->pw_gid);
  if (!main_grp || !main_grp->gr_name || main_grp->gr_name[0] == '\0' ||
      !runtime_uid_gid_resolvable(main_pw->pw_uid, main_pw->pw_gid)) {
    utils::get_logger()->error(
        "fix_home_dir_permissions: refusing unresolvable uid:gid {}:{} for "
        "'{}'; skipping",
        main_pw->pw_uid, main_pw->pw_gid, main_user);
    return;
  }
  std::string main_group_name = main_grp->gr_name;
  auto chgrp_result =
      utils::exec_safe({"chgrp", main_group_name, home_dir.string()});
  if (chgrp_result.exit_code != 0) {
    // [log-review] 降级为 warning: chgrp 失败不影响 ai-user 正常使用
    utils::get_logger()->warn("Failed to chgrp '{}' to '{}': {}",
                              home_dir.string(), main_group_name,
                              chgrp_result.stderr_output);
  } else {
    utils::get_logger()->info(
        "Changed group of '{}' to '{}' (main user can read via group)",
        home_dir.string(), main_group_name);
  }
}

// Validate that .am_status fields are safe for root-level operations.
// This runs BEFORE any chown/chgrp/mount operations that use these values.
// An attacker who gains write access to .am_status could set home_dir="/"
// and trigger a root chgrp/chmod on system directories.
static bool verify_state_safe(const nlohmann::json &j,
                              const fs::path &state_dir) {
  // 1. username must be non-empty
  auto username = j.value("username", "");
  if (username.empty()) {
    utils::get_logger()->error("verify: .am_status has empty 'username'");
    return false;
  }

  // 2. home_dir must match the directory containing .am_status
  //    Prevents home_dir="/" or home_dir="/etc" attacks
  auto home_dir = j.value("home_dir", "");
  if (home_dir.empty()) {
    utils::get_logger()->error("verify: .am_status has empty 'home_dir'");
    return false;
  }
  if (fs::weakly_canonical(home_dir) != fs::weakly_canonical(state_dir)) {
    utils::get_logger()->error(
        "verify: .am_status 'home_dir' mismatch: file says '{}', actual '{}'",
        home_dir, state_dir.string());
    return false;
  }

  // 3. username must exist in /etc/passwd
  struct passwd *pw = getpwnam(username.c_str());
  if (!pw) {
    utils::get_logger()->error("verify: AI user '{}' not found in /etc/passwd",
                               username);
    return false;
  }

  // 4. uid/gid in file must match passwd
  uid_t file_uid = j.value("uid", uid_t(0));
  gid_t file_gid = j.value("gid", gid_t(0));
  if (file_uid != pw->pw_uid || file_gid != pw->pw_gid) {
    utils::get_logger()->error(
        "verify: uid/gid mismatch for '{}': file={}/{} passwd={}/{}", username,
        file_uid, file_gid, pw->pw_uid, pw->pw_gid);
    return false;
  }

  // 5. main_user must exist in /etc/passwd
  auto main_user = j.value("main_user", "");
  if (!main_user.empty()) {
    struct passwd *main_pw = getpwnam(main_user.c_str());
    if (!main_pw) {
      utils::get_logger()->error(
          "verify: main_user '{}' not found in /etc/passwd", main_user);
      return false;
    }
  }

  return true;
}

static bool write_state_file(const fs::path &home_dir, const UserInfo &info,
                             const std::string &main_user) {
  fs::path state_path = ai_user_status_file(home_dir);

  // Use atomic write: write to temp file, then rename.
  // Crash during write leaves the original file intact instead of truncating
  // it to empty (risk of O_TRUNC + crash).
  fs::path tmp_path = state_path;
  tmp_path += ".tmp";

  std::string content = make_state_content(info, main_user);

  utils::unique_fd ufd(
      ::open(tmp_path.c_str(),
             O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644));
  if (!ufd) {
    utils::get_logger()->error("Failed to write state file (tmp): {}",
                               tmp_path.string());
    return false;
  }
  if (::write(ufd.get(), content.c_str(), content.size()) !=
      static_cast<ssize_t>(content.size())) {
    utils::get_logger()->error("Failed to write state file (tmp): {}",
                               tmp_path.string());
    ::unlink(tmp_path.c_str());
    return false;
  }

  // State file stays root:root (0644, world-readable).
  // All writers (am via sudo) run as root.
  // AI user never needs to write .am_status directly — all access is through
  // `am` CLI which elevates via sudo.  Keeping ownership root prevents
  // tampering by AI user.
  // fd closed by unique_fd destructor

  // Atomic rename: replace target atomically on the same filesystem.
  // Other readers see either the old file or the new file, never a
  // truncated/empty file.
  if (::rename(tmp_path.c_str(), state_path.c_str()) != 0) {
    utils::get_logger()->error("Failed to rename state file: {} -> {}: {}",
                               tmp_path.string(), state_path.string(),
                               strerror(errno));
    ::unlink(tmp_path.c_str());
    return false;
  }

  return true;
}

static std::optional<UserInfo> read_state_file(const fs::path &home_dir) {
  fs::path state_path = ai_user_status_file(home_dir);

  // Open with O_NOFOLLOW to prevent symlink attacks: if .am_status has been
  // replaced with a symlink to an arbitrary file (e.g. /etc/shadow), open
  // fails (ELOOP) instead of following and reading attacker-controlled data.
  // Also limit to a reasonable max size (32MB) to prevent OOM on maliciously
  // inflated files.
  static constexpr size_t MAX_STATE_SIZE = 32 * 1024 * 1024; // 32 MiB
  utils::unique_fd ufd(
      ::open(state_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!ufd)
    return std::nullopt;

  // Read file content with size limit
  std::string content;
  content.resize(4096);
  ssize_t n;
  size_t total = 0;
  while ((n = ::read(ufd.get(), content.data() + total,
                     content.size() - total - 1)) > 0) {
    total += static_cast<size_t>(n);
    if (total >= MAX_STATE_SIZE) {
      utils::get_logger()->error("State file too large (>32 MiB): {}",
                                 state_path.string());
      return std::nullopt;
    }
    content.resize(content.size() * 2);
  }
  content.resize(total);

  if (content.empty()) {
    return std::nullopt;
  }

  // Parse JSON with exception to get detailed error info
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(content);
  } catch (const nlohmann::json::parse_error &e) {
    // Show exact byte position and brief message
    auto err_msg =
        fmt::format("JSON parse error at byte {}: {}", e.byte, e.what());
    utils::get_logger()->error("State file is corrupted: {} — {}",
                               state_path.string(), err_msg);
    return std::nullopt;
  }

  // Validate critical fields before using them in root-level operations
  if (!verify_state_safe(j, home_dir)) {
    utils::get_logger()->error("State file rejected (unsafe fields): {}",
                               state_path.string());
    return std::nullopt;
  }

  UserInfo info;
  info.username = j.value("username", "");
  info.uid = j.value("uid", 0);
  info.gid = j.value("gid", 0);
  info.home_dir = j.value("home_dir", "");
  info.main_user = j.value("main_user", "");
  info.project_path = j.value("project_path", "");
  info.path_hash = j.value("path_hash", "");
  info.exists = true;
  info.error = "";

  // Parse mounts array (backward compatible: missing mounts field → empty)
  if (j.contains("mounts") && j["mounts"].is_array()) {
    for (const auto &mj : j["mounts"]) {
      MountInfo mi;
      mi.source = mj.value("source", "");
      mi.target = mj.value("target", "");
      mi.fstype = mj.value("fstype", "");
      mi.read_only = mj.value("read_only", true);
      if (mj.contains("source_stat")) {
        const auto &sj = mj["source_stat"];
        mi.source_stat.ino = sj.value("ino", ino_t(0));
        mi.source_stat.dev = sj.value("dev", dev_t(0));
        mi.source_stat.mode = sj.value("mode", mode_t(0));
        mi.source_stat.uid = sj.value("uid", uid_t(0));
        mi.source_stat.gid = sj.value("gid", gid_t(0));
        mi.source_stat.size = sj.value("size", off_t(0));
        mi.source_stat.mtime = sj.value("mtime", time_t(0));
      }
      info.mounts.push_back(std::move(mi));
    }
  }

  // Backward compatibility: if project_path/path_hash missing, derive from
  // username Username format: {prefix}{user}_{hash6} → extract hash6 as
  // path_hash
  if (info.path_hash.empty() && !info.username.empty()) {
    // Find last underscore and extract 6-char hash suffix
    auto last_underscore = info.username.rfind('_');
    if (last_underscore != std::string::npos &&
        info.username.length() - last_underscore - 1 == 6) {
      info.path_hash = info.username.substr(last_underscore + 1);
      utils::get_logger()->debug(
          "Derived path_hash '{}' from username '{}' (legacy format)",
          info.path_hash, info.username);
    }
  }
  // [P0-path-hash] Fallback: compute path_hash from project_path if still
  // empty. This handles cases where username suffix is not exactly 6 chars
  // (e.g., new-style usernames with different formats).
  if (info.path_hash.empty() && !info.project_path.empty()) {
    info.path_hash = short_path_hash(fs::path(info.project_path));
    utils::get_logger()->debug("Computed path_hash '{}' from project_path '{}'",
                               info.path_hash, info.project_path);
  }
  // project_path defaults to home_dir if not stored
  if (info.project_path.empty()) {
    info.project_path = info.home_dir;
  }

  // Verify ownership: project directory owner must match uid in state file
  struct stat st;
  if (stat(home_dir.c_str(), &st) == 0) {
    if (st.st_uid != info.uid) {
      utils::get_logger()->error(
          "Ownership mismatch: {} owner uid={} but state file claims uid={}",
          home_dir.string(), st.st_uid, info.uid);
      return std::nullopt;
    }
  }

  // Migrate legacy format: if hash field exists, rewrite to new format
  if (j.contains("hash")) {
    utils::get_logger()->info(
        "Migrating legacy state file format (removing hash field): {}",
        state_path.string());

    // Build new content without hash field
    std::string new_content = make_state_content(info, info.main_user);

    // Write new state file
    utils::unique_fd ufd(
        ::open(state_path.c_str(),
               O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644));
    if (ufd) {
      if (::write(ufd.get(), new_content.c_str(), new_content.size()) ==
          static_cast<ssize_t>(new_content.size())) {
        utils::get_logger()->info("State file migrated successfully: {}",
                                  state_path.string());
      } else {
        utils::get_logger()->error("Failed to write migrated state file: {}",
                                   state_path.string());
      }
    }
  }

  return info;
}

static unsigned int compute_next_seq(uid_t base_uid) {
  unsigned int max_seq = 0;
  setpwent();
  while (auto *pw = getpwent()) {
    if (pw->pw_uid > base_uid * 10000u &&
        pw->pw_uid < (base_uid + 1u) * 10000u) {
      unsigned int seq = pw->pw_uid - base_uid * 10000u;
      if (seq > max_seq)
        max_seq = seq;
    }
  }
  endpwent();
  return max_seq + 1;
}

std::string UserManager::compute_path_hash(const fs::path &canonical_path) {
  return short_path_hash(canonical_path);
}

UserManager::UserManager(const std::string &prefix,
                         const std::vector<fs::path> &allowed_bases)
    : prefix_(prefix), allowed_bases_(allowed_bases) {}

std::optional<std::string>
UserManager::compute_username(const fs::path &project_path) const {
  // Get canonical absolute path for stable hash
  std::error_code ec;
  fs::path canonical_path = fs::canonical(project_path, ec);
  if (ec) {
    utils::get_logger()->error("Cannot resolve canonical path for '{}': {}",
                               project_path.string(), ec.message());
    return std::nullopt;
  }

  // Compute SHA256 hash of canonical path, take first 6 hex chars
  std::string path_hash = short_path_hash(canonical_path);

  // Username format: prefix + effective_user + "_" + path_hash[:6]
  std::string username =
      prefix_ + utils::get_effective_username() + "_" + path_hash;
  std::transform(username.begin(), username.end(), username.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  // Validate username format (should always pass with this scheme)
  if (!utils::validate_username(username)) {
    utils::get_logger()->error(
        "Generated username '{}' is invalid. "
        "This should never happen with hash-based naming.",
        username);
    return std::nullopt;
  }

  // Collision detection is not needed here: this helper only derives the
  // legacy name for lookup/removal and never creates a user.
  return username;
}

std::optional<std::string>
UserManager::derive_username(const fs::path &project_path) const {
  return compute_username(project_path);
}

bool UserManager::execute_useradd(const std::string &username,
                                  const fs::path &home_dir, uid_t uid,
                                  gid_t gid) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username: {}", username);
    return false;
  }

  auto grp_result =
      utils::exec_safe({"groupadd", "--gid", std::to_string(gid), username});
  if (grp_result.exit_code != 0) {
    if (grp_result.stderr_output.find("already exists") == std::string::npos) {
      utils::get_logger()->warn("groupadd warning: {}",
                                grp_result.stderr_output);
    }
  }

  auto result = utils::exec_safe(
      {"useradd", "--uid", std::to_string(uid), "--gid", std::to_string(gid),
       "--home-dir", home_dir.string(), "--shell", "/bin/bash", "--comment",
       "ai-mirror managed user", username});
  if (result.exit_code != 0) {
    utils::get_logger()->error("useradd failed: {}", result.stderr_output);
    return false;
  }

  // Login defaults may disable home creation; create it explicitly so the
  // state file and SSH material have a writable owner.
  std::error_code home_ec;
  if (!fs::exists(home_dir, home_ec)) {
    fs::create_directories(home_dir, home_ec);
  }
  if (home_ec) {
    utils::get_logger()->error("Failed to create home {}: {}",
                               home_dir.string(), home_ec.message());
    return false;
  }
  if (::chown(home_dir.c_str(), uid, gid) != 0) {
    utils::get_logger()->error("Failed to chown home {}: {}", home_dir.string(),
                               strerror(errno));
    return false;
  }

  // Home directory mode stays at the system default (see root.md §2 design
  // principles): am does not chmod the AI user home.

  auto unlock = utils::exec_safe({"passwd", "-u", username});
  if (unlock.exit_code != 0) {
    utils::exec_safe({"usermod", "-p", "", username});
  }

  // 🚫 SECURITY: AI users must NEVER be added to the 'ai-mirror' group.
  // The ai-mirror group has sudoers rules granting root access via
  // ai-mirror-bin.  Adding AI users to this group would allow them to
  // execute arbitrary root commands, bypassing project security isolation.
  // See memory/experiments.md 2026-07-08 CRITICAL entry for details.
  // AI users interact with `am` indirectly through the main user only.

  return true;
}

bool UserManager::execute_userdel(const std::string &username,
                                  bool remove_home) {
  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username for deletion: {}", username);
    return false;
  }

  // Capture GID before userdel removes the user entry
  gid_t user_gid = static_cast<gid_t>(-1);
  struct passwd *pw = getpwnam(username.c_str());
  if (pw) {
    user_gid = pw->pw_gid;
  }

  // Phase 1: Kill all processes owned by this user.
  // pkill SIGTERM first, then SIGKILL for stubborn processes.
  utils::get_logger()->info("Terminating processes for user {}", username);

  // Round 1: SIGTERM
  utils::exec_safe({"pkill", "-u", username});
  std::this_thread::sleep_for(std::chrono::seconds(2));

  // Check if processes remain
  auto ps_check = utils::exec_safe({"ps", "-u", username, "-o", "pid="});
  bool has_procs = (ps_check.exit_code == 0) && !ps_check.stdout_output.empty();

  if (has_procs) {
    // Round 2: SIGKILL for stubborn processes
    utils::get_logger()->warn("Force killing remaining processes for user {}",
                              username);
    utils::exec_safe({"pkill", "-9", "-u", username});
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }

  // Phase 2: Remove user with userdel.
  // On final retry, use -f (force) to bypass "currently used by process".
  const int retry_limit = 3;
  for (int attempt = 1; attempt <= retry_limit; ++attempt) {
    std::vector<std::string> args;
    args.reserve(4);
    args.push_back("userdel");

    // Force flag on last attempt
    if (attempt == retry_limit) {
      args.push_back("-f");
    }
    if (remove_home) {
      args.push_back("--remove");
    }
    args.push_back(username);

    auto result = utils::exec_safe(args);
    if (result.exit_code == 0) {
      goto group_cleanup;
    }

    // User already gone — treat as success
    if (result.stderr_output.find("does not exist") != std::string::npos) {
      utils::get_logger()->info("User {} does not exist, skipping", username);
      return true;
    }

    // Mail spool warning is non-fatal
    if (result.stderr_output.find("mail spool") != std::string::npos &&
        result.stderr_output.find("not found") != std::string::npos) {
      goto group_cleanup;
    }

    if (attempt < retry_limit) {
      std::this_thread::sleep_for(std::chrono::seconds(2));
    }
  }

  // All attempts failed
  utils::get_logger()->error("Failed to remove user {} after {} attempts",
                             username, retry_limit);
  return false;

group_cleanup:
  // Delete the user's primary group (groupadd'd in execute_useradd)
  if (user_gid != static_cast<gid_t>(-1)) {
    auto grp_result = utils::exec_safe({"groupdel", username});
    if (grp_result.exit_code != 0) {
      utils::get_logger()->info("groupdel {}: {} (may already be removed)",
                                username, grp_result.stderr_output);
    } else {
      utils::get_logger()->info("Removed group: {} (gid={})", username,
                                user_gid);
    }
  }

  return true;
}

UserInfo UserManager::create_ai_user(const std::string &project_path) {
  fs::path proj(project_path);

  std::string main_user = utils::get_effective_username();

  if (!utils::is_path_allowed(proj, main_user, allowed_bases_)) {
    std::string err = "Project path not allowed for user '" + main_user +
                      "': " + proj.string();
    utils::get_logger()->error("{}", err);
    return {"", "", "", "", "", 0, 0, false, err, {}};
  }

  std::string main_home = utils::get_effective_home();
  if (main_home.empty()) {
    main_home = utils::get_home_dir(main_user);
  }
  if (main_home.empty()) {
    std::string err =
        "Cannot determine home directory for user '" + main_user + "'";
    utils::get_logger()->error("{}", err);
    return {"", "", "", "", "", 0, 0, false, err, {}};
  }

  std::error_code ec;
  fs::path abs_proj = fs::canonical(proj, ec);
  if (ec) {
    abs_proj = fs::weakly_canonical(fs::absolute(proj), ec);
    if (ec) {
      std::string err = "Cannot resolve project path: " + proj.string();
      utils::get_logger()->error("{}", err);
      return {"", "", "", "", "", 0, 0, false, err, {}};
    }
  }

  std::string main_home_canon;
  fs::path mh = fs::canonical(main_home, ec);
  if (!ec) {
    main_home_canon = mh.string();
  } else {
    main_home_canon = fs::weakly_canonical(main_home).string();
  }
  if (main_home_canon.empty()) {
    std::string err = "Cannot canonicalize home directory: " + main_home;
    utils::get_logger()->error("{}", err);
    return {"", "", "", "", "", 0, 0, false, err, {}};
  }

  std::string ps = abs_proj.string();

  // Check project path permissions using is_path_allowed
  // This handles owner, group, and other permissions properly
  if (!utils::is_path_allowed(abs_proj, main_user, allowed_bases_)) {
    std::string err = "Project path not accessible by user: " + ps;
    utils::get_logger()->error("{}", err);
    return {"", "", "", "", "", 0, 0, false, err, {}};
  }

  // Also check SYSTEM_DIRS blacklist (skip for root user)
  uid_t login_uid = utils::get_login_uid();
  if (login_uid == 0)
    login_uid = geteuid();
  if (login_uid != 0 && !security::validate_path_allowed(abs_proj)) {
    std::string err = "Project path in system directory (not allowed): " + ps;
    utils::get_logger()->error("{}", err);
    return {"", "", "", "", "", 0, 0, false, err, {}};
  }

  // Current layout keeps .am_status in /home/ai_<hash>; the project directory
  // no longer hosts the state file.  Fall back to the project directory so
  // legacy projects (home == project) keep working.
  fs::path state_home = ai_user_home_for_project(abs_proj);
  auto state = read_state_file(state_home);
  if (!state) {
    state = read_state_file(abs_proj);
  }
  if (state) {
    if (user_exists(state->username)) {
      auto sys_info = get_user_info(state->username);
      if (sys_info && sys_info->uid == state->uid &&
          sys_info->gid == state->gid) {
        utils::get_logger()->info(
            "User already exists (state file matches): {} (uid={})",
            state->username, state->uid);
        // Fix permissions for the existing AI user home.
        fs::path existing_home =
            state->home_dir.empty() ? state_home : fs::path(state->home_dir);
        fix_home_dir_permissions(existing_home, main_user);

        // Repair state files written before project_path/path_hash were
        // persisted: read_state backfills project_path from home_dir, which
        // makes `am cd` remap the project into the AI home instead of using
        // the project's real location.
        const std::string expected_project = abs_proj.string();
        const std::string expected_hash = compute_path_hash(abs_proj);
        if (state->project_path != expected_project ||
            state->path_hash != expected_hash) {
          state->project_path = expected_project;
          state->path_hash = expected_hash;
          if (!write_state_file(existing_home, *state, main_user)) {
            utils::get_logger()->error(
                "Failed to repair project_path in state file: {}",
                ai_user_status_file(existing_home).string());
          }
        }
        // 索引自愈：升级前创建的用户由路径哈希兜底找到，登记后 am cd 走
        // 单文件索引（不再重复计算/回退）。
        register_project_index(abs_proj, proj, state->username);
        return *state;
      }
      utils::get_logger()->warn(
          "State file exists but system uid/gid mismatch, will recreate");
    }
  }

  // Legacy recovery: reuse an existing {prefix}{main_user}_{hash6} user so an
  // `am create` on a legacy project does not spawn a second AI user.
  auto legacy_opt = derive_username(proj);
  if (legacy_opt && user_exists(*legacy_opt)) {
    auto existing = get_user_info(*legacy_opt);
    if (existing) {
      existing->project_path = abs_proj.string();
      existing->path_hash = compute_path_hash(abs_proj);
      write_state_file(abs_proj, *existing, main_user);
      utils::get_logger()->info(
          "Recovered existing legacy user: {} (uid={}), wrote state file",
          existing->username, existing->uid);
      fix_home_dir_permissions(abs_proj, main_user);
      register_project_index(abs_proj, proj, existing->username);
      return *existing;
    }
  }

  // Current layout: random ai_<hash> user, home /home/ai_<hash>.  The hash is
  // drawn from a CSPRNG so the same project path on different hosts gets
  // different accounts; the path→user mapping is kept in ai_user_index.
  std::string username = new_random_ai_username();
  if (username.empty()) {
    std::string err = "Failed to generate a unique AI user name";
    utils::get_logger()->error("{}", err);
    return {"", "", "", abs_proj.string(), "", 0, 0, false, err, {}};
  }
  fs::path home_dir = fs::path(kAiUserHomeRoot) / username;
  std::string path_hash = compute_path_hash(abs_proj);
  std::string project_path_str = abs_proj.string();

  if (user_exists(username)) {
    auto info = get_user_info(username);
    if (!info) {
      utils::get_logger()->error("User '{}' exists but getpwnam failed",
                                 username);
      return {username,
              proj.string(),
              "",
              "",
              "",
              0,
              0,
              false,
              "getpwnam lookup failed",
              {}};
    }
    // Fill project_path and path_hash for existing user
    info->project_path = project_path_str;
    info->path_hash = path_hash;
    info->home_dir = home_dir.string();
    // The user may outlive its home directory (manual cleanup).  Recreate it
    // when missing and always keep the directory itself owned by the AI user
    // so the state ownership check passes.
    std::error_code home_ec;
    if (!fs::exists(home_dir, home_ec)) {
      fs::create_directories(home_dir, home_ec);
    }
    if (!home_ec) {
      struct passwd *pw = getpwnam(username.c_str());
      if (pw && ::chown(home_dir.c_str(), pw->pw_uid, pw->pw_gid) != 0) {
        utils::get_logger()->warn("Failed to chown home {}: {}",
                                  home_dir.string(), strerror(errno));
      }
    } else {
      utils::get_logger()->error("Failed to create home {}: {}",
                                 home_dir.string(), home_ec.message());
      return {username,
              home_dir.string(),
              "",
              project_path_str,
              path_hash,
              0,
              0,
              false,
              "failed to create AI user home",
              {}};
    }
    write_state_file(home_dir, *info, main_user);
    utils::get_logger()->info(
        "User already exists: {} (uid={}), wrote state file", info->username,
        info->uid);
    fix_home_dir_permissions(home_dir, main_user);
    register_project_index(abs_proj, proj, info->username);
    return *info;
  }

  uid_t base_uid = utils::get_login_uid();
  if (base_uid == 0)
    base_uid = getuid();
  unsigned int seq = compute_next_seq(base_uid);
  uid_t new_uid = base_uid * 10000u + seq;
  gid_t new_gid = new_uid;

  if (!execute_useradd(username, home_dir, new_uid, new_gid)) {
    std::string err =
        "useradd failed for '" + username + "': see logs for details";
    utils::get_logger()->error("{}", err);
    return {username,  home_dir.string(),
            "",        project_path_str,
            path_hash, new_uid,
            new_gid,   false,
            err,       {}};
  }

  // Change home_dir group to main user's primary group and add group write
  // so that main user can create sub-projects inside AM home
  fix_home_dir_permissions(home_dir, main_user);

  auto info = get_user_info(username);
  if (!info) {
    UserInfo created{username,  home_dir.string(),
                     "",        project_path_str,
                     path_hash, new_uid,
                     new_gid,   true,
                     "",        {}};
    write_state_file(home_dir, created, main_user);
    register_project_index(abs_proj, proj, username);
    utils::get_logger()->info("Created ai-user: {} (uid={})", username,
                              new_uid);
    return created;
  }

  // get_user_info() only reads /etc/passwd, so project_path/path_hash are
  // empty here. Persist them explicitly: otherwise the state file stores
  // empty values and read_state_file backfills project_path from home_dir,
  // which hides the real project from consumers scanning .am_status.
  info->project_path = project_path_str;
  info->path_hash = path_hash;
  info->home_dir = home_dir.string();
  write_state_file(home_dir, *info, main_user);
  register_project_index(abs_proj, proj, username);
  utils::get_logger()->info("Created ai-user: {} (uid={})", username,
                            info->uid);
  return *info;
}

bool UserManager::remove_ai_user(const std::string &username, bool force) {
  if (!user_exists(username)) {
    return false;
  }

  if (!utils::validate_username(username)) {
    utils::get_logger()->error("Invalid username for removal: {}", username);
    return false;
  }

  std::string effective_user = utils::get_effective_username();
  std::string prefix_check = prefix_ + effective_user + "_";
  bool legacy_match = username.length() > prefix_check.length() &&
                      username.substr(0, prefix_check.length()) == prefix_check;
  bool new_match = is_ai_username(username);
  if (new_match) {
    // The ai_<hash> name carries no owner; require the state file to record
    // the calling user as the owner.
    auto state = read_state_file(fs::path(kAiUserHomeRoot) / username);
    new_match = state && !state->main_user.empty() &&
                state->main_user == effective_user;
  }
  if (!legacy_match && !new_match) {
    utils::get_logger()->error("Refusing to remove non-ai-mirror user: {}",
                               username);
    return false;
  }

  if (!execute_userdel(username, force)) {
    return false;
  }
  // 用户已删除：清理 项目路径 → 用户名 索引，避免 am cd 命中已不存在的账号。
  if (!ai_user_index_unregister_user(username)) {
    utils::get_logger()->debug("No index entries removed for {}", username);
  }
  return true;
}

std::optional<UserInfo>
UserManager::get_user_info(const std::string &username) const {
  auto *pw = getpwnam(username.c_str());
  if (!pw) {
    return std::nullopt;
  }
  return UserInfo{username,   pw->pw_dir, "",   "", "",
                  pw->pw_uid, pw->pw_gid, true, "", {}};
}

bool UserManager::user_exists(const std::string &username) const {
  return getpwnam(username.c_str()) != nullptr;
}

std::vector<UserInfo> UserManager::list_ai_users() const {
  std::vector<UserInfo> users;
  std::string prefix_str = prefix_ + utils::get_effective_username() + "_";

  setpwent();
  while (auto *pw = getpwent()) {
    std::string name(pw->pw_name);
    bool legacy_match = name.length() > prefix_str.length() &&
                        name.substr(0, prefix_str.length()) == prefix_str;
    if (legacy_match || is_ai_user_home(fs::path(pw->pw_dir))) {
      UserInfo info{name,       pw->pw_dir, "",   "", "",
                    pw->pw_uid, pw->pw_gid, true, "", {}};
      // Try to read state file for project_path and path_hash
      auto state = read_state_file(pw->pw_dir);
      if (state) {
        info.project_path = state->project_path;
        info.path_hash = state->path_hash;
        info.main_user = state->main_user;
      }
      users.push_back(info);
    }
  }
  endpwent();

  return users;
}

std::optional<UserInfo> UserManager::read_state(const fs::path &project_dir) {
  // Legacy layout: state file lives in the project directory (home == project).
  auto legacy = read_state_file(project_dir);
  if (legacy) {
    return legacy;
  }
  // Current layout: state file lives in /home/ai_<hash>.
  return read_state_for_project(project_dir);
}

std::optional<UserInfo>
UserManager::read_state_for_project(const fs::path &project_path,
                                    const fs::path &home_root) {
  std::error_code ec;
  fs::path canonical = fs::canonical(project_path, ec);
  if (ec) {
    canonical = fs::weakly_canonical(fs::absolute(project_path), ec);
  }
  if (ec) {
    return std::nullopt;
  }
  const std::string canonical_str = canonical.string();

  // 1) 本机索引：新建用户的随机用户名只能由索引得到。
  if (auto entry = ai_user_index_lookup(canonical_str)) {
    auto state = read_state_file(fs::path(home_root) / entry->username);
    if (state) {
      apply_canonical_project_path(*state, canonical);
      return state;
    }
  }

  // 2) 旧路径哈希派生：升级前创建的 ai_<sha256(path)> 用户没有索引条目。
  const fs::path legacy_home =
      fs::path(home_root) / ai_user_home_name(make_ai_user_hash(canonical_str));
  if (auto state = read_state_file(legacy_home)) {
    apply_canonical_project_path(*state, canonical);
    // 自愈：登记索引，后续 am cd/update 走单文件查找。
    ai_user_index_register(canonical_str, state->username);
    return state;
  }

  // 3) 索引与派生均未命中：扫描 home_root 下的 .am_status 反查项目路径。
  //    仅在默认 /home 布局下兜底（测试注入的临时 home_root 不走扫描）。
  if (home_root == fs::path(kAiUserHomeRoot)) {
    if (auto entry = ai_user_index_scan(canonical_str, home_root)) {
      auto state = read_state_file(fs::path(home_root) / entry->username);
      if (state) {
        apply_canonical_project_path(*state, canonical);
        ai_user_index_register(canonical_str, entry->username);
        return state;
      }
    }
  }
  return std::nullopt;
}

std::optional<UserInfo>
UserManager::read_state_for_path_no_stat(const fs::path &project_path,
                                         const fs::path &home_root) {
  // `am cd` 专用：任何分支都不得 stat/open 目标项目路径（stale BeeGFS bind
  // mount 上会进入不可中断 D 状态）。只访问本机索引、/home 下状态文件与
  // /etc/passwd。
  const std::string normalized =
      ai_user_index_normalize_path(project_path.string());
  if (normalized.empty()) {
    return std::nullopt;
  }

  // 1) 索引命中：项目路径与用户名都由索引给出。
  if (auto entry = ai_user_index_lookup(normalized)) {
    if (auto state = read_state_file(home_root / entry->username)) {
      state->project_path = entry->project_path;
      state->path_hash = compute_path_hash(fs::path(entry->project_path));
      return state;
    }
    // 状态文件不可读时仍可用索引信息（SSH 目标与 home 已知），但不放行
    // 归属校验：返回空让调用方走本地 cd，避免把项目误判成 AI 用户目录。
    return std::nullopt;
  }

  // 2) 旧路径哈希派生（升级前用户）：只读 /home 下的状态文件。
  const fs::path legacy_home =
      home_root / ai_user_home_name(make_ai_user_hash(normalized));
  if (auto state = read_state_file(legacy_home)) {
    // 旧状态文件常缺 project_path，read_state_file 会把它回填为 home_dir。
    // 这类用户 home 是 /home/ai_<hash>，并不等于项目目录；用户名由
    // hash(normalized) 派生，normalized 就是真正的项目根。不覆盖会让
    // ai_user_access_path 退化成 /home/ai_<hash>/<相对路径>（该路径不存在），
    // 远端 cd 报 No such file or directory（am cd 不切换用户）。
    if (state->project_path.empty() || state->project_path == state->home_dir) {
      state->project_path = normalized;
      state->path_hash = compute_path_hash(fs::path(normalized));
    }
    return state;
  }

  // 3) 不在此处扫描 /etc/passwd：legacy 布局由调用方用
  //    find_legacy_ai_user_containing() 一次性处理，避免逐级祖先重复扫描。

  // 4) 目标位于某个 AI 用户 home 内（/home/ai_<hash> 或其子目录）：状态文件
  //    在 /home（本地盘），直接读取，不触碰项目挂载点。
  for (fs::path cursor = project_path;
       !cursor.empty() && cursor != "/" && cursor != fs::path(kAiUserHomeRoot);
       cursor = cursor.parent_path()) {
    if (is_ai_user_home(cursor)) {
      if (auto state = read_state_file(cursor)) {
        return state;
      }
      break;
    }
  }

  return std::nullopt;
}

std::optional<UserInfo>
UserManager::find_legacy_ai_user_containing(const fs::path &project_path,
                                            const std::string &main_user,
                                            const fs::path &passwd_path) {
  const std::string normalized =
      ai_user_index_normalize_path(project_path.string());
  if (normalized.empty()) {
    return std::nullopt;
  }

  // 直接解析 /etc/passwd（本机小文件，几十微秒），避免 getpwent() 逐条走
  // NSS 的开销（实测 598 条约 1ms，是 am cd 本地路径的主要耗时）。只按行做
  // string_view 切分，匹配成功后才构造字符串，全程无逐行堆分配。legacy 用户
  // 由 useradd 创建，必然在 /etc/passwd 中。
  std::ifstream in(passwd_path);
  if (!in) {
    return std::nullopt;
  }

  std::optional<UserInfo> best;
  std::size_t best_len = 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::string_view view(line);
    const auto f1 = view.find(':');
    if (f1 == std::string_view::npos) {
      continue;
    }
    const std::string_view name = view.substr(0, f1);
    const auto f2 = view.find(':', f1 + 1); // password
    if (f2 == std::string_view::npos) {
      continue;
    }
    const auto f3 = view.find(':', f2 + 1); // uid
    if (f3 == std::string_view::npos) {
      continue;
    }
    const auto f4 = view.find(':', f3 + 1); // gid
    if (f4 == std::string_view::npos) {
      continue;
    }
    const auto f5 = view.find(':', f4 + 1); // gecos
    if (f5 == std::string_view::npos) {
      continue;
    }
    const auto f6 = view.find(':', f5 + 1); // home
    if (f6 == std::string_view::npos) {
      continue;
    }
    const std::string_view home_view = view.substr(f5 + 1, f6 - f5 - 1);
    if (home_view.empty() || home_view[0] != '/') {
      continue;
    }
    if (name.size() < 4 || name.find('_') == std::string_view::npos) {
      continue;
    }
    // legacy 命名结构（两种历史形态，home 都是项目目录本身）：
    //   (a) ..._<6 位小写十六进制>：路径哈希派生，名字与目录名无关；
    //   (b) <prefix><main_user>_<目录名>：人类可读派生，home basename 以尾段
    //       开头（useradd 32 字符上限会截断目录名）。
    bool legacy_named = false;
    const auto sep = name.rfind('_');
    if (sep != std::string_view::npos && name.size() - sep - 1 == 6) {
      bool hex = true;
      for (std::size_t i = sep + 1; i < name.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
          hex = false;
          break;
        }
      }
      legacy_named = hex;
    }
    if (!legacy_named && !main_user.empty()) {
      const auto sep0 = name.find('_');
      if (sep0 > main_user.size() && sep0 + 1 < name.size()) {
        const std::string_view owner = name.substr(0, sep0);
        const bool owner_matches =
            owner.compare(owner.size() - main_user.size(), main_user.size(),
                          main_user) == 0;
        if (owner_matches) {
          const std::string_view suffix = name.substr(sep0 + 1);
          const auto slash = home_view.rfind('/');
          const std::string_view home_base =
              home_view.substr(slash == std::string_view::npos ? 0 : slash + 1);
          legacy_named = home_base.size() >= suffix.size() &&
                         home_base.compare(0, suffix.size(), suffix) == 0;
        }
      }
    }
    if (!legacy_named) {
      continue;
    }
    // 先做纯字符串的祖先判断（最便宜），只有 home 命中目标祖先的极少数
    // 条目才继续做路径规范化 —— 本机 /etc/passwd 有 400 个 ..._<6hex> 账号，
    // 若逐个构造 fs::path 会多耗 0.6ms。
    // 该判定与 path_is_under() 同语义，此处刻意手写：本函数在热路径上遍历
    // 全部账号，不能为每个账号构造 fs::path（实测 +0.6ms/次 cd）。
    const bool ancestor =
        normalized == home_view ||
        (normalized.size() > home_view.size() &&
         normalized.compare(0, home_view.size(), home_view) == 0 &&
         normalized[home_view.size()] == '/');
    if (!ancestor) {
      continue;
    }
    // 当前布局的 home 在 /home/ai_<hash>，不是项目目录。
    const fs::path home_path{std::string(home_view)};
    if (is_ai_user_home(home_path)) {
      continue;
    }
    const std::string home_norm =
        ai_user_index_normalize_path(std::string(home_view));
    if (home_norm.empty()) {
      continue;
    }
    if (home_norm.size() < best_len) {
      continue; // 保留最深（最长 home）的匹配
    }
    UserInfo info;
    info.username = std::string(name);
    info.home_dir = std::string(home_view);
    info.project_path = home_norm;
    info.uid = static_cast<uid_t>(std::strtoul(
        std::string(view.substr(f2 + 1, f3 - f2 - 1)).c_str(), nullptr, 10));
    info.gid = static_cast<gid_t>(std::strtoul(
        std::string(view.substr(f3 + 1, f4 - f3 - 1)).c_str(), nullptr, 10));
    info.exists = true;
    best = std::move(info);
    best_len = home_norm.size();
  }
  return best;
}

void UserManager::apply_canonical_project_path(
    UserInfo &info, const fs::path &canonical_project_path) {
  const std::string canonical_str = canonical_project_path.string();
  if (info.project_path == canonical_str &&
      info.path_hash == compute_path_hash(canonical_project_path)) {
    return;
  }
  info.project_path = canonical_str;
  info.path_hash = compute_path_hash(canonical_project_path);
}

std::optional<UserInfo>
UserManager::read_state_from_home(const fs::path &home_dir) {
  return read_state_file(home_dir);
}

bool UserManager::repair_state_project_path(
    const fs::path &home_dir, const fs::path &canonical_project_path) {
  // `canonical_project_path` is already canonical (path_resolver or the
  // caller's project probe); canonicalizing again would stat the project
  // mount target, which can hang on a stale BeeGFS bind mount (D state).
  auto state = read_state_file(home_dir);
  if (!state) {
    return false;
  }
  const std::string canonical_str = canonical_project_path.string();
  const std::string expected_hash = compute_path_hash(canonical_project_path);
  if (state->project_path == canonical_str &&
      state->path_hash == expected_hash) {
    return true;
  }
  state->project_path = canonical_str;
  state->path_hash = expected_hash;
  if (!write_state_file(home_dir, *state, state->main_user)) {
    // WARN: 修复失败不阻断调用方（read_state_for_project 已按项目路径覆盖），
    // 下一次 root 身份的 am cd 会重试。
    utils::get_logger()->warn("Failed to repair project_path in state file: {}",
                              ai_user_status_file(home_dir).string());
    return false;
  }
  utils::get_logger()->info("Repaired project_path in state file: {} -> {}",
                            ai_user_status_file(home_dir).string(),
                            canonical_str);
  return true;
}

bool UserManager::is_ai_user_of(const std::string &username,
                                const std::string &main_user,
                                const std::string &prefix) {
  if (username.empty() || main_user.empty()) {
    return false;
  }

  std::string legacy_prefix = prefix + main_user + "_";
  if (username.size() > legacy_prefix.size() &&
      username.compare(0, legacy_prefix.size(), legacy_prefix) == 0) {
    return true;
  }

  if (!is_ai_username(username)) {
    return false;
  }
  // ai_<hash> has no owner in the name: ownership comes from .am_status.
  auto state = read_state_file(fs::path(kAiUserHomeRoot) / username);
  return state && !state->main_user.empty() && state->main_user == main_user;
}

bool UserManager::update_state_mounts(const std::string &username,
                                      const fs::path &home_dir,
                                      const std::string &prefix) {
  // 1. Read existing state
  auto info_opt = read_state_file(home_dir);
  if (!info_opt) {
    // read_state_file may have rejected the file due to uid/gid mismatch
    // (user was recreated with new uid).  Try full rebuild from passwd +
    // /proc/mounts before giving up.
    utils::get_logger()->warn(
        "update_state_mounts: cannot read .am_status for {} in {}, "
        "attempting rebuild",
        username, home_dir.string());

    // Derive main_user from username format: {prefix}{main_user}_{hash}.
    // ai_<hash> carries no owner and no project path, so a rebuild cannot be
    // reconstructed here; `am update <project>` performs it with the CLI
    // arguments.
    std::string main_user;
    if (is_ai_username(username)) {
      utils::get_logger()->warn(
          "update_state_mounts: ai_<hash> state is unrecoverable from name "
          "alone, run 'am update <project>' to rebuild: {}",
          username);
    } else if (prefix.empty()) {
      main_user = utils::get_effective_username();
    } else {
      auto rest = username.substr(prefix.size());
      auto pos = rest.find('_');
      if (pos != std::string::npos) {
        main_user = rest.substr(0, pos);
      }
    }

    if (!main_user.empty() &&
        rebuild_state(home_dir, username, main_user, home_dir, prefix)) {
      info_opt = read_state_file(home_dir);
    }

    if (!info_opt) {
      utils::get_logger()->error(
          "update_state_mounts: cannot read .am_status for {} in {}", username,
          home_dir.string());
      return false;
    }
  }

  // 2. Get current mount list via Graft (reads /proc/mounts → device + fstype)
  Graft graft(prefix);
  auto mount_entries = graft.list_mounts(username);

  // 3. Read /proc/self/mountinfo to get the REAL source path.
  //    /proc/mounts column 1 (device) shows "beegfs_nodev" for all BeeGFS
  //    mounts — this is the FUSE device name, not the actual source path.
  //    /proc/self/mountinfo field 4 (root) contains the ORIGINAL source
  //    path of a bind mount, relative to the *filesystem* root:
  //      beegfs_nodev /target/path/.bashrc beegfs ...
  //      mountinfo field 4 (root) = /usr/maxx/.bashrc  ← REAL source!
  //    Full source = filesystem_root_mount + root_field
  //    = /mnt/beegfs_data + /usr/maxx/.bashrc
  //    = /mnt/beegfs_data/usr/maxx/.bashrc
  //
  //    The filesystem root MUST be the mount point of the same device with
  //    root "/" (core::bind_source_of).  Walking up to the first ancestor with
  //    root "/" instead picks the parent mount — for a BeeGFS bind whose
  //    target is under /home that is the /home xfs filesystem, yielding
  //    "/home/usr/maxx/.gitconfig", a path that exists nowhere.  Such bogus
  //    sources made every later repair fail (measured on 98.7: 344 sandboxes
  //    lost their ~/.gitconfig bind).
  std::unordered_map<std::string, std::string>
      mountinfo_source; // target→source
  {
    std::ifstream mi("/proc/self/mountinfo");
    if (mi.is_open()) {
      std::stringstream buf;
      buf << mi.rdbuf();
      auto all = core::parse_mountinfo(buf.str());
      for (const auto &e : all) {
        if (e.root == "/")
          continue; // root mounts are the device bases, not binds
        std::string abs_source = core::bind_source_of(all, e);
        if (abs_source.empty())
          continue;
        core::strip_deleted_bind_marker(abs_source);
        mountinfo_source[e.target] = abs_source;
      }
    }
  }

  // 4. Convert MountEntry → MountInfo with real source and stat
  std::vector<MountInfo> mounts;
  for (const auto &me : mount_entries) {
    MountInfo mi;
    mi.source = me.source.string();
    mi.target = me.target.string();
    mi.fstype = me.fstype;
    mi.read_only = me.read_only;

    // For virtual filesystems (BeeGFS), /proc/mounts only shows the FUSE
    // device name.  Get the REAL source path from /proc/self/mountinfo
    // field 4 (root), then stat() it for real inode/dev/size.
    if (is_virtual_source(mi.source, mi.fstype)) {
      auto sit = mountinfo_source.find(mi.target);
      if (sit != mountinfo_source.end()) {
        mi.source = sit->second; // real source path
        // Keep fstype for serialization so mount health checks can identify
        // virtual filesystems; make_mounts_json already includes
        // source_stat when source is a real path (starts with '/').
        // No longer cleared — was previously cleared to let
        // make_mounts_json include source_stat, but the JSON
        // serializer now handles this correctly.
        struct stat st;
        if (::stat(mi.source.c_str(), &st) == 0) {
          mi.source_stat.ino = st.st_ino;
          mi.source_stat.dev = st.st_dev;
          mi.source_stat.mode = st.st_mode;
          mi.source_stat.uid = st.st_uid;
          mi.source_stat.gid = st.st_gid;
          mi.source_stat.size = st.st_size;
          mi.source_stat.mtime = st.st_mtime;
        }
      }
    } else {
      struct stat st;
      if (::stat(me.source.c_str(), &st) == 0) {
        mi.source_stat.ino = st.st_ino;
        mi.source_stat.dev = st.st_dev;
        mi.source_stat.mode = st.st_mode;
        mi.source_stat.uid = st.st_uid;
        mi.source_stat.gid = st.st_gid;
        mi.source_stat.size = st.st_size;
        mi.source_stat.mtime = st.st_mtime;
      }
    }
    mounts.push_back(std::move(mi));
  }

  // 4. 内容未变则不写：.am_status 在 BeeGFS 上，每次 rewrite 都是网络往返。
  // 健康轮次本不应产生写操作；日志显示修复后的状态写正是卡死点。
  auto mount_equal = [](const MountInfo &a, const MountInfo &b) {
    return a.source == b.source && a.target == b.target &&
           a.fstype == b.fstype && a.read_only == b.read_only &&
           a.source_stat.ino == b.source_stat.ino &&
           a.source_stat.dev == b.source_stat.dev &&
           a.source_stat.size == b.source_stat.size &&
           a.source_stat.mtime == b.source_stat.mtime;
  };
  const auto by_target = [](const MountInfo &a, const MountInfo &b) {
    return a.target < b.target;
  };
  std::sort(mounts.begin(), mounts.end(), by_target);
  std::sort(info_opt->mounts.begin(), info_opt->mounts.end(), by_target);
  if (mounts.size() == info_opt->mounts.size() &&
      std::equal(mounts.begin(), mounts.end(), info_opt->mounts.begin(),
                 mount_equal)) {
    utils::get_logger()->debug(
        "update_state_mounts: {} mount(s) unchanged for {}, skip write",
        mounts.size(), username);
    return true;
  }
  info_opt->mounts = std::move(mounts);

  // 5. Rewrite state file with updated mounts
  if (!write_state_file(home_dir, *info_opt, info_opt->main_user)) {
    utils::get_logger()->error(
        "update_state_mounts: failed to write .am_status for {}", username);
    return false;
  }

  utils::get_logger()->info(
      "update_state_mounts: updated {} mount(s) in .am_status for {}",
      info_opt->mounts.size(), username);
  return true;
}

bool UserManager::rebuild_state(const fs::path &home_dir,
                                const std::string &username,
                                const std::string &main_user,
                                const fs::path &project_path,
                                const std::string &prefix) {
  // 1. Lookup uid/gid from /etc/passwd
  struct passwd *pw = getpwnam(username.c_str());
  if (!pw) {
    utils::get_logger()->error(
        "rebuild_state: user '{}' not found in /etc/passwd", username);
    return false;
  }

  // 2. Build UserInfo from authoritative sources
  UserInfo info;
  info.username = username;
  info.uid = pw->pw_uid;
  info.gid = pw->pw_gid;
  info.home_dir = home_dir.string();
  info.main_user = main_user;
  info.project_path = project_path.string();
  info.path_hash = compute_path_hash(project_path);
  info.exists = true;

  // 3. Get mounts from kernel via Graft
  Graft graft(prefix);
  auto mount_entries = graft.list_mounts(username);
  for (const auto &me : mount_entries) {
    MountInfo mi;
    mi.source = me.source.string();
    mi.target = me.target.string();
    mi.fstype = me.fstype;
    mi.read_only = me.read_only;
    struct stat st;
    if (::stat(me.source.c_str(), &st) == 0) {
      mi.source_stat.ino = st.st_ino;
      mi.source_stat.dev = st.st_dev;
      mi.source_stat.mode = st.st_mode;
      mi.source_stat.uid = st.st_uid;
      mi.source_stat.gid = st.st_gid;
      mi.source_stat.size = st.st_size;
      mi.source_stat.mtime = st.st_mtime;
    }
    info.mounts.push_back(std::move(mi));
  }

  // 4. Atomic write
  if (!write_state_file(home_dir, info, main_user)) {
    utils::get_logger()->error(
        "rebuild_state: failed to write .am_status for {}", username);
    return false;
  }

  // 5. Fix home_dir ownership if it doesn't match the AI user
  //    (e.g. accidentally chowned to main user, or after user re-creation).
  //    chown requires root — skip with warning if not running as root.
  //    Only the directory itself is chowned, not its contents.
  if (geteuid() == 0) {
    struct stat dst_st;
    if (::stat(home_dir.c_str(), &dst_st) == 0 && dst_st.st_uid != info.uid) {
      if (::chown(home_dir.c_str(), info.uid, info.gid) == 0) {
        utils::get_logger()->info(
            "rebuild_state: fixed home_dir ownership {} -> {}:{}",
            home_dir.string(), info.uid, info.gid);
      } else {
        utils::get_logger()->warn("rebuild_state: cannot chown {} to {}:{}: {}",
                                  home_dir.string(), info.uid, info.gid,
                                  strerror(errno));
      }
    }
  } else {
    struct stat dst_st;
    if (::stat(home_dir.c_str(), &dst_st) == 0 && dst_st.st_uid != info.uid) {
      utils::get_logger()->warn(
          "rebuild_state: would chown {} (uid={} != expected {}), "
          "but not running as root",
          home_dir.string(), dst_st.st_uid, info.uid);
    }
  }

  // 6. Verify the written file is readable
  auto verify = read_state_file(home_dir);
  if (!verify) {
    utils::get_logger()->error(
        "rebuild_state: wrote .am_status for {} but read-back failed",
        username);
    return false;
  }

  utils::get_logger()->info(
      "rebuild_state: recovered .am_status for {} ({} mounts, path_hash={})",
      username, info.mounts.size(), info.path_hash);
  return true;
}

} // namespace ai_mirror::core

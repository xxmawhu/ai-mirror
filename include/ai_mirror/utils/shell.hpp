#pragma once

#include <filesystem>
#include <string>
#include <sys/types.h>
#include <vector>

namespace fs = std::filesystem;

namespace ai_mirror::utils {

struct ShellResult {
  int exit_code;
  std::string stdout_output;
  std::string stderr_output;
  bool timed_out = false; // true if process was killed by timeout
};

// Default timeout for exec_safe commands (seconds)
static constexpr int EXEC_SAFE_TIMEOUT_DEFAULT = 30;

// Execute command with security restrictions:
// 1. Command must be in ALLOWED_COMMANDS whitelist (by basename)
// 2. Command resolved via hardcoded absolute paths (no PATH lookup)
// 3. Uses fork()+execv() instead of popen()/system()
// 4. Timeout: kills process after EXEC_SAFE_TIMEOUT_DEFAULT seconds
ShellResult exec_safe(const std::vector<std::string> &args);
ShellResult exec_safe(const std::string &file,
                      const std::vector<std::string> &args);
// With custom timeout (seconds, 0 = no timeout)
ShellResult exec_safe(const std::string &file,
                      const std::vector<std::string> &args, int timeout_sec);

// Validate username format: [a-z0-9_] only, max 32 chars, first char non-digit.
// No hyphens allowed to ensure consistency with path_resolver detection logic.
bool validate_username(const std::string &username);

// Validate SSH public key format:
// - Must start with known key type: ssh-ed25519, ssh-rsa, ecdsa-sha2-nistp256,
//   ecdsa-sha2-nistp384, ecdsa-sha2-nistp521, sk-ssh-ed25519@openssh.com,
//   sk-ecdsa-sha2-nistp256@openssh.com
// - Rejects keys with SSH options prefix (e.g., command="/bin/false"
// ssh-ed25519 ...)
// - Base64 payload validated for valid characters
bool validate_ssh_public_key(const std::string &key);

// Validate SSH key type string against known types.
bool validate_key_type(const std::string &key_type);

bool is_root();
bool command_exists(const std::string &cmd);
std::string get_current_username();
std::string get_home_dir(const std::string &username);

// Resolve the effective username using /proc/self/loginuid first,
// falls back to geteuid() lookup. Ignores SUDO_USER/PKEXEC_UID to
// prevent environment variable spoofing.
std::string get_effective_username();
std::string get_effective_home();
std::string shell_escape(const std::string &s);
bool validate_path_no_shell_metachars(const std::string &path);

// Validate path is under main_user's home directory or allowed_bases.
// Uses fs::canonical() for existing paths. For non-existent paths,
// validates parent directory exists and is canonical under home/allowed_bases.
// Rejects paths with ".." components.
// allowed_bases: extra base paths beyond $HOME (e.g. BeeGFS mount points)
// deny_reason: optional out-param; if non-null, set to a human-readable reason
// when the function returns false (one of the validation rejections). Existing
// callers may omit it (defaults to nullptr).
bool is_path_allowed(const fs::path &p, const std::string &main_user,
                     const std::vector<fs::path> &allowed_bases = {},
                     std::string *deny_reason = nullptr);
bool is_path_allowed_parent(const fs::path &p, const std::string &main_user,
                            const std::vector<fs::path> &allowed_bases = {});

// Same as is_path_allowed but skips SYSTEM_DIRS blacklist check.
// Used by touch which only needs ownership validation, not path location
// restriction.
bool is_path_allowed_no_system_check(
    const fs::path &p, const std::string &main_user,
    const std::vector<fs::path> &allowed_bases = {});
uid_t get_login_uid();

// Check whether the invoking user is a member of the specified group.
// Without sudo/setuid the process groups are the caller's groups and are
// compared directly (skips getpwuid/getgrouplist NSS work); root/sudo keeps
// the SUDO_UID + passwd-group lookup.
bool is_group_member(const std::string &group_name);

// Reconcile AI user's supplementary groups against the configured groups
// from .ai-mirror.toml's [ai-user] groups field.
//
// DESIGN:
//   The .ai-mirror.toml [ai-user] groups config is the SOLE AUTHORITY for
//   what supplementary groups an AI user should have.  The main user's
//   system group membership is NOT used as reference because the main user
//   may have been added to AI-user-specific groups (imaxx_*) by legacy code.
//
// RULES:
//   1. AI user gets exactly: configured_groups + main_user_group
//   2. 'ai-mirror' is NEVER added (sudoers root access — security)
//   3. AI user's own primary group is NEVER removed
//   4. Any group NOT in target is removed (cleans up legacy pollution)
//
// ALGORITHM:
//   target  = configured_groups ∪ {main_user_group} - {ai-mirror}
//   to_add  = target - ai_user_current
//   to_remove = ai_user_current - target - {ai_primary_group}
//
// PARAMS:
//   ai_user            — AI username (e.g. "imaxx_a3f2b1")
//   main_user          — main username (e.g. "maxx")
//   configured_groups  — groups from [ai-user] in .ai-mirror.toml
//
// RETURNS:
//   Number of group changes applied (additions + removals), or -1 on error.
//
// THREAD SAFETY: Not thread-safe (uses getgrnam/getpwnam which return
// pointers to static storage). Call from single-threaded context only.
int reconcile_ai_user_groups(const std::string &ai_user,
                             const std::string &main_user,
                             const std::vector<std::string> &configured_groups);

} // namespace ai_mirror::utils

#include "ai_mirror/utils/shell.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grp.h>
#include <map>
#include <poll.h>
#include <pwd.h>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace ai_mirror::utils {

// Thread-safe strerror wrapper using GNU strerror_r.
// Returns a string describing the error code.
static std::string safe_strerror(int errnum) {
  char buf[128];
  // GNU strerror_r returns char* (may or may not use buf)
  char *ret = strerror_r(errnum, buf, sizeof(buf));
  if (ret != nullptr) {
    return std::string(ret);
  }
  return "Unknown error (errno=" + std::to_string(errnum) + ")";
}

static constexpr size_t PIPE_BUF_SIZE = 4096;
// Maximum bytes to read from a subprocess pipe (10MB).  Prevents memory
// exhaustion if a malicious or buggy subprocess produces infinite output
// (e.g. `while true; do echo x; done`).  Once exceeded, the read is truncated
// and a warning logged; the caller receives partial output rather than OOM.
static constexpr size_t MAX_READ_SIZE = 10 * 1024 * 1024;

/// 同时读取 stdout/stderr 两条管道，带毫秒级截止时间。
///
/// 旧实现直接 read() 到 EOF 后才进入 waitpid 超时逻辑：子进程若卡在
/// 文件系统调用（BeeGFS 上的 mount/setfacl）永不关管道，read 永久阻塞，
/// 超时永远不生效。这里用 poll 同时等待两条管道，截止时间到了就返回，
/// 由调用方杀子进程，单轮巡检不会被一个挂死的外部命令拖住。
/// @param timeout_ms 负值 = 不限时
static void drain_two_pipes(int out_fd, int err_fd, int timeout_ms,
                            std::string *out, std::string *err,
                            bool *timed_out) {
  for (const int fd : {out_fd, err_fd}) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }

  struct pollfd fds[2] = {{out_fd, POLLIN, 0}, {err_fd, POLLIN, 0}};
  bool open_fd[2] = {true, true};
  bool warned[2] = {false, false};
  std::string *dst[2] = {out, err};
  const auto deadline = timeout_ms >= 0
                            ? std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(timeout_ms)
                            : std::chrono::steady_clock::time_point::max();

  std::array<char, PIPE_BUF_SIZE> buf{};
  while (open_fd[0] || open_fd[1]) {
    int wait_ms = -1;
    if (timeout_ms >= 0) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now())
                            .count();
      if (left <= 0) {
        *timed_out = true;
        return;
      }
      wait_ms = static_cast<int>(left);
    }
    const int pr = ::poll(fds, 2, wait_ms);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr == 0) {
      *timed_out = true;
      return;
    }
    for (int i = 0; i < 2; ++i) {
      if (!open_fd[i] || (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
        continue;
      const ssize_t n = ::read(fds[i].fd, buf.data(), buf.size());
      if (n > 0) {
        if (dst[i]->size() <= MAX_READ_SIZE) {
          dst[i]->append(buf.data(), static_cast<size_t>(n));
        } else if (!warned[i]) {
          warned[i] = true;
          get_logger()->warn("drain_two_pipes: output exceeded {} bytes, "
                             "truncating",
                             MAX_READ_SIZE);
        }
      } else if (n == 0) {
        open_fd[i] = false;
        fds[i].fd = -1; // 已关闭：让 poll 忽略，避免 POLLNVAL 忙轮询
      } else if (errno != EAGAIN && errno != EINTR) {
        open_fd[i] = false;
        fds[i].fd = -1;
      }
    }
  }
}

static std::string resolve_command(const std::string &cmd) {
  if (cmd.empty())
    return "";

  static const std::map<std::string, std::string> COMMAND_PATHS = {
      {"mount", "/usr/bin/mount"},
      {"umount", "/usr/bin/umount"},
      {"chmod", "/usr/bin/chmod"},
      {"chown", "/usr/bin/chown"},
      {"useradd", "/usr/sbin/useradd"},
      {"userdel", "/usr/sbin/userdel"},
      {"groupadd", "/usr/sbin/groupadd"},
      {"groupdel", "/usr/sbin/groupdel"},
      {"usermod", "/usr/sbin/usermod"},
      {"passwd", "/usr/bin/passwd"},
      {"gpasswd", "/usr/bin/gpasswd"},
      {"ssh-keygen", "/usr/bin/ssh-keygen"},
      {"mkdir", "/usr/bin/mkdir"},
      {"cp", "/usr/bin/cp"},
      {"mv", "/usr/bin/mv"},
      {"getent", "/usr/bin/getent"},
      {"findmnt", "/usr/bin/findmnt"},
      {"which", "/usr/bin/which"},
      {"ssh", "/usr/bin/ssh"},
      {"ps", "/usr/bin/ps"},
      {"kill", "/usr/bin/kill"},
      {"pkill", "/usr/bin/pkill"},
      {"pgrep", "/usr/bin/pgrep"},
      {"getfacl", "/usr/bin/getfacl"},
      {"setfacl", "/usr/bin/setfacl"},
      {"systemctl", "/usr/bin/systemctl"},
      {"loginctl", "/usr/bin/loginctl"},
      {"systemd-run", "/usr/bin/systemd-run"},
  };

  if (cmd.find('/') != std::string::npos) {
    return cmd;
  }

  auto it = COMMAND_PATHS.find(cmd);
  if (it != COMMAND_PATHS.end()) {
    return it->second;
  }

  return "";
}

static ShellResult do_fork_exec(const std::string &file, char *const argv[],
                                int timeout_sec = EXEC_SAFE_TIMEOUT_DEFAULT) {
  int stdout_pipe[2];
  int stderr_pipe[2];

  if (::pipe(stdout_pipe) != 0) {
    return {-1, "", "pipe() failed for stdout"};
  }
  if (::pipe(stderr_pipe) != 0) {
    ::close(stdout_pipe[0]);
    ::close(stdout_pipe[1]);
    return {-1, "", "pipe() failed for stderr"};
  }

  std::string resolved = resolve_command(file);

  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(stdout_pipe[0]);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[0]);
    ::close(stderr_pipe[1]);
    return {-1, "", "fork() failed"};
  }

  if (pid == 0) {
    ::close(stdout_pipe[0]);
    ::close(stderr_pipe[0]);
    ::dup2(stdout_pipe[1], STDOUT_FILENO);
    ::dup2(stderr_pipe[1], STDERR_FILENO);
    ::close(stdout_pipe[1]);
    ::close(stderr_pipe[1]);

    ::execv(resolved.c_str(), argv);
    ::_exit(127);
  }

  ::close(stdout_pipe[1]);
  ::close(stderr_pipe[1]);

  std::string stdout_out;
  std::string stderr_out;
  bool timed_out = false;
  drain_two_pipes(stdout_pipe[0], stderr_pipe[0],
                  timeout_sec > 0 ? timeout_sec * 1000 : -1, &stdout_out,
                  &stderr_out, &timed_out);

  ::close(stdout_pipe[0]);
  ::close(stderr_pipe[0]);

  int status = 0;

  if (!timed_out) {
    // Drain finished (both pipes EOF).  The child should be exiting now, but
    // it may have closed its fds and kept running; never wait unbounded when
    // the caller asked for a timeout.
    if (timeout_sec <= 0) {
      ::waitpid(pid, &status, 0);
    } else {
      const int poll_ms = 200;
      int waited = 0;
      while (waited < timeout_sec * 1000) {
        const pid_t ret = ::waitpid(pid, &status, WNOHANG);
        if (ret != 0)
          break;
        usleep(poll_ms * 1000);
        waited += poll_ms;
      }
      if (waited >= timeout_sec * 1000)
        timed_out = true;
    }
  }

  if (timed_out) {
    // Timeout: kill the child process.  A child stuck in an uninterruptible
    // filesystem syscall (BeeGFS) ignores SIGKILL; the bounded reap below
    // ensures the caller is never blocked forever by it.
    std::string pid_str = std::to_string(pid);
    exec_safe("kill", {"kill", "-15", pid_str}); // graceful stop
    usleep(100000);                              // 100ms grace period
    if (::waitpid(pid, &status, WNOHANG) == 0) {
      exec_safe("kill", {"kill", "-9", pid_str}); // force kill
      bool reaped = false;
      for (int i = 0; i < 50; ++i) { // 5s grace for the kernel to release it
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r != 0) {
          reaped = true;
          break;
        }
        usleep(100000);
      }
      if (!reaped) {
        get_logger()->critical(
            "exec_safe: child {} unkillable (D state), left to init", pid);
      }
    }

    std::string cmd_str = file;
    for (int i = 1; argv[i]; i++) {
      cmd_str += " ";
      cmd_str += argv[i];
    }
    stderr_out += "\n[TIMEOUT] command killed after " +
                  std::to_string(timeout_sec) + "s: " + cmd_str;
    get_logger()->error("exec_safe TIMEOUT after {}s: {}", timeout_sec,
                        cmd_str);
  }

  int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  if (timed_out) {
    exit_code = -2; // Special code for timeout
  }

  return {exit_code, stdout_out, stderr_out, timed_out};
}

ShellResult exec_safe(const std::vector<std::string> &args) {
  if (args.empty()) {
    return {-1, "", "empty argument list"};
  }
  return exec_safe(args[0], args);
}

ShellResult exec_safe(const std::string &file,
                      const std::vector<std::string> &args) {
  return exec_safe(file, args, EXEC_SAFE_TIMEOUT_DEFAULT);
}

ShellResult exec_safe(const std::string &file,
                      const std::vector<std::string> &args, int timeout_sec) {
  if (file.empty()) {
    return {-1, "", "empty command file"};
  }

  // chgrp is intentionally NOT whitelisted: am never changes the group of the
  // AI home / project directory or any upper directory (2026-12-17 user
  // directive + root.md §2 设计原则).  Keeping it callable would let future
  // code reintroduce the forbidden chgrp path.
  static const std::set<std::string> ALLOWED_COMMANDS = {
      "mount",   "umount",     "chmod",    "chown",      "useradd",
      "userdel", "groupadd",   "groupdel", "usermod",    "passwd",
      "gpasswd", "ssh-keygen", "mkdir",    "cp",         "mv",
      "getent",  "findmnt",    "which",    "ssh",        "pkill",
      "ps",      "su",         "crontab",  "kill",       "getfacl",
      "setfacl", "systemctl",  "loginctl", "systemd-run"};
  std::string cmd_name = fs::path(file).filename().string();
  if (ALLOWED_COMMANDS.find(cmd_name) == ALLOWED_COMMANDS.end()) {
    return {-1, "", "command not in allowed list: " + cmd_name};
  }

  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (auto &a : args) {
    argv.push_back(const_cast<char *>(a.c_str()));
  }
  argv.push_back(nullptr);

  return do_fork_exec(file, argv.data(), timeout_sec);
}

bool validate_username(const std::string &username) {
  if (username.empty() || username.size() > 32)
    return false;
  if (username[0] >= '0' && username[0] <= '9')
    return false;
  for (char c : username) {
    if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_' &&
        c != '-')
      return false;
  }
  return true;
}

bool validate_ssh_public_key(const std::string &key) {
  if (key.empty() || key.size() > 8192)
    return false;
  if (key.find('\'') != std::string::npos)
    return false;
  if (key.find('\n') != std::string::npos)
    return false;
  if (key.find('\r') != std::string::npos)
    return false;

  static const std::vector<std::string> valid_prefixes = {
      "ssh-ed25519 ",
      "ssh-rsa ",
      "ecdsa-sha2-nistp256 ",
      "ecdsa-sha2-nistp384 ",
      "ecdsa-sha2-nistp521 ",
      "sk-ssh-ed25519@openssh.com ",
      "sk-ecdsa-sha2-nistp256@openssh.com "};
  bool has_valid_prefix = false;
  for (const auto &p : valid_prefixes) {
    if (key.size() > p.size() && key.compare(0, p.size(), p) == 0) {
      has_valid_prefix = true;
      break;
    }
  }
  if (!has_valid_prefix)
    return false;

  std::regex re("^[a-zA-Z0-9+/=@._-]+(\\s+.+)?$");
  return std::regex_match(key, re);
}

bool validate_key_type(const std::string &key_type) {
  return key_type == "ed25519" || key_type == "rsa" || key_type == "ecdsa";
}

bool is_root() { return geteuid() == 0; }

bool command_exists(const std::string &cmd) {
  auto result = exec_safe("which", {"which", cmd});
  return result.exit_code == 0;
}

std::string get_current_username() {
  auto *pw = getpwuid(geteuid());
  return pw ? pw->pw_name : "";
}

std::string get_home_dir(const std::string &username) {
  auto *pw = getpwnam(username.c_str());
  return pw ? pw->pw_dir : "";
}

std::string get_effective_username() {
  uid_t login_uid = get_login_uid();
  if (login_uid != 0) {
    auto *pw = getpwuid(login_uid);
    if (pw && pw->pw_name)
      return pw->pw_name;
  }
  return get_current_username();
}

std::string get_effective_home() {
  // 【2026-08-31 issue 修复】sudo 提升场景（am wrapper →
  // sudo --preserve-env=HOME → ai-mirror-bin）：sudoers 默认 env_reset 会把
  // HOME 重置为目标用户（root）的 home，--preserve-env=HOME 未配 env_keep
  // 时不放行 → $HOME=/root → 配置/路径解析全部落到 /root（实测报
  // "Config file not owned by expected user (uid 0 != 1000),
  // rejecting: /root/.ai-mirror.toml"）。故**优先用 SUDO_UID 解析的真实
  // 调用者 home**（环境无关，不依赖 sudoers env 策略），再回退 $HOME。
  uid_t login_uid = get_login_uid();
  if (login_uid != 0) {
    auto *pw = getpwuid(login_uid);
    if (pw && pw->pw_dir && pw->pw_dir[0] == '/' && pw->pw_dir[1] != '\0')
      return pw->pw_dir;
  }
  if (const char *env_home = std::getenv("HOME")) {
    if (env_home[0] == '/' && env_home[1] != '\0')
      return env_home;
  }
  std::string username = get_effective_username();
  if (!username.empty()) {
    std::string home = get_home_dir(username);
    if (!home.empty())
      return home;
  }
  return get_home_dir(get_current_username());
}

bool validate_path_no_shell_metachars(const std::string &path) {
  if (path.find('\0') != std::string::npos) {
    return false;
  }
  static const std::string dangerous = ";`$(){}[]|&<>!\n\r";
  return path.find_first_of(dangerous) == std::string::npos;
}

std::string shell_escape(const std::string &s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out += c;
    }
  }
  out += "'";
  return out;
}

uid_t get_login_uid() {
  const char *sudo_uid_env = std::getenv("SUDO_UID");
  if (sudo_uid_env && sudo_uid_env[0] != '\0') {
    try {
      uid_t uid = std::stoul(sudo_uid_env);
      if (uid != 0)
        return uid;
    } catch (...) {
    }
  }

  std::ifstream ifs("/proc/self/loginuid");
  if (ifs) {
    uid_t uid = 0;
    ifs >> uid;
    if (uid != (uid_t)-1 && uid != 0) {
      return uid;
    }
  }
  return 0;
}

// Check if login_uid has write access to a path by examining stat permissions.
// We cannot use seteuid()+access() because when real UID is root, access()
// still uses root's DAC_OVERRIDE capability regardless of effective UID.
// Instead, we manually check owner/group/other permission bits.
static bool has_write_access(const fs::path &p, uid_t login_uid) {
  struct stat st;
  if (stat(p.c_str(), &st) != 0)
    return false;

  // 1. Owner check
  if (st.st_uid == login_uid) {
    return (st.st_mode & S_IWUSR) != 0;
  }

  // 2. Group check - get all groups for login_uid
  struct passwd *pw = getpwuid(login_uid);
  if (pw) {
    // Check primary group
    if (st.st_gid == pw->pw_gid) {
      return (st.st_mode & S_IWGRP) != 0;
    }

    // Check supplementary groups
    int ngroups = 0;
    getgrouplist(pw->pw_name, pw->pw_gid, nullptr, &ngroups);
    if (ngroups > 0) {
      std::vector<gid_t> groups(ngroups);
      if (getgrouplist(pw->pw_name, pw->pw_gid, groups.data(), &ngroups) >= 0) {
        for (int i = 0; i < ngroups; i++) {
          if (st.st_gid == groups[i]) {
            return (st.st_mode & S_IWGRP) != 0;
          }
        }
      }
    }
  }

  // 3. Other check
  return (st.st_mode & S_IWOTH) != 0;
}

// Check if a path is an ai-user home managed by the login user.
// Looks for .am_status file in the path (or its parents) and verifies
// main_user.
static bool is_managed_ai_user_home(const fs::path &p, uid_t login_uid) {
  // Check path itself and each parent for .am_status
  fs::path check = p;
  for (int i = 0; i < 10 && !check.empty() && check != "/"; ++i) {
    fs::path state_file = check / ".am_status";
    std::ifstream ifs(state_file);
    if (ifs.is_open()) {
      try {
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        // Simple JSON parse for main_user field
        auto pos = content.find("\"main_user\"");
        if (pos != std::string::npos) {
          auto val_start = content.find('"', pos + 12);
          if (val_start != std::string::npos) {
            auto val_end = content.find('"', val_start + 1);
            if (val_end != std::string::npos) {
              std::string main_user =
                  content.substr(val_start + 1, val_end - val_start - 1);
              struct passwd *pw = getpwuid(login_uid);
              if (pw && main_user == pw->pw_name) {
                return true;
              }
            }
          }
        }
      } catch (...) {
      }
      // Found .am_status but not ours — stop searching
      break;
    }
    check = check.parent_path();
  }
  return false;
}

// Helper: check if a path is under any allowed_base
static bool is_under_allowed_bases(const fs::path &p,
                                   const std::vector<fs::path> &allowed_bases) {
  if (allowed_bases.empty())
    return false;
  std::string s = p.string();
  for (const auto &base : allowed_bases) {
    std::string base_str = base.string();
    if (base_str.empty())
      continue;
    // Ensure trailing slash comparison is correct
    if (s == base_str)
      return true;
    if (s.length() > base_str.length() && s[base_str.length()] == '/' &&
        s.substr(0, base_str.length()) == base_str)
      return true;
  }
  return false;
}

bool is_path_allowed(const fs::path &p, const std::string &main_user,
                     const std::vector<fs::path> &allowed_bases,
                     std::string *deny_reason) {
  if (p.empty()) {
    if (deny_reason)
      *deny_reason = "path is empty";
    return false;
  }

  // Reject ".." traversal (security: prevent directory escape)
  for (const auto &part : p) {
    if (part == "..") {
      if (deny_reason)
        *deny_reason = "path contains '..' which is not allowed (directory "
                       "escape attempt)";
      return false;
    }
  }

  // Get the real invoking user's UID (via SUDO_UID or loginuid)
  uid_t login_uid = get_login_uid();
  if (login_uid == 0)
    login_uid = geteuid();
  if (login_uid == 0) {
    // Root user (UID 0) is allowed to manage all paths
    // This is needed for Docker testing environments where tests run as root
    // SECURITY: Production environments should NOT run as root
    utils::get_logger()->debug("Root user (UID 0) operating on path: {}",
                               p.string());
    return true; // Skip all security checks for root
  }

  std::error_code ec;

  // Try canonical resolution for existing paths
  fs::path canon = fs::canonical(p, ec);
  if (!ec) {
    // Path exists: check if owned by login_uid OR user has write access
    struct stat st;
    if (stat(canon.c_str(), &st) != 0) {
      if (deny_reason)
        *deny_reason = "cannot stat path '" + canon.string() +
                       "': " + safe_strerror(errno);
      return false;
    }

    // 1. Owner check: path owned by login_uid -> allow
    if (st.st_uid == login_uid) {
      return security::validate_path_allowed(canon);
    }

    // 2. Managed ai-user home check: path is under an ai-user managed by login
    // user
    if (is_managed_ai_user_home(canon, login_uid)) {
      return security::validate_path_allowed(canon);
    }

    // 3. Permission check: user has write access via group/other
    if (has_write_access(canon, login_uid)) {
      return security::validate_path_allowed(canon);
    }

    // 4. Allowed bases: path under configured extra base paths (e.g. BeeGFS)
    //    Still requires ownership/permission on some parent, but skips
    //    SYSTEM_DIRS (allowed_bases may be under /scratch etc. which are still
    //    in SYSTEM_DIRS)
    if (is_under_allowed_bases(canon, allowed_bases)) {
      // Check parent chain for ownership or write access
      fs::path check = canon;
      while (!check.empty() && check != "/") {
        struct stat pst;
        if (stat(check.c_str(), &pst) == 0) {
          if (pst.st_uid == login_uid || has_write_access(check, login_uid)) {
            return security::validate_path_allowed_skip_system_dirs(canon);
          }
        }
        check = check.parent_path();
      }
    }

    // Path exists but no access - check parent chain for ownership
    fs::path parent = canon.parent_path();
    int max_depth = 32;
    while (!parent.empty() && parent != "/" && --max_depth > 0) {
      if (stat(parent.c_str(), &st) == 0) {
        if (st.st_uid == login_uid) {
          return security::validate_path_allowed(parent);
        }
        if (is_managed_ai_user_home(parent, login_uid)) {
          return security::validate_path_allowed(parent);
        }
        // Also check if user has write access to parent
        if (has_write_access(parent, login_uid)) {
          return security::validate_path_allowed(parent);
        }
      }
      parent = parent.parent_path();
    }

    // Path not owned by user and no access via permissions
    if (deny_reason) {
      if (!security::validate_path_allowed(canon)) {
        auto dir = security::matched_system_dir(canon);
        *deny_reason = "path resolves under protected system directory '" +
                       (dir ? *dir : canon.string()) + "'";
      } else {
        struct passwd *pw = getpwuid(st.st_uid);
        std::string owner = pw ? pw->pw_name : std::to_string(st.st_uid);
        *deny_reason =
            "'" + canon.string() + "' is owned by '" + owner + "' and user '" +
            main_user +
            "' has no write access (and is not under an allowed base)";
      }
    }
    return false;
  }

  // Path doesn't exist: check parent permissions
  fs::path parent = p.parent_path();
  if (parent.empty()) {
    if (deny_reason)
      *deny_reason = "path has no parent directory";
    return false;
  }

  fs::path canon_parent = fs::canonical(parent, ec);
  if (ec) {
    if (deny_reason)
      *deny_reason = "parent directory '" + parent.string() +
                     "' cannot be resolved (does it exist?)";
    return false; // Parent doesn't exist or can't resolve
  }

  struct stat st;
  if (stat(canon_parent.c_str(), &st) != 0) {
    if (deny_reason)
      *deny_reason = "cannot stat parent directory '" + canon_parent.string() +
                     "': " + safe_strerror(errno);
    return false;
  }

  // 1. Parent owned by login_uid -> allow creating new path
  if (st.st_uid == login_uid) {
    return security::validate_path_allowed(canon_parent);
  }

  // 2. Parent is managed ai-user home -> allow
  if (is_managed_ai_user_home(canon_parent, login_uid)) {
    return security::validate_path_allowed(canon_parent);
  }

  // 3. User has write access to parent via group/other -> allow
  if (has_write_access(canon_parent, login_uid)) {
    return security::validate_path_allowed(canon_parent);
  }

  // 4. Allowed bases: parent under configured extra base paths
  //    Skips SYSTEM_DIRS check (allowed_bases may be under /scratch etc.)
  if (is_under_allowed_bases(canon_parent, allowed_bases)) {
    // Check parent chain for ownership or write access
    fs::path check = canon_parent;
    while (!check.empty() && check != "/") {
      struct stat pst;
      if (stat(check.c_str(), &pst) == 0) {
        if (pst.st_uid == login_uid || has_write_access(check, login_uid)) {
          return security::validate_path_allowed_skip_system_dirs(canon_parent);
        }
      }
      check = check.parent_path();
    }
  }

  // Parent not owned by user and no write access
  if (deny_reason) {
    if (!security::validate_path_allowed(canon_parent)) {
      auto dir = security::matched_system_dir(canon_parent);
      *deny_reason = "path resolves under protected system directory '" +
                     (dir ? *dir : canon_parent.string()) + "'";
    } else {
      struct passwd *pw = getpwuid(st.st_uid);
      std::string owner = pw ? pw->pw_name : std::to_string(st.st_uid);
      *deny_reason = "'" + canon_parent.string() + "' is owned by '" + owner +
                     "' and not writable by user '" + main_user +
                     "' (cannot create new project there)";
    }
  }
  return false;
}

bool is_path_allowed_parent(const fs::path &p, const std::string &main_user,
                            const std::vector<fs::path> &allowed_bases) {
  fs::path parent = p.parent_path();
  if (parent.empty())
    return false;
  return is_path_allowed(parent, main_user, allowed_bases);
}

// Variant of is_path_allowed that skips SYSTEM_DIRS blacklist.
// Touch command uses this: it only needs ownership validation,
// allowing paths under /opt etc. as long as the path is owned by main_user.
bool is_path_allowed_no_system_check(
    const fs::path &p, [[maybe_unused]] const std::string &main_user,
    const std::vector<fs::path> & /*allowed_bases*/) {
  if (p.empty())
    return false;

  for (const auto &part : p) {
    if (part == "..")
      return false;
  }

  uid_t login_uid = get_login_uid();
  if (login_uid == 0)
    login_uid = geteuid();
  if (login_uid == 0) {
    utils::get_logger()->warn(
        "Cannot determine real user UID for path validation");
    return false;
  }

  std::error_code ec;
  fs::path canon = fs::canonical(p, ec);
  if (!ec) {
    // Path exists: check ownership
    struct stat st;
    if (stat(canon.c_str(), &st) != 0)
      return false;

    if (st.st_uid == login_uid)
      return true;
    if (is_managed_ai_user_home(canon, login_uid))
      return true;
    if (has_write_access(canon, login_uid))
      return true;

    // Check parent chain for ownership
    fs::path parent = canon.parent_path();
    int max_depth = 32;
    while (!parent.empty() && parent != "/" && --max_depth > 0) {
      if (stat(parent.c_str(), &st) == 0) {
        if (st.st_uid == login_uid)
          return true;
        if (is_managed_ai_user_home(parent, login_uid))
          return true;
        if (has_write_access(parent, login_uid))
          return true;
      }
      parent = parent.parent_path();
    }
    return false;
  }

  // Path doesn't exist: check parent
  fs::path parent = p.parent_path();
  if (parent.empty())
    return false;

  fs::path canon_parent = fs::canonical(parent, ec);
  if (ec)
    return false;

  struct stat st;
  if (stat(canon_parent.c_str(), &st) != 0)
    return false;

  if (st.st_uid == login_uid)
    return true;
  if (is_managed_ai_user_home(canon_parent, login_uid))
    return true;
  if (has_write_access(canon_parent, login_uid))
    return true;

  // Check parent chain
  fs::path check = canon_parent;
  int max_depth = 32;
  while (!check.empty() && check != "/" && --max_depth > 0) {
    struct stat pst;
    if (stat(check.c_str(), &pst) == 0) {
      if (pst.st_uid == login_uid)
        return true;
      if (has_write_access(check, login_uid))
        return true;
    }
    check = check.parent_path();
  }

  return false;
}

bool is_group_member(const std::string &group_name) {
  if (group_name.empty())
    return false;

  // Get the group entry
  struct group *gr = getgrnam(group_name.c_str());
  if (!gr) {
    // Group doesn't exist
    return false;
  }
  gid_t target_gid = gr->gr_gid;

  // Fast path (am cd hot path): without sudo/setuid the process' own groups
  // ARE the invoking user's groups, so compare against getegid()/getgroups()
  // and skip the getpwuid()+getgrouplist() NSS lookups (measured ~3ms per
  // call on this host, mostly nscd/userdb socket attempts).  Never take this
  // path as root: sudo sets real and effective uid to 0, so the process
  // groups are root's and the invoking user must come from SUDO_UID.
  const char *sudo_uid_env = std::getenv("SUDO_UID");
  const bool under_sudo = sudo_uid_env != nullptr && sudo_uid_env[0] != '\0' &&
                          std::strtoul(sudo_uid_env, nullptr, 10) != 0;
  const uid_t euid = geteuid();
  if (!under_sudo && euid != 0 && getuid() == euid) {
    if (getegid() == target_gid) {
      return true;
    }
    const int count = getgroups(0, nullptr);
    if (count <= 0) {
      return false;
    }
    std::vector<gid_t> groups(static_cast<std::size_t>(count));
    const int got = getgroups(count, groups.data());
    if (got < 0) {
      return false;
    }
    for (int i = 0; i < got; ++i) {
      if (groups[static_cast<std::size_t>(i)] == target_gid) {
        return true;
      }
    }
    return false;
  }

  // Use get_login_uid() to get the real user (via SUDO_UID or
  // /proc/self/loginuid), falling back to geteuid() for non-sudo scenarios.
  // This ensures we check the invoking user's groups, not root's groups.
  uid_t real_uid = get_login_uid();
  if (real_uid == 0)
    real_uid = geteuid();

  struct passwd *pw = getpwuid(real_uid);
  if (!pw)
    return false;

  // Check primary group
  if (pw->pw_gid == target_gid) {
    return true;
  }

  // Check all groups for the real user using getgrouplist()
  // (not getgroups() which checks the current process's groups, i.e. root's)
  int ngroups = 0;
  getgrouplist(pw->pw_name, pw->pw_gid, nullptr, &ngroups);
  if (ngroups <= 0) {
    return false;
  }

  std::vector<gid_t> groups(ngroups);
  if (getgrouplist(pw->pw_name, pw->pw_gid, groups.data(), &ngroups) < 0) {
    return false;
  }

  for (gid_t g : groups) {
    if (g == target_gid) {
      return true;
    }
  }

  return false;
}
// Reconcile AI user's supplementary groups against the configured groups
// from .ai-mirror.toml's [ai-user] groups field.
// See shell.hpp for full design documentation.
int reconcile_ai_user_groups(
    const std::string &ai_user, const std::string &main_user,
    const std::vector<std::string> &configured_groups) {
  auto logger = get_logger();
  int changes = 0;

  // Resolve AI user (needed for primary group)
  struct passwd *ai_pw = getpwnam(ai_user.c_str());
  if (!ai_pw) {
    logger->error("reconcile_ai_user_groups: cannot resolve AI user '{}'",
                  ai_user);
    return -1;
  }

  // ── Helper: get all group names for a user ──────────────────────────
  auto get_group_names = [](const std::string &username,
                            gid_t primary_gid) -> std::set<std::string> {
    std::set<std::string> names;

    // Include primary group
    struct group *primary_gr = getgrgid(primary_gid);
    if (primary_gr) {
      names.insert(primary_gr->gr_name);
    }

    // Get supplementary groups from system database
    struct passwd *pw = getpwnam(username.c_str());
    if (!pw)
      return names;

    int ngroups = 0;
    getgrouplist(username.c_str(), pw->pw_gid, nullptr, &ngroups);
    if (ngroups <= 0)
      return names;

    std::vector<gid_t> groups(ngroups);
    if (getgrouplist(username.c_str(), pw->pw_gid, groups.data(), &ngroups) < 0)
      return names;

    for (int i = 0; i < ngroups; i++) {
      struct group *gr = getgrgid(groups[i]);
      if (gr) {
        names.insert(gr->gr_name);
      }
    }

    return names;
  };

  // ── Get AI user's current groups ────────────────────────────────────
  std::set<std::string> ai_groups = get_group_names(ai_user, ai_pw->pw_gid);

  // Get AI user's primary group name (never remove this)
  std::string ai_primary_group;
  struct group *ai_primary_gr = getgrgid(ai_pw->pw_gid);
  if (ai_primary_gr) {
    ai_primary_group = ai_primary_gr->gr_name;
  }

  // ── Compute target groups ───────────────────────────────────────────
  // Target = configured_groups from .ai-mirror.toml plus the main user's
  // group (needed for file access), minus 'ai-mirror' (security block).
  //
  // The .ai-mirror.toml is the SOLE AUTHORITY.  We do NOT use the main
  // user's system group membership because:
  //   - The main user may have been added to AI-user-specific groups
  //     (e.g. imaxx_*) by legacy am create flow
  //   - The config explicitly lists what groups AI users should have
  std::set<std::string> target_groups;

  // Add main user's primary group (e.g. "maxx") — needed for file access
  // so main user can enter AI user's home directory
  struct passwd *main_pw = getpwnam(main_user.c_str());
  if (main_pw) {
    struct group *main_gr = getgrgid(main_pw->pw_gid);
    if (main_gr) {
      target_groups.insert(main_gr->gr_name);
    }
  }

  // Add configured groups (from .ai-mirror.toml [ai-user] groups).
  // Security rules preserved from the previous inline loop:
  //   1. ai-mirror group is always rejected.
  //   2. The group must exist on the system.
  //   3. The main user must already be a member (no privilege escalation).
  for (const auto &g : configured_groups) {
    if (g == "ai-mirror") {
      logger->warn("Config contains 'ai-mirror' in ai-user.groups — "
                   "SECURITY BLOCKED, will not add");
      continue;
    }
    struct group *grp = getgrnam(g.c_str());
    if (grp == nullptr) {
      logger->warn("Reconcile: group '{}' does not exist; skipped", g);
      continue;
    }
    bool main_in_group = false;
    if (main_pw != nullptr) {
      if (main_pw->pw_gid == grp->gr_gid) {
        main_in_group = true;
      } else {
        int ngroups = 0;
        getgrouplist(main_user.c_str(), main_pw->pw_gid, nullptr, &ngroups);
        if (ngroups > 0) {
          std::vector<gid_t> groups(ngroups);
          if (getgrouplist(main_user.c_str(), main_pw->pw_gid, groups.data(),
                           &ngroups) >= 0) {
            for (int i = 0; i < ngroups; ++i) {
              if (groups[i] == grp->gr_gid) {
                main_in_group = true;
                break;
              }
            }
          }
        }
      }
    }
    if (!main_in_group) {
      logger->warn("Reconcile: refusing group '{}' (main user '{}' is not a "
                   "member)",
                   g, main_user);
      continue;
    }
    target_groups.insert(g);
  }

  // ── Compute delta ───────────────────────────────────────────────────
  // Groups to add: target - current
  std::vector<std::string> to_add;
  for (const auto &g : target_groups) {
    if (ai_groups.find(g) == ai_groups.end()) {
      to_add.push_back(g);
    }
  }

  // Groups to remove: current - target - ai_primary_group
  std::vector<std::string> to_remove;
  for (const auto &g : ai_groups) {
    if (g == ai_primary_group)
      continue; // Never remove AI user's own primary group
    if (target_groups.find(g) == target_groups.end()) {
      to_remove.push_back(g);
    }
  }

  // ── Apply additions ─────────────────────────────────────────────────
  for (const auto &g : to_add) {
    auto result = exec_safe({"usermod", "-aG", g, ai_user});
    if (result.exit_code == 0) {
      logger->info("Reconciled: added '{}' to group '{}'", ai_user, g);
      changes++;
    } else {
      // [log-review] warn:降级自error——usermod 失败不影响系统正常运行，
      // 组修复将在下一次 am update 时重试
      logger->warn("Reconciled: failed to add '{}' to group '{}': {}", ai_user,
                   g, result.stderr_output);
    }
  }

  // ── Apply removals ──────────────────────────────────────────────────
  for (const auto &g : to_remove) {
    auto result = exec_safe({"gpasswd", "-d", ai_user, g});
    if (result.exit_code == 0) {
      logger->info("Reconciled: removed '{}' from group '{}'", ai_user, g);
      changes++;
    } else {
      // [log-review] warn:降级自error——gpasswd 失败不影响系统正常运行，
      // 组修复将在下一次 am update 时重试
      logger->warn("Reconciled: failed to remove '{}' from group '{}': {}",
                   ai_user, g, result.stderr_output);
    }
  }

  if (changes > 0) {
    logger->info("Reconciled groups for '{}': {} changes", ai_user, changes);
  }

  return changes;
}

} // namespace ai_mirror::utils

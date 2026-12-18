// am_wrapper.cpp - am wrapper binary
// Detects if running as non-root, auto-elevates via sudo to ai-mirror-bin
//
// Architecture:
//   - /usr/local/bin/am: wrapper (this file)
//   - /usr/local/bin/ai-mirror-bin: actual implementation
//   - sudoers allows ai-mirror group to run specific ai-mirror-bin subcommands
//
// Commands requiring sudo (user/mount/chown operations):
//   create, update, rm, force-destroy, mkdir, touch, cp, mv, auto-fix-all,
//   frz, bg
//
// Commands NOT requiring sudo (read-only or ssh-based):
//   cd, list, health, config, status, init
//
// User calls: am <command> [args]
// Wrapper detects command needs sudo + non-root → exec sudo ai-mirror-bin
// <command> Wrapper detects command doesn't need sudo OR already root → exec
// ai-mirror-bin

#include "ai_mirror/cli/wrapper_bin_path.hpp"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <grp.h>
#include <iostream>
#include <pwd.h>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

// 固定安装路径：sudoers 只放行这一条路径，特权分支必须用它。
// 测试可通过 -DAM_REAL_BIN="..." 覆盖（仅编译期，不引入运行时可注入路径）。
#ifndef AM_REAL_BIN
#define AM_REAL_BIN "/usr/local/bin/ai-mirror-bin"
#endif
static const char *REAL_BIN = AM_REAL_BIN;

// wrapper 自身路径（/proc/self/exe 指向真实文件，软链已被内核解析）。
static std::filesystem::path self_path() {
  std::error_code ec;
  auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec) {
    return {};
  }
  return p;
}

// Commands that need sudo (user management, mount, chown)
// Note: 'cd' runs unprivileged — it only reads the local project index,
// /home state files and execs ssh; running as root would add a password
// prompt whenever sudoers drifts and cannot help (it must never stat target
// mounts).  See cmd_cd in src/cli/commands.cpp.
static bool needs_sudo(const std::string &cmd) {
  static const char *sudo_cmds[] = {
      "create", "update", "rm",           "force-destroy", "mkdir", "touch",
      "cp",     "mv",     "auto-fix-all", "frz",           nullptr,
  };
  for (int i = 0; sudo_cmds[i]; i++) {
    if (cmd == sudo_cmds[i])
      return true;
  }
  return false;
}

// Check if user is in ai-mirror group (from system database, not process
// groups).  The wrapper is never setuid, so for a non-root caller the
// process groups are already the caller's groups: compare getegid()/
// getgroups() and skip getpwuid()+getgrouplist() NSS work (measured ~0.5ms
// per am invocation).  Root keeps the passwd-based check to preserve the
// previous behaviour.
static bool is_ai_mirror_group_member() {
  uid_t uid = getuid();

  // Get ai-mirror group GID
  struct group *gr = getgrnam("ai-mirror");
  if (!gr)
    return false;
  gid_t target_gid = gr->gr_gid;

  if (uid != 0 && getuid() == geteuid()) {
    if (getegid() == target_gid)
      return true;
    int count = getgroups(0, nullptr);
    if (count <= 0)
      return false;
    std::vector<gid_t> groups(static_cast<std::size_t>(count));
    int got = getgroups(count, groups.data());
    if (got < 0)
      return false;
    for (int i = 0; i < got; i++) {
      if (groups[i] == target_gid)
        return true;
    }
    return false;
  }

  // Get username from UID
  struct passwd *pw = getpwuid(uid);
  if (!pw)
    return false;

  // Check primary group
  if (pw->pw_gid == target_gid)
    return true;

  // Get all groups for this user from system database
  int ngroups = 0;
  getgrouplist(pw->pw_name, pw->pw_gid, nullptr, &ngroups);
  if (ngroups <= 0)
    return false;

  // Use vector instead of raw new/delete (Rule 1: prefer unique_ptr/vector)
  std::vector<gid_t> groups(ngroups);
  if (getgrouplist(pw->pw_name, pw->pw_gid, groups.data(), &ngroups) < 0) {
    return false;
  }

  for (int i = 0; i < ngroups; i++) {
    if (groups[i] == target_gid) {
      return true;
    }
  }

  return false;
}

int main(int argc, char **argv) {
  // 实现二进制解析：优先 wrapper 同目录（安装/升级窗口内不依赖固定路径）。
  // 缺失时静默退出（退出码 3）：本 wrapper 由登录 shell 的
  // `eval "$(am init bash)"` 调用，缺依赖时写 stderr 会污染调用方日志
  // （issue 1f953ce5 的 crontab 包装日志噪声）。
  const std::string real_bin =
      ai_mirror::cli::resolve_real_bin(self_path(), REAL_BIN);
  if (real_bin.empty()) {
    return 3;
  }

  // Gate: only ai-mirror group members may use the `am` CLI.
  // Main users (maxx) are in ai-mirror group.  AI users (imaxx_xxx) are not.
  // Exception: `init` is used in `.bashrc` (eval "$(am init bash)") and
  // must work for all users — it only outputs shell configuration.
  // 组校验失败静默退出（退出码 4）：用户 2026-12-17 指令「权限不满足时不打印
  // 提示信息」，且非成员账号的登录 shell 会无条件加载该 hook。
  std::string first_arg = (argc > 1) ? argv[1] : "";
  if (first_arg != "init") {
    if (!is_ai_mirror_group_member()) {
      return 4;
    }
  }

  // Extract subcommand (skip -v/--verbose flags)
  std::string subcmd;
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "-v" || arg == "--verbose")
      continue;
    if (arg.substr(0, 1) == "-")
      continue;
    subcmd = arg;
    break;
  }

  bool want_sudo = needs_sudo(subcmd);
  bool is_root = (getuid() == 0);

  // Build argv for real binary
  std::vector<char *> new_argv;

  if (want_sudo && !is_root) {
    // Non-root + needs sudo: check group membership
    if (!is_ai_mirror_group_member()) {
      return 4;
    }
    // Set SUDO_UID before exec sudo, since --preserve-env=HOME prevents
    // sudo from setting SUDO_UID automatically
    // Avoid temporary object UB: store string in persistent variable
    std::string sudo_uid_str = std::to_string(getuid());
    setenv("SUDO_UID", sudo_uid_str.c_str(), 1);
    new_argv.push_back(const_cast<char *>("sudo"));
    new_argv.push_back(const_cast<char *>("--preserve-env=HOME"));
    // sudoers 只对固定路径放行 NOPASSWD，特权分支必须用 REAL_BIN。
    new_argv.push_back(const_cast<char *>(REAL_BIN));
    for (int i = 1; i < argc; i++) {
      new_argv.push_back(argv[i]);
    }
    new_argv.push_back(nullptr);
    execvp("sudo", new_argv.data());
    std::cerr << "error: execvp(sudo) failed: " << strerror(errno) << std::endl;
    return 1;
  }

  // Root or no-sudo command: directly exec the resolved implementation binary
  new_argv.push_back(const_cast<char *>(real_bin.c_str()));
  for (int i = 1; i < argc; i++) {
    new_argv.push_back(argv[i]);
  }
  new_argv.push_back(nullptr);
  execv(real_bin.c_str(), new_argv.data());
  std::cerr << "error: execv failed: " << strerror(errno) << std::endl;
  return 1;
}

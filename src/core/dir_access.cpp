// DESIGN BACKGROUND
// do_configure 曾在 am create / am update 时向上遍历项目路径，把项目之上
// 每一层目录 chgrp 到主用户主组并补 g+x。项目放在主用户 home 之外（如
// /home/ai-workspace/<project>）时，这会把 /home、/home/ai-workspace 等
// 系统/共享目录纳入修改范围，日志刷出 "Refusing chgrp ... outside main-user
// home boundary"，且一旦越界成功就是破坏性变更。
//
// DESIGN RATIONALE
// 1. 上层目录属主/权限属运维与主用户职责，am 只校验前提、不修改。
// 2. 前提 = 主用户能遍历到项目目录（每层 x）且在项目目录内创建子项（w+x）。
// 3. 权限判定按 POSIX owner/group/other 位与主用户补充组计算；进程以 root
//    运行，不能直接用 access()（root 的 DAC_OVERRIDE 恒为真）。
// 4. 判定失败即 fail-closed：调用方打印原因并退出，不做任何 chgrp/chmod。
//
// EVIDENCE
// 2026-12-17 cumpute-server-98-6 用户执行 `am update check-am`（项目位于
// /home/ai-workspace/agent-project-workflow/check-am，主用户 home 为
// /home/maxx）时，向上遍历触碰 /home/ai-workspace、/home 并输出
// "Refusing chgrp ... outside main-user home boundary" 错误。

#include "ai_mirror/core/dir_access.hpp"

#include <cerrno>
#include <cstring>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace ai_mirror::core {
namespace {

struct UserCreds {
  std::string name;
  uid_t uid{0};
  gid_t gid{0};
  std::vector<gid_t> groups;
};

/// 解析主用户 UID/GID 与补充组；失败返回 false 并写入原因。
bool resolve_creds(const std::string &main_user, UserCreds *creds,
                   std::string *reason) {
  struct passwd *pw = getpwnam(main_user.c_str());
  if (pw == nullptr) {
    *reason = "user '" + main_user + "' is not resolvable";
    return false;
  }
  creds->name = main_user;
  creds->uid = pw->pw_uid;
  creds->gid = pw->pw_gid;
  int ngroups = 0;
  getgrouplist(main_user.c_str(), pw->pw_gid, nullptr, &ngroups);
  if (ngroups > 0) {
    creds->groups.resize(static_cast<std::size_t>(ngroups));
    if (getgrouplist(main_user.c_str(), pw->pw_gid, creds->groups.data(),
                     &ngroups) < 0) {
      *reason = "cannot resolve group list of user '" + main_user + "'";
      return false;
    }
    creds->groups.resize(static_cast<std::size_t>(ngroups));
  } else {
    creds->groups.push_back(pw->pw_gid);
  }
  return true;
}

bool is_group_member(const UserCreds &creds, gid_t gid) {
  if (gid == creds.gid) {
    return true;
  }
  for (gid_t g : creds.groups) {
    if (g == gid) {
      return true;
    }
  }
  return false;
}

/// 返回权限三元组中该用户命中的那一位（rwx 位掩码 0-7）。
mode_t effective_bits(const struct stat &st, const UserCreds &creds) {
  if (st.st_uid == creds.uid) {
    return static_cast<mode_t>((st.st_mode >> 6) & 7);
  }
  if (is_group_member(creds, st.st_gid)) {
    return static_cast<mode_t>((st.st_mode >> 3) & 7);
  }
  return static_cast<mode_t>(st.st_mode & 7);
}

/// 检查目录及全部祖先；require_write 为真时最后一层要求 w+x，否则只要求 x。
bool check_dir_chain(const fs::path &dir, const UserCreds &creds,
                     bool require_write, std::string *reason) {
  if (creds.uid == 0) {
    return true; // root 不受 DAC 限制
  }

  const fs::path abs = fs::absolute(dir).lexically_normal();
  std::vector<fs::path> chain;
  fs::path cur;
  for (const auto &part : abs) {
    cur /= part;
    chain.push_back(cur);
  }
  if (chain.empty()) {
    *reason = "path is empty: " + dir.string();
    return false;
  }

  for (std::size_t i = 0; i < chain.size(); ++i) {
    const fs::path &p = chain[i];
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0) {
      *reason = "cannot stat '" + p.string() + "': " + std::strerror(errno);
      return false;
    }
    if (!S_ISDIR(st.st_mode)) {
      *reason = "'" + p.string() + "' is not a directory";
      return false;
    }
    const bool is_target = (i + 1 == chain.size());
    const mode_t bits = effective_bits(st, creds);
    if (is_target && require_write) {
      if ((bits & 3) != 3) { // w+x
        *reason = "user '" + creds.name + "' lacks write/execute on '" +
                  p.string() + "'";
        return false;
      }
    } else if ((bits & 1) == 0) { // x
      *reason = "user '" + creds.name + "' cannot traverse '" + p.string() +
                "' (no execute)";
      return false;
    }
  }
  return true;
}

} // namespace

bool main_user_can_use_dir(const fs::path &dir, const std::string &main_user,
                           std::string *reason) {
  std::string ignored;
  std::string *out = reason != nullptr ? reason : &ignored;
  UserCreds creds;
  if (!resolve_creds(main_user, &creds, out)) {
    return false;
  }
  return check_dir_chain(dir, creds, /*require_write=*/true, out);
}

bool main_user_can_traverse(const fs::path &dir, const std::string &main_user,
                            std::string *reason) {
  std::string ignored;
  std::string *out = reason != nullptr ? reason : &ignored;
  UserCreds creds;
  if (!resolve_creds(main_user, &creds, out)) {
    return false;
  }
  return check_dir_chain(dir, creds, /*require_write=*/false, out);
}

bool main_user_can_create_under(const fs::path &target,
                                const std::string &main_user,
                                std::string *reason) {
  std::error_code ec;
  fs::path probe = fs::absolute(target).lexically_normal();
  while (!probe.empty() && probe != probe.root_path() &&
         !fs::exists(probe, ec)) {
    ec.clear();
    probe = probe.parent_path();
  }
  ec.clear();
  if (probe.empty() || !fs::exists(probe, ec) || ec) {
    if (reason != nullptr) {
      *reason = "no existing ancestor for '" + target.string() + "'";
    }
    return false;
  }
  return main_user_can_use_dir(probe, main_user, reason);
}

} // namespace ai_mirror::core

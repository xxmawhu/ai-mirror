// DESIGN BACKGROUND (issue 5443fe5f)
// `am cd` 用 `ssh -tt` 进入 AI 用户，pam_systemd 每次都注册 logind 会话。
// 会话关闭后只要 `session-<id>.scope` 的 cgroup 里还有进程，logind 就把会话
// 留在 closing 无限期；AI 用户的 user@<uid>.service 被 /bin/false 锁定，
// 无法用 systemd --user 把长任务移出会话 cgroup。`am bg` 由 root 侧创建
// transient unit，把长任务放进 ai-bg.slice；/bin/false 锁定保持不变。
//
// DESIGN RATIONALE
// - 选 systemd-run 而非修改 sshd/PAM：不改权限模型里的 /bin/false 锁定，
//   也不要求 host 改 logind.conf；transient unit 由 systemd 负责生命周期。
// - 选 `bash -lc` + 单个 argv：保留用户命令的 shell 语义，同时 am 侧不做
//   字符串拼接，避免注入；所有 systemd-run 参数以独立 argv 传递。
// - 校验放在纯函数内：不 stat 项目路径（BeeGFS stale mount 会进入不可中断
//   D 状态），只做字符串/绝对路径校验，便于单测边界。
// - 安全边界：只由主用户经 ai-mirror 组 + sudoers 的裸命令规则调用；调用方
//   必须是项目登记的 main_user（cmd_bg 内校验 ownership）。
//
// EVIDENCE
// - 2026-12-11T08:31Z 本机：17 个会话中 12 个 closing，其中 10 个 scope 仍
//   active、cgroup 内 46 个进程；69 个 abandoned scope 共 431 个进程。
// - 会话 10248926 的 user@10020241.service 为 failed，会话仍 active 2h+，
//   证明 /bin/false 不是会话关闭触发点。
// - 重启 logind 只删状态文件记录：38 个 scope 的记录已消失、进程仍活。

#include "ai_mirror/core/bg_unit.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace ai_mirror::core {
namespace fs = std::filesystem;

namespace {

bool is_unit_safe_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
}

bool is_username_safe(const std::string &name) {
  if (name.empty() || name.size() > 64)
    return false;
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
  });
}

bool is_nonce_safe(const std::string &nonce) {
  if (nonce.empty() || nonce.size() > 64)
    return false;
  return std::all_of(nonce.begin(), nonce.end(), is_unit_safe_char);
}

bool has_nul(const std::string &s) { return s.find('\0') != std::string::npos; }

bool has_control_or_nul(const std::string &s) {
  return std::any_of(s.begin(), s.end(), [](char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return u == 0 || u == '\n' || u == '\r';
  });
}

bool is_absolute_usable_path(const fs::path &p) {
  const std::string s = p.string();
  return !s.empty() && p.is_absolute() && s != "/" && !has_control_or_nul(s);
}

bool is_blank(const std::string &s) {
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isspace(c) != 0; });
}

// systemd 对 transient unit 的 ExecStart=/WorkingDirectory=/Environment= 值做
// specifier 展开（`%` 开头），`--expand-environment=no` 只关 `${VAR}`。命令里
// 出现 `date +%Y` 这类文本会被当成未知 specifier 导致 unit 启动失败，因此把
// `%` 转义成 `%%`（systemd 还原为字面 `%`）。
std::string escape_specifiers(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '%') {
      out += "%%";
    } else {
      out += c;
    }
  }
  return out;
}

} // namespace

bool build_bg_unit_spec(const std::string &ai_user, uid_t uid, gid_t gid,
                        const fs::path &home, const fs::path &project,
                        const std::string &command, const std::string &nonce,
                        BgUnitSpec *spec, std::string *error) {
  if (spec == nullptr) {
    if (error != nullptr)
      *error = "null output spec";
    return false;
  }
  if (!is_username_safe(ai_user)) {
    if (error != nullptr)
      *error = "invalid AI username for unit name: " + ai_user;
    return false;
  }
  if (!is_nonce_safe(nonce)) {
    if (error != nullptr)
      *error = "invalid unit nonce";
    return false;
  }
  if (!is_absolute_usable_path(home)) {
    if (error != nullptr)
      *error = "AI user home must be an absolute path other than '/': " +
               home.string();
    return false;
  }
  if (!is_absolute_usable_path(project)) {
    if (error != nullptr)
      *error = "project path must be an absolute path other than '/': " +
               project.string();
    return false;
  }
  if (command.empty() || is_blank(command) || has_nul(command)) {
    if (error != nullptr)
      *error = "command must be non-empty text";
    return false;
  }

  spec->unit_name = "am-bg-" + ai_user + "-" + nonce;
  spec->argv = {
      "systemd-run",
      "--quiet",
      "--collect",
      "--expand-environment=no",
      "--service-type=exec",
      "--unit=" + spec->unit_name,
      "--description=am bg " + ai_user,
      "--uid=" + std::to_string(uid),
      "--gid=" + std::to_string(gid),
      "--slice=ai-bg.slice",
      "--working-directory=" + escape_specifiers(project.string()),
      "--setenv=HOME=" + escape_specifiers(home.string()),
      "--setenv=USER=" + ai_user,
      "--setenv=LOGNAME=" + ai_user,
      "--setenv=PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:"
      "/bin",
      "--",
      "/bin/bash",
      "-lc",
      escape_specifiers(command),
  };
  return true;
}

} // namespace ai_mirror::core

// 回收已删账号的 systemd --user 锁定 drop-in（issue 75e4ccc9）。
//
// 背景：`am-mount-watch` 与 `am` 的 `do_configure()` 都只对「当前存在的 AI
// 用户」写/校验 `user@<uid>.service.d/00-ai-mirror-lockdown.conf`，账号删除后
// drop-in 永久残留。drop-in 以 UID 为键，一旦该 UID 被新账号（含人类账号）
// 复用，残留内容会静默把新账号的 systemd --user 换成 /bin/false。
//
// 设计判据（全部是结构事实，不使用时间/数量阈值）：
//   1) 目录名必须严格是 user@<数字>.service.d；
//   2) UID 0 永不动；
//   3) getpwuid(uid) 仍存在 → 跳过（主用户与现存 AI 用户天然命中）；
//   4) 目录是符号链接 → 跳过（防写穿/误删）；
//   5) 目录内必须恰好只有 00-ai-mirror-lockdown.conf 一个普通文件；
//   6) 该文件首行必须含 "# Managed by ai-mirror"（只看首行）。
// 任一不满足即跳过，绝不删除；删除前再次复核 UID，覆盖「账号正在重建」竞态。
//
// 为什么放在巡检而不是 am rm：巡检是唯一能覆盖所有删除路径（am rm、
// am force-destroy、手工 userdel、历史残留）的收敛点，避免两条删除路径的
// 判据漂移。锁定语义不变：现存账号照常写入 /bin/false。

#include "ai_mirror/core/lockdown_dropin.hpp"

#include <algorithm>
#include <fstream>
#include <limits>
#include <system_error>

namespace ai_mirror::core {
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kPrefix = "user@";
constexpr std::string_view kSuffix = ".service.d";

bool is_all_digits(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
}

/// 目录内是否只有本项目的锁定文件，并读取该文件首行标记。
bool inspect_managed_entry(const fs::path &dir, bool *managed,
                           std::string *error) {
  *managed = false;
  std::size_t entries = 0;
  std::error_code ec;
  fs::directory_iterator it(dir, ec);
  if (ec) {
    *error = ec.message();
    return false;
  }
  for (const auto &entry : it) {
    ++entries;
    if (entry.path().filename() != kLockdownDropinFile) {
      *error = "extra entry: " + entry.path().filename().string();
      return false;
    }
    std::error_code sec;
    const auto st = entry.symlink_status(sec);
    if (sec || !fs::is_regular_file(st)) {
      *error = "managed file is not a regular file";
      return false;
    }
  }
  if (entries != 1) {
    *error = entries == 0 ? "empty directory" : "unexpected entries";
    return false;
  }
  std::ifstream in(dir / kLockdownDropinFile, std::ios::binary);
  if (!in) {
    *error = "cannot read managed file";
    return false;
  }
  std::string content;
  content.resize(4096);
  in.read(content.data(), static_cast<std::streamsize>(content.size()));
  content.resize(static_cast<std::size_t>(in.gcount()));
  *managed = has_managed_marker(content);
  return true;
}

} // namespace

std::optional<uid_t> parse_user_service_uid(std::string_view dir_name) {
  if (dir_name.size() <= kPrefix.size() + kSuffix.size())
    return std::nullopt;
  if (dir_name.substr(0, kPrefix.size()) != kPrefix)
    return std::nullopt;
  if (dir_name.substr(dir_name.size() - kSuffix.size()) != kSuffix)
    return std::nullopt;
  const auto digits = dir_name.substr(
      kPrefix.size(), dir_name.size() - kPrefix.size() - kSuffix.size());
  // uid_t 在 Linux 上是 32 位无符号；先限制位数，再逐位累加防溢出。
  if (!is_all_digits(digits) || digits.size() > 10)
    return std::nullopt;
  unsigned long long value = 0;
  for (char c : digits)
    value = value * 10 + static_cast<unsigned long long>(c - '0');
  if (value >
      static_cast<unsigned long long>(std::numeric_limits<uid_t>::max()))
    return std::nullopt;
  return static_cast<uid_t>(value);
}

bool has_managed_marker(std::string_view content) {
  const auto nl = content.find('\n');
  std::string_view line =
      nl == std::string_view::npos ? content : content.substr(0, nl);
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  const std::string_view marker = kLockdownManagedMarker;
  if (line.size() < marker.size() || line.substr(0, marker.size()) != marker)
    return false;
  if (line.size() == marker.size())
    return true;
  const char next = line[marker.size()];
  // 历史版本首行为 "# Managed by ai-mirror: disable systemd --user"
  // （无 "(mount_watch)"），同属本项目产物，按分隔符放行；后缀字符
  // （如 "-evil"）一律不放行。
  return next == ' ' || next == '(' || next == ':' || next == '\t';
}

OrphanDropinDecision decide_orphan_dropin(uid_t uid, bool uid_alive,
                                          bool dir_is_symlink,
                                          bool only_managed_file,
                                          bool managed_content) {
  if (uid == 0)
    return OrphanDropinDecision::skip_root;
  if (uid_alive)
    return OrphanDropinDecision::skip_uid_alive;
  if (dir_is_symlink)
    return OrphanDropinDecision::skip_symlink;
  if (!only_managed_file)
    return OrphanDropinDecision::skip_foreign_entries;
  if (!managed_content)
    return OrphanDropinDecision::skip_unmanaged;
  return OrphanDropinDecision::remove;
}

OrphanDropinScan prune_orphan_lockdown_dropins(const fs::path &systemd_dir,
                                               const UidAliveFn &uid_alive,
                                               bool dry_run) {
  OrphanDropinScan out;
  std::error_code ec;
  fs::directory_iterator it(systemd_dir, ec);
  if (ec) {
    out.error = systemd_dir.string() + ": " + ec.message();
    return out;
  }

  for (const auto &entry : it) {
    const std::string name = entry.path().filename().string();
    const auto uid = parse_user_service_uid(name);
    if (!uid)
      continue;

    std::error_code sec;
    const bool is_symlink = entry.is_symlink(sec);
    if (sec) {
      out.skipped.push_back("stat_error " + entry.path().string());
      continue;
    }

    const bool alive = uid_alive(*uid);
    bool only_managed = false;
    bool managed = false;
    std::string inspect_error;
    if (!alive && !is_symlink && *uid != 0) {
      only_managed =
          inspect_managed_entry(entry.path(), &managed, &inspect_error);
    }

    switch (
        decide_orphan_dropin(*uid, alive, is_symlink, only_managed, managed)) {
    case OrphanDropinDecision::skip_root:
      out.skipped.push_back("root " + entry.path().string());
      continue;
    case OrphanDropinDecision::skip_uid_alive:
      out.skipped.push_back("alive " + entry.path().string());
      continue;
    case OrphanDropinDecision::skip_symlink:
      out.skipped.push_back("symlink " + entry.path().string());
      continue;
    case OrphanDropinDecision::skip_foreign_entries:
      out.skipped.push_back(
          "foreign " + entry.path().string() +
          (inspect_error.empty() ? "" : " (" + inspect_error + ")"));
      continue;
    case OrphanDropinDecision::skip_unmanaged:
      out.skipped.push_back("unmanaged " + entry.path().string());
      continue;
    case OrphanDropinDecision::remove:
      break;
    }

    if (dry_run) {
      out.removed.push_back(entry.path().string());
      continue;
    }

    // 删除前二次复核：账号可能正在被重建（userdel/useradd 之间的窗口）。
    if (uid_alive(*uid)) {
      out.skipped.push_back("alive_recheck " + entry.path().string());
      continue;
    }
    std::error_code fer;
    fs::remove(entry.path() / kLockdownDropinFile, fer);
    if (fer) {
      out.skipped.push_back("remove_file_failed " + entry.path().string() +
                            " (" + fer.message() + ")");
      continue;
    }
    std::error_code der;
    fs::remove(entry.path(), der);
    if (der) {
      // 文件已删、目录留着（空目录）：下一轮继续收敛，不谎报成功。
      out.skipped.push_back("remove_dir_failed " + entry.path().string() +
                            " (" + der.message() + ")");
      continue;
    }
    out.removed.push_back(entry.path().string());
  }

  return out;
}

} // namespace ai_mirror::core

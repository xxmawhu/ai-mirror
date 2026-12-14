// DESIGN BACKGROUND
// 挂载机制收敛（issue 3c0ef406）：每实体 8 条只读 bind 使顶层挂载随实体数线性
// 增长（601 实体 × 8 + 系统 77 ≈ 4885），并把 systemd mount unit 拖到 4600+。
// 共享只读视图把「每实体一条源 bind」改成「每配置项一条全局 bind + 每实体一个
// 符号链接」：只读性由 bind 的 ro 保证，源目录的 group 写权限不暴露给 AI 用户。
//
// DESIGN RATIONALE
// - 不直接 symlink 到主用户 home：`.bash_profile`/`.local/bin`/`.local/lib`
//   为 group maxx 可写，`.config` 下 234 个文件 group 可写；415/416 个 legacy
//   与全部 ai_* 账号都在 maxx 组，直链等于开放写权限（违反 root.md §2）。
// - 共享视图由 root 建立（/var/lib/ai-mirror/share，root:root 0755），AI 用户
//   可遍历、不可写；写穿链接命中只读挂载 → EROFS，与现状一致。
// - 迁移幂等：已是正确链接即跳过；目标为 bind 时先逐层 detach 再建链接；
//   实体文件/目录非空时改名备份，不静默丢数据。
//
// EVIDENCE
// plan/20261211_mount-mechanism-link-retire.md；2026-12-11 实测 4670 顶层挂载、
// 4626 mount unit、4 条 //deleted 源层。单测：tests/unit/test_shared_home.cpp。
//
// LIMIT（用户 2026-12-14 指令）：共享视图不适用于含个人凭据的项。`~/.config`
// 经共享视图会在 root:root 0755 的 share 根下形成本机所有用户可读的主用户
// 凭据视图；该类源必须逐实体只读 bind（`direct_mount_only()`，memory/root.md
// §2）。

#include "ai_mirror/core/shared_home.hpp"
#include "ai_mirror/core/mountinfo.hpp"
#include "ai_mirror/core/path_key.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace ai_mirror::core {
namespace {

/// 读取整张 mountinfo（每次调用重新读，不缓存：迁移动作前后判定必须看到
/// 内核最新状态）。
std::vector<MountinfoEntry> read_mountinfo() {
  std::ifstream mi("/proc/self/mountinfo");
  if (!mi) {
    return {};
  }
  std::stringstream buf;
  buf << mi.rdbuf();
  return parse_mountinfo(buf.str());
}

/// 目标路径上的 mountinfo 条目（含所有叠加层）。
std::vector<MountinfoEntry> entries_at(const std::string &target) {
  std::vector<MountinfoEntry> out;
  for (const auto &e : read_mountinfo()) {
    if (e.target == target) {
      out.push_back(e);
    }
  }
  return out;
}

bool mount_is_read_only(const std::string &target) {
  for (const auto &e : entries_at(target)) {
    if (!has_mount_option(e.options, "ro")) {
      return false;
    }
  }
  return true;
}

/// 逐层剥离目标上的挂载，直到层数为 0。
///
/// 终止性判据是确定事实：每次 detach 后重新读 mountinfo，层数必须严格下降；
/// 层数不降说明该层钉在已解链 dentry 上（umount2 恒 EINVAL），按路径无法剥离
/// —— 记失败返回，不猜测、不叠加。
bool detach_layers(const std::string &target, std::string *error) {
  int prev = static_cast<int>(entries_at(target).size());
  while (prev > 0) {
    std::string uerr;
    if (!lazy_umount(target, &uerr)) {
      if (error != nullptr) {
        *error = "umount failed: " + uerr;
      }
      return false;
    }
    const int now = static_cast<int>(entries_at(target).size());
    if (now >= prev) {
      if (error != nullptr) {
        *error = "layer not detachable (layers=" + std::to_string(now) + ")";
      }
      return false;
    }
    prev = now;
  }
  return true;
}

/// 建立共享视图占位（文件或目录），已存在时不动。
bool ensure_placeholder(const fs::path &p, bool is_dir, std::string *error) {
  std::error_code ec;
  if (is_dir) {
    fs::create_directories(p, ec);
    if (ec) {
      if (error != nullptr) {
        *error = "create shared dir failed: " + ec.message();
      }
      return false;
    }
    return true;
  }
  const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW, 0644);
  if (fd < 0) {
    const int err = errno;
    // EEXIST 不是错误：占位已存在（含并发创建）。
    if (err == EEXIST) {
      return true;
    }
    if (error != nullptr) {
      *error = std::string("create shared file failed: ") + strerror(err);
    }
    return false;
  }
  ::close(fd);
  return true;
}

std::string timestamp_suffix() {
  std::time_t now = std::time(nullptr);
  std::tm tm_buf{};
  localtime_r(&now, &tm_buf);
  char out[32] = {};
  std::strftime(out, sizeof(out), "%Y%m%dT%H%M%S", &tm_buf);
  return out;
}

} // namespace

SharedHome::SharedHome(fs::path share_root, fs::path main_home)
    : share_root_(std::move(share_root)), main_home_(std::move(main_home)) {}

bool SharedHome::enabled() const {
  return !share_root_.empty() && !main_home_.empty();
}

std::string SharedHome::relative_of(const fs::path &source) const {
  if (!enabled()) {
    return {};
  }
  const std::string src = path_key(source);
  const std::string home = path_key(main_home_);
  if (home.empty() || src.size() <= home.size() ||
      src.compare(0, home.size(), home) != 0 || src[home.size()] != '/') {
    return {};
  }
  const std::string rel = src.substr(home.size() + 1);
  if (rel.empty() || rel.find("..") != std::string::npos) {
    return {};
  }
  return rel;
}

fs::path SharedHome::share_path_for(const fs::path &source) const {
  const std::string rel = relative_of(source);
  if (rel.empty()) {
    return {};
  }
  return share_root_ / rel;
}

bool SharedHome::direct_mount_only(const fs::path &source) const {
  // 用户 2026-12-14 指令：`.config` 含个人凭据，禁止复制、禁止共享视图
  // 软链接，只能逐实体目录只读 bind（memory/root.md §2）。
  //
  // 判定覆盖 `.config` 本身及其任意子项：配置里若只列 `~/.config/opencode`
  // 等子目录，同样含凭据，必须走逐实体 bind（否则仍会在共享根下暴露）。
  const std::string rel = relative_of(source);
  return rel == ".config" || rel.rfind(".config/", 0) == 0;
}

std::vector<SharedEntry>
SharedHome::plan(const fs::path &ai_home,
                 const std::vector<fs::path> &sources) const {
  std::vector<SharedEntry> out;
  if (!enabled() || ai_home.empty()) {
    return out;
  }
  for (const auto &source : sources) {
    const std::string rel = relative_of(source);
    if (rel.empty() || direct_mount_only(source)) {
      continue;
    }
    SharedEntry entry;
    entry.source = source;
    entry.share_path = share_root_ / rel;
    entry.link_path = ai_home / rel;
    entry.home = ai_home;
    out.push_back(std::move(entry));
  }
  return out;
}

int SharedHome::layer_count(const fs::path &target) {
  return static_cast<int>(entries_at(path_key(target)).size());
}

bool SharedHome::is_shared_link(const fs::path &link_path,
                                const fs::path &share_root) {
  std::error_code ec;
  const fs::path link = fs::read_symlink(link_path, ec);
  if (ec || link.empty()) {
    return false;
  }
  const std::string root_key = path_key(share_root);
  if (root_key.empty()) {
    return false;
  }
  const std::string target_key =
      path_key(link.is_absolute() ? link : link_path.parent_path() / link);
  if (target_key.size() <= root_key.size() ||
      target_key.compare(0, root_key.size(), root_key) != 0) {
    return false;
  }
  return target_key[root_key.size()] == '/';
}

bool SharedHome::remove_shared_link(const fs::path &link_path,
                                    const fs::path &share_root) {
  if (!is_shared_link(link_path, share_root)) {
    return false;
  }
  return ::unlink(link_path.c_str()) == 0;
}

bool SharedHome::ensure_mount(const SharedEntry &entry, std::string *error) {
  if (!enabled()) {
    if (error != nullptr) {
      *error = "shared view disabled";
    }
    return false;
  }
  const std::string share_key = path_key(entry.share_path);
  const std::string root_key = path_key(share_root_);
  if (root_key.empty() || share_key.size() <= root_key.size() ||
      share_key.compare(0, root_key.size(), root_key) != 0 ||
      share_key[root_key.size()] != '/') {
    if (error != nullptr) {
      *error = "share path escapes share root: " + share_key;
    }
    return false;
  }

  struct stat src_st{};
  if (::stat(entry.source.c_str(), &src_st) != 0) {
    if (error != nullptr) {
      *error = std::string("source stat failed: ") + strerror(errno);
    }
    return false;
  }
  const bool src_is_dir = S_ISDIR(src_st.st_mode);
  if (!src_is_dir && !S_ISREG(src_st.st_mode)) {
    if (error != nullptr) {
      *error = "source is not a regular file or directory";
    }
    return false;
  }

  // 占位类型必须与源一致；类型不一致且无挂载时删除重建。
  struct stat share_st{};
  if (::stat(entry.share_path.c_str(), &share_st) == 0 &&
      (S_ISDIR(share_st.st_mode) != src_is_dir)) {
    if (layer_count(entry.share_path) > 0) {
      if (error != nullptr) {
        *error = "shared placeholder type mismatch under a mount";
      }
      return false;
    }
    std::error_code rm_ec;
    fs::remove(entry.share_path, rm_ec);
    if (rm_ec) {
      if (error != nullptr) {
        *error = "remove mismatched placeholder failed: " + rm_ec.message();
      }
      return false;
    }
  }
  if (!ensure_placeholder(entry.share_path, src_is_dir, error)) {
    return false;
  }

  // 已挂载且只读：幂等返回。
  if (layer_count(entry.share_path) == 1 &&
      mount_is_read_only(path_key(entry.share_path))) {
    return true;
  }

  // 旧层先全部剥离，避免叠层（每层各占一个 mount unit）。
  if (layer_count(entry.share_path) > 0 &&
      !detach_layers(path_key(entry.share_path), error)) {
    return false;
  }

  auto log = utils::get_logger();
  auto bind =
      utils::exec_safe({"mount", "--bind", "-o", "ro", entry.source.string(),
                        entry.share_path.string()});
  if (bind.exit_code != 0) {
    log->warn("shared view: single-step ro mount failed ({}), retrying "
              "two-step: {}",
              bind.stderr_output, entry.share_path.string());
    auto plain = utils::exec_safe(
        {"mount", "--bind", entry.source.string(), entry.share_path.string()});
    if (plain.exit_code != 0) {
      if (error != nullptr) {
        *error = "mount --bind failed: " + plain.stderr_output;
      }
      return false;
    }
    auto remount = utils::exec_safe(
        {"mount", "-o", "remount,bind,ro", entry.share_path.string()});
    if (remount.exit_code != 0) {
      // ro 恢复失败 = 只读保证丢失，按真实故障处理（fail-closed）。
      // 必须立即摘除这条 rw 全局 bind：share 根对全体 AI 用户可遍历，
      // 源若 group 可写（.bash_profile/.local/bin 都是 0775），残留的 rw
      // 视图等于把写权限共享给所有实体（违反 root.md §2）。
      std::string detach_err;
      if (!detach_layers(share_key, &detach_err)) {
        utils::get_logger()->critical(
            "shared view: rw bind left mounted at {} (detach failed: {})",
            entry.share_path.string(), detach_err);
      }
      if (error != nullptr) {
        *error = "remount ro failed: " + remount.stderr_output;
      }
      return false;
    }
  }

  if (layer_count(entry.share_path) != 1 ||
      !mount_is_read_only(path_key(entry.share_path))) {
    if (error != nullptr) {
      *error = "shared view mount not ready after bind";
    }
    return false;
  }
  log->info("shared view mounted: {} -> {} (ro)", entry.source.string(),
            entry.share_path.string());
  return true;
}

bool SharedHome::ensure_link(const SharedEntry &entry, uid_t uid, gid_t gid,
                             std::string *action, std::string *error) {
  if (action != nullptr) {
    *action = "none";
  }
  const std::string share_key = path_key(entry.share_path);
  const std::string link_key = path_key(entry.link_path);
  if (share_key.empty() || link_key.empty()) {
    if (error != nullptr) {
      *error = "empty share or link path";
    }
    return false;
  }

  // 已是正确链接：幂等跳过（链接目标存在才算有效）。
  if (is_shared_link(entry.link_path, share_root_)) {
    std::error_code ec;
    const fs::path link = fs::read_symlink(entry.link_path, ec);
    if (!ec && path_key(link) == share_key) {
      struct stat st{};
      if (::stat(entry.link_path.c_str(), &st) == 0) {
        return true;
      }
    }
  }

  // bind 层必须先剥离，否则符号链接无法落在挂载点上。
  if (layer_count(entry.link_path) > 0) {
    if (!detach_layers(link_key, error)) {
      return false;
    }
    if (action != nullptr) {
      *action = "unmounted";
    }
  }

  // 既有实体文件/目录：空则删除，非空改名备份（不静默丢数据）。
  struct stat lst{};
  if (::lstat(entry.link_path.c_str(), &lst) == 0) {
    bool remove_ok = true;
    if (S_ISLNK(lst.st_mode)) {
      remove_ok = (::unlink(entry.link_path.c_str()) == 0);
    } else if (S_ISREG(lst.st_mode)) {
      if (lst.st_size == 0) {
        remove_ok = (::unlink(entry.link_path.c_str()) == 0);
      } else {
        remove_ok = false;
      }
    } else if (S_ISDIR(lst.st_mode)) {
      std::error_code ec;
      const bool empty = fs::is_empty(entry.link_path, ec);
      if (!ec && empty) {
        remove_ok = (::rmdir(entry.link_path.c_str()) == 0);
      } else {
        remove_ok = false;
      }
    } else {
      remove_ok = (::unlink(entry.link_path.c_str()) == 0);
    }

    if (!remove_ok) {
      const std::string base = entry.link_path.filename().string() +
                               ".am-mirror-bak-" + timestamp_suffix();
      fs::path backup = entry.link_path.parent_path() / base;
      for (int i = 1; ::lstat(backup.c_str(), &lst) == 0; ++i) {
        backup =
            entry.link_path.parent_path() / (base + "-" + std::to_string(i));
      }
      std::error_code ren_ec;
      fs::rename(entry.link_path, backup, ren_ec);
      if (ren_ec) {
        if (error != nullptr) {
          *error = "backup rename failed: " + ren_ec.message();
        }
        return false;
      }
      utils::get_logger()->warn(
          "shared view: backed up existing entry {} -> {}", link_key,
          backup.string());
    }
    if (action != nullptr) {
      *action = "replaced";
    }
  }

  // 父目录：只创建缺失段，并把新建段交给 AI 用户（与 home 内自建目录一致）。
  std::vector<fs::path> created;
  std::error_code ec;
  for (fs::path p = entry.link_path.parent_path();
       !p.empty() && p != "/" && path_key(p) != path_key(entry.home);
       p = p.parent_path()) {
    if (fs::exists(p, ec)) {
      break;
    }
    created.push_back(p);
  }
  fs::create_directories(entry.link_path.parent_path(), ec);
  if (ec) {
    if (error != nullptr) {
      *error = "create link parent dirs failed: " + ec.message();
    }
    return false;
  }
  for (auto it = created.rbegin(); it != created.rend(); ++it) {
    if (uid != 0 || gid != 0) {
      if (::chown(it->c_str(), uid, gid) != 0) {
        utils::get_logger()->warn("shared view: chown {} failed: {}",
                                  it->string(), strerror(errno));
      }
    }
  }

  if (::symlink(entry.share_path.c_str(), entry.link_path.c_str()) != 0) {
    if (error != nullptr) {
      *error = std::string("symlink failed: ") + strerror(errno);
    }
    return false;
  }
  if ((uid != 0 || gid != 0) &&
      ::lchown(entry.link_path.c_str(), uid, gid) != 0) {
    utils::get_logger()->warn("shared view: lchown {} failed: {}", link_key,
                              strerror(errno));
  }
  if (action != nullptr && *action == "none") {
    *action = "linked";
  }
  utils::get_logger()->info("shared view link: {} -> {}", link_key, share_key);
  return true;
}

} // namespace ai_mirror::core

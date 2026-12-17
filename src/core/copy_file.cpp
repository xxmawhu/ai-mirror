// DESIGN BACKGROUND
// `[mount].copy_files` 是 2026-12-11 用户新增的配置项：主用户的 shell 入口
// 文件（.bashrc/.gitconfig 等）不再 bind mount，改为复制到 AI 用户 home。
// bind mount 每个实体都要占一个挂载点，顶层挂载随实体数线性增长；复制文件
// 只消耗一次磁盘 IO，且不进入内核挂载表。
//
// DESIGN RATIONALE
// 1. 属主保留主用户 UID/GID：AI 用户不是 owner，无法 chmod/chown 改权限。
// 2. 权限 0444/0555（按源执行位决定）：owner 无写位，内容只读；脚本保留执行位。
// 3. 内容/属主/权限逐项比对，全部一致时跳过写入，避免每轮重写触发 BeeGFS
//    元数据更新与 AI 用户 shell 读取抖动。
// 4. 先剥离目标上的旧挂载（历史版本曾把该文件 bind 到 home），否则 rename
//    命中 EBUSY。剥离循环以挂载层数为终止量，每轮严格递减。
// 5. 写入走「同目录临时文件 + fchown/fchmod + rename」：rename 原子生效，
//    不会出现半截文件；临时文件与目标同文件系统。
//
// EVIDENCE
// 2026-12-11 `.ai-mirror.toml` 新增 copy_files = [~/.bashrc, ~/.gitconfig,
// ~/.bash_profile]；本机 mountinfo 中每实体 8 条挂载，文件类入口占 5 条。

#include "ai_mirror/core/copy_file.hpp"

#include "ai_mirror/core/mountinfo.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace ai_mirror::core {
namespace {

std::string errno_message(const char *what) {
  return std::string(what) + ": " + std::strerror(errno);
}

/// 读取整个普通文件；失败返回 false。
bool read_all(int fd, const fs::path &path, std::string *out,
              std::string *error) {
  out->clear();
  char buf[4096];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n == 0)
      return true;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      *error = errno_message("read") + " (" + path.string() + ")";
      return false;
    }
    out->append(buf, static_cast<std::size_t>(n));
  }
}

bool write_all(int fd, std::string_view data, const fs::path &path,
               std::string *error) {
  std::size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::write(fd, data.data() + off, data.size() - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      *error = errno_message("write") + " (" + path.string() + ")";
      return false;
    }
    off += static_cast<std::size_t>(n);
  }
  return true;
}

/// 剥离目标路径上的全部挂载层。
/// 终止量 = 挂载层数，每次迭代严格递减且下界为 0。
bool strip_mount_layers(const fs::path &target, std::string *error) {
  int layers = mount_layer_count(target.string());
  while (layers > 0) {
    std::string uerr;
    if (!lazy_umount(target.string(), &uerr)) {
      *error = "detach mount failed (" + target.string() + "): " + uerr;
      return false;
    }
    const int after = mount_layer_count(target.string());
    if (after >= layers) {
      *error = "mount layer did not detach (" + target.string() + ")";
      return false;
    }
    layers = after;
  }
  return true;
}

bool content_equal(const fs::path &a, const fs::path &b) {
  std::error_code ec;
  const auto sa = fs::file_size(a, ec);
  if (ec)
    return false;
  ec.clear();
  const auto sb = fs::file_size(b, ec);
  if (ec || sa != sb)
    return false;

  int fa = ::open(a.c_str(), O_RDONLY | O_CLOEXEC);
  if (fa < 0)
    return false;
  int fb = ::open(b.c_str(), O_RDONLY | O_CLOEXEC);
  if (fb < 0) {
    ::close(fa);
    return false;
  }
  bool equal = true;
  char ba[4096];
  char bb[4096];
  for (;;) {
    ssize_t na = ::read(fa, ba, sizeof(ba));
    while (na < 0 && errno == EINTR)
      na = ::read(fa, ba, sizeof(ba));
    ssize_t nb = ::read(fb, bb, sizeof(bb));
    while (nb < 0 && errno == EINTR)
      nb = ::read(fb, bb, sizeof(bb));
    if (na < 0 || nb < 0 || na != nb) {
      equal = false;
      break;
    }
    if (na == 0)
      break;
    if (std::memcmp(ba, bb, static_cast<std::size_t>(na)) != 0) {
      equal = false;
      break;
    }
  }
  ::close(fa);
  ::close(fb);
  return equal;
}

} // namespace

fs::path expand_against_home(const std::string &raw, const fs::path &home) {
  if (raw == "~")
    return home;
  if (raw.rfind("~/", 0) == 0)
    return home / raw.substr(2);
  return fs::path(raw);
}

CopyOutcome ensure_copy(const fs::path &source, const fs::path &target,
                        uid_t owner_uid, gid_t owner_gid, std::string *error) {
  struct stat src_st{};
  if (::stat(source.c_str(), &src_st) != 0) {
    *error = errno_message("stat source") + " (" + source.string() + ")";
    return CopyOutcome::failed;
  }
  if (!S_ISREG(src_st.st_mode)) {
    *error = "source is not a regular file: " + source.string();
    return CopyOutcome::failed;
  }
  if (!strip_mount_layers(target, error))
    return CopyOutcome::failed;

  const mode_t mode = (src_st.st_mode & 0111) != 0 ? 0555 : 0444;

  struct stat tgt_st{};
  // 判等条件包含源文件 mtime：目标在复制时写入与源相同的 mtime，因此 mtime
  // 变化即代表源文件被改动（用户 2026-12-17 要求「日期或 hash 变化都要重新
  // 复制」）；内容逐字节比对仍然保留，作为 hash 等价的强校验。
  if (::lstat(target.c_str(), &tgt_st) == 0 && S_ISREG(tgt_st.st_mode) &&
      tgt_st.st_uid == owner_uid && tgt_st.st_gid == owner_gid &&
      (tgt_st.st_mode & 07777) == mode && tgt_st.st_size == src_st.st_size &&
      tgt_st.st_mtim.tv_sec == src_st.st_mtim.tv_sec &&
      tgt_st.st_mtim.tv_nsec == src_st.st_mtim.tv_nsec &&
      content_equal(source, target)) {
    return CopyOutcome::unchanged;
  }

  std::string src_data;
  const int src_fd = ::open(source.c_str(), O_RDONLY | O_CLOEXEC);
  if (src_fd < 0) {
    *error = errno_message("open source") + " (" + source.string() + ")";
    return CopyOutcome::failed;
  }
  const bool read_ok = read_all(src_fd, source, &src_data, error);
  ::close(src_fd);
  if (!read_ok)
    return CopyOutcome::failed;

  const fs::path tmp =
      target.parent_path() /
      ("." + target.filename().string() + ".amcopy." +
       std::to_string(static_cast<long long>(::getpid())) + ".tmp");
  std::error_code ec;
  fs::remove(tmp, ec);

  const int fd = ::open(
      tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    *error = errno_message("open temp") + " (" + tmp.string() + ")";
    return CopyOutcome::failed;
  }

  bool ok = write_all(fd, src_data, tmp, error);
  if (ok && ::fsync(fd) != 0) {
    *error = errno_message("fsync") + " (" + tmp.string() + ")";
    ok = false;
  }
  if (ok && ::fchown(fd, owner_uid, owner_gid) != 0) {
    *error = errno_message("fchown") + " (" + tmp.string() + ")";
    ok = false;
  }
  if (ok && ::fchmod(fd, mode) != 0) {
    *error = errno_message("fchmod") + " (" + tmp.string() + ")";
    ok = false;
  }
  // 复制后把目标 mtime 写成源文件 mtime：后续 update 以 mtime 是否相同判定
  // 源文件是否被改动（用户要求「日期或 hash 变化都要重新复制」）。
  if (ok) {
    const struct timespec times[2] = {src_st.st_atim, src_st.st_mtim};
    if (::futimens(fd, times) != 0) {
      *error = errno_message("futimens") + " (" + tmp.string() + ")";
      ok = false;
    }
  }
  ::close(fd);
  if (!ok) {
    fs::remove(tmp, ec);
    return CopyOutcome::failed;
  }

  if (::rename(tmp.c_str(), target.c_str()) != 0) {
    *error = errno_message("rename") + " (" + target.string() + ")";
    fs::remove(tmp, ec);
    return CopyOutcome::failed;
  }
  return CopyOutcome::copied;
}

} // namespace ai_mirror::core

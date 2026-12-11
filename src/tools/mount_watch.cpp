// am-mount-watch: standalone mount health checker & auto-repair
//
// Discovers AI users by scanning all system users' $HOME/.am_status files.
// For each AI user, reads the persisted `mounts` array from .am_status and
// compares each entry against /proc/mounts. Stale mounts (source missing or
// target inaccessible) are reported (NOT unmounted).
//
// This approach (introspection via .am_status) replaces the old
// naming-convention and .ai-mirror.toml scanning approach:
//   - No dependency on hex-hash username format (the prefix conventionally
//   starts
//     with "i", but any user with .am_status is treated as an AI user)
//   - No scanning of main user home directories (which crashes under NFS
//     root_squash)
//   - Self-contained: mount_watch reads expected mounts directly from each AI
//     user's state file
//
// Exit codes:
//   0 — all mounts healthy
//   1 — one or more stale mounts were detected and cleaned
//   2 — (reserved)
//
// Usage: am-mount-watch [--daemon] [--verbose] [--all] [--dry-run]
//   --daemon   resident mode: run one cycle immediately, then every 5 min in
//              this same process (systemd runs it as Type=simple).  Without
//              --daemon the binary performs exactly one cycle and exits.
//   --verbose  per-path drift details
//   --all      disable sharding (scan every AI user in one cycle)
//   --dry-run  report planned repairs only; no mount/umount/ACL/group change
//              (allowed for non-root, used for verification)
//   --reset-breaker  clear the consecutive-failure breaker before running
//   --force          ignore the host-overload gate for this cycle
//   --restore-bind   roll the shared-ro view back to per-user bind mounts

#include "ai_mirror/core/ai_user_home.hpp"
#include "ai_mirror/core/config.hpp"
#include "ai_mirror/core/copy_file.hpp"
#include "ai_mirror/core/deploy_stamp.hpp"
#include "ai_mirror/core/graft.hpp"
#include "ai_mirror/core/linger.hpp"
#include "ai_mirror/core/lockdown_dropin.hpp"
#include "ai_mirror/core/logind_session.hpp"
#include "ai_mirror/core/path_resolver.hpp"
#include "ai_mirror/core/shared_home.hpp"
#include "ai_mirror/core/user_manager.hpp"
#include "ai_mirror/core/vfs_util.hpp"
#include "ai_mirror/core/mountinfo.hpp"
#include "ai_mirror/daemon/mount_cleaner.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <pwd.h>
#include <random>
#include <sstream>
#include <string_view>
#include <string>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace utils = ai_mirror::utils;
namespace core = ai_mirror::core;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// 只读演练模式：只报告将要执行的动作，不触碰内核挂载表。
/// 非 root 也可运行（系统巡检本身需要 root，dry-run 用于验收与回归）。
static bool g_dry_run = false;

// ---------------------------------------------------------------------------
// 维护作业安全（2026-12-11 用户指令）：
//   1) 并发上限：同一时刻只允许 1 个实例（flock）。D 状态进程无法被信号
//      杀死，systemd 超时后再次触发会叠加新实例；锁文件由内核持有，卡住的
//      实例不放锁，新实例直接退出，避免同一故障点反复叠加。
//   2) 失败熔断：连续 kBreakerThreshold 轮异常后写熔断标记，后续轮次只
//      记录不执行任何挂载动作，需人工 `--reset-breaker` 复位。
//   3) 单轮预算：超过 kCycleBudgetSec 由看门狗线程记失败并退出，防止
//      非 D 状态的死循环长期占用。
//   4) 修复动作上限：每轮最多 kMaxRepairActionsPerCycle 次挂载变更，
//      超出部分推迟到下一轮（先降载，再修复）。
// 禁止以重启节点作为默认恢复手段：熔断只停止自愈，不改系统状态。
// ---------------------------------------------------------------------------
static constexpr int kCycleBudgetSec = 120;
static constexpr int kBreakerThreshold = 3;
static constexpr int kBreakerCooldownSec = 1800;
static constexpr int kMaxRepairActionsPerCycle = 20;
static constexpr const char *kBreakerPath =
    "/var/lib/ai-mirror/mount-watch.breaker";

// ---------------------------------------------------------------------------
// 多节点部署收敛（issue 1268fc31）：
//   install.sh 只安装执行它的节点；repo-keeper 的 scan lease 跨节点互斥，
//   其余节点共享 worktree 已是最新、永远不再 pull → 永远不安装新产物。
//   本巡检每轮比较「共享构建戳」（build-release/.build-stamp）与「本机安装戳」
//   （/var/lib/ai-mirror/deployed.<hostname>），drift 时用固定名的 transient
//   unit 执行 install.sh --deploy-only。固定名天然互斥，--collect 结束后回收；
//   部署过程会重启本服务，必须放在独立 cgroup，不能在本进程内直接执行。
//   两侧任一缺失即跳过（fail-closed，不基于缺失数据触发部署）。
// ---------------------------------------------------------------------------
static constexpr const char *kDeployDataDir = "/var/lib/ai-mirror";
static constexpr const char *kDeployUnit = "ai-mirror-deploy-converge";
static constexpr const char *kDeployLog =
    "/var/log/ai-mirror/deploy-converge.log";
static bool g_no_deploy_converge = false;
static bool g_daemon_mode = false;
static constexpr const char *kInstanceLockPath =
    "/var/lib/ai-mirror/mount-watch.lock";

// 宿主过载门禁（2026-12-11 用户指令：先降载与限额，再修复）。
// 这些是维护作业的准入条件，不是数据纠正阈值：命中时本轮不做任何挂载
// 变更并立即退出，只记录原因；不据此修改任何数据或挂载状态。
static constexpr double kMaxLoadPerCpu = 2.0;
static constexpr double kMinMemAvailablePct = 5.0;
static constexpr double kMaxMemFullAvg10 = 10.0;

static std::atomic<bool> g_cycle_done{false};
static int g_instance_lock_fd = -1;
/// 本轮已执行的挂载变更数（umount + bind 各计 1），受限额约束。
static int g_repair_actions = 0;

/// 本轮修复预算是否已用尽。耗尽属正常降载（下一轮继续），不是故障；
/// 调用方据此区分「预算推迟」与「层确实剥离不掉」，避免把前者写成 error。
static bool repair_budget_exhausted() {
  return g_repair_actions >= kMaxRepairActionsPerCycle;
}

/// 连续异常轮数（0 = 正常）。
static int breaker_read() {
  std::ifstream in(kBreakerPath);
  int n = 0;
  in >> n;
  return n > 0 ? n : 0;
}

/// 原子写熔断计数；失败只记日志（不阻断巡检，也不掩盖）。
static void breaker_write(int n) {
  std::error_code ec;
  fs::create_directories(fs::path(kBreakerPath).parent_path(), ec);
  const std::string tmp = std::string(kBreakerPath) + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) {
      utils::get_logger()->warn("breaker: cannot write {}", kBreakerPath);
      return;
    }
    out << n << "\n";
  }
  fs::rename(tmp, kBreakerPath, ec);
  if (ec)
    utils::get_logger()->warn("breaker: rename {} failed: {}", kBreakerPath,
                              ec.message());
}

/// 正常完成一轮：清零并删除熔断计数。
static void breaker_reset() {
  std::error_code ec;
  fs::remove(kBreakerPath, ec);
}

/// 单实例锁。返回 false = 已有实例（可能卡在 D 状态）持锁，本轮跳过。
/// 幂等：常驻进程只在首个周期建锁，后续周期复用同一 fd（避免每轮泄漏 fd）。
static bool acquire_instance_lock() {
  if (g_instance_lock_fd >= 0)
    return true;
  std::error_code ec;
  fs::create_directories(fs::path(kInstanceLockPath).parent_path(), ec);
  g_instance_lock_fd =
      ::open(kInstanceLockPath, O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
  if (g_instance_lock_fd < 0) {
    // 锁不可用不阻断巡检：宁可无锁运行，也不静默停摆。
    utils::get_logger()->warn("instance lock unavailable ({}): {}",
                              kInstanceLockPath, std::strerror(errno));
    return true;
  }
  if (::flock(g_instance_lock_fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      ::close(g_instance_lock_fd);
      g_instance_lock_fd = -1;
      return false;
    }
    utils::get_logger()->warn("instance lock flock failed: {}",
                              std::strerror(errno));
  }
  return true;
}

/// 看门狗：超过单轮预算即记一次失败并退出进程。
/// D 状态无法被信号中断的场景由 flock 兜底（新实例不再叠加）。
static void start_cycle_watchdog() {
  std::thread([]() {
    const int ticks = kCycleBudgetSec * 10;
    for (int i = 0; i < ticks; ++i) {
      if (g_cycle_done.load()) {
        return;
      }
      std::this_thread::sleep_for(100ms);
    }
    utils::get_logger()->critical(
        "cycle exceeded {}s budget; aborting (failure breaker +1)",
        kCycleBudgetSec);
    breaker_write(breaker_read() + 1);
    ::_exit(3);
  }).detach();
}

// ---------------------------------------------------------------------------
// 本机 passwd 快照（直接解析 /etc/passwd）
//
// getpwent()/getpwnam() 走 NSS；本机 nsswitch 的 passwd 含 systemd 后端，
// 每次查询都可能经 D-Bus 落到 systemd-userdbd。宿主 logind/D-Bus 降级时
// 这类查询会把巡检卡在不可控的等待上（本机日志已有 hostnamed/timedated
// Result=timeout 同期记录）。AI/主用户都由 useradd 创建、必然在
// /etc/passwd 中，直接读本机小文件即可，毫秒级且不依赖任何守护进程。
// ---------------------------------------------------------------------------
struct LocalUser {
  std::string name;
  uid_t uid{0};
  gid_t gid{0};
  std::string home;
};

static std::vector<LocalUser> g_passwd_users;
static std::unordered_map<std::string, const LocalUser *> g_passwd_by_name;
static std::unordered_map<uid_t, std::string> g_passwd_name_by_uid;

static void load_local_passwd() {
  g_passwd_users.clear();
  g_passwd_by_name.clear();
  g_passwd_name_by_uid.clear();

  auto parse_id = [](std::string_view s, unsigned long *out) {
    if (s.empty())
      return false;
    unsigned long value = 0;
    for (const char c : s) {
      if (c < '0' || c > '9')
        return false;
      value = value * 10 + static_cast<unsigned long>(c - '0');
    }
    *out = value;
    return true;
  };

  std::ifstream in("/etc/passwd");
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    std::array<std::string_view, 7> f{};
    std::size_t start = 0;
    std::size_t count = 0;
    for (; count < f.size(); ++count) {
      const auto pos = line.find(':', start);
      if (pos == std::string::npos) {
        f[count] = std::string_view(line).substr(start);
        ++count;
        break;
      }
      f[count] = std::string_view(line).substr(start, pos - start);
      start = pos + 1;
    }
    if (count < 6)
      continue;
    unsigned long uid = 0;
    unsigned long gid = 0;
    if (!parse_id(f[2], &uid) || !parse_id(f[3], &gid))
      continue;
    LocalUser u;
    u.name.assign(f[0]);
    u.uid = static_cast<uid_t>(uid);
    u.gid = static_cast<gid_t>(gid);
    u.home.assign(f[5]);
    g_passwd_users.push_back(std::move(u));
  }

  // 指针在容器定长后建立，避免 push_back 重分配导致悬空。
  for (const auto &u : g_passwd_users) {
    g_passwd_by_name.emplace(u.name, &u);
    g_passwd_name_by_uid.emplace(u.uid, u.name);
  }
}

/// 本机用户的 home；不在 /etc/passwd 返回空（调用方按缺失处理，不回退 NSS）。
static std::string local_home(const std::string &name) {
  const auto it = g_passwd_by_name.find(name);
  return it == g_passwd_by_name.end() ? std::string{} : it->second->home;
}

static uid_t local_uid(const std::string &name) {
  const auto it = g_passwd_by_name.find(name);
  return it == g_passwd_by_name.end() ? 0 : it->second->uid;
}

static gid_t local_gid(const std::string &name) {
  const auto it = g_passwd_by_name.find(name);
  return it == g_passwd_by_name.end() ? 0 : it->second->gid;
}

/// 宿主过载判定：命中即本轮只降载、不修复。
/// @param reason 非空时写入命中原因（用于日志）
static bool host_overloaded(std::string *reason) {
  std::ifstream loadavg("/proc/loadavg");
  double load1 = 0.0;
  if (!(loadavg >> load1))
    return false;
  const long nproc = ::sysconf(_SC_NPROCESSORS_ONLN);
  if (nproc > 0 && load1 > kMaxLoadPerCpu * static_cast<double>(nproc)) {
    *reason = "load1=" + std::to_string(load1) + " > " +
              std::to_string(kMaxLoadPerCpu) + "x" + std::to_string(nproc) +
              "cpu";
    return true;
  }

  std::ifstream meminfo("/proc/meminfo");
  std::string key;
  unsigned long value = 0;
  unsigned long mem_total = 0;
  unsigned long mem_available = 0;
  while (meminfo >> key >> value) {
    if (key == "MemTotal:")
      mem_total = value;
    else if (key == "MemAvailable:")
      mem_available = value;
    std::string unit;
    std::getline(meminfo, unit);
    if (mem_total != 0 && mem_available != 0)
      break;
  }
  if (mem_total > 0 &&
      mem_available * 100 <
          static_cast<unsigned long>(kMinMemAvailablePct) * mem_total) {
    *reason = "MemAvailable=" + std::to_string(mem_available / 1024) + "MB < " +
              std::to_string(kMinMemAvailablePct) + "% of " +
              std::to_string(mem_total / 1024) + "MB";
    return true;
  }

  std::ifstream psi("/proc/pressure/memory");
  std::string psi_line;
  while (std::getline(psi, psi_line)) {
    if (psi_line.rfind("full", 0) != 0)
      continue;
    const auto pos = psi_line.find("avg10=");
    if (pos == std::string::npos)
      break;
    const double full10 = std::strtod(psi_line.c_str() + pos + 6, nullptr);
    if (full10 >= kMaxMemFullAvg10) {
      *reason = "memory PSI full avg10=" + std::to_string(full10) +
                "% >= " + std::to_string(kMaxMemFullAvg10) + "%";
      return true;
    }
    break;
  }
  return false;
}

/// 单轮 /proc/self/mountinfo 快照。
///
/// 内核把整张挂载表渲染成 ~1.1 MB 文本（5855 条），实测 slurp 28–31 ms、
/// parse 11.5 ms；旧实现每个用户各读一次（60 用户/轮 = 68 MB 文本、
/// 2.4 s），是单轮最大开销。整轮共享一次快照。
///
/// 一致性：任何 mount/umount 动作后调用 invalidate()，下一次取用重新读取。
/// 这样修复后的层数校验看到的是内核最新状态，不会用旧快照误判。
class MountinfoSnapshot {
public:
  const std::vector<core::MountinfoEntry> &get() {
    if (loaded_)
      return entries_;
    entries_.clear();
    std::ifstream mi("/proc/self/mountinfo");
    if (mi) {
      std::stringstream buf;
      buf << mi.rdbuf();
      entries_ = core::parse_mountinfo(buf.str());
    }
    loaded_ = true;
    return entries_;
  }

  /// 内核挂载表已被修改：下一次 get() 重新读取。
  void invalidate() { loaded_ = false; }

  /// 新一轮巡检开始：丢弃上一轮快照。
  void reset() {
    entries_.clear();
    loaded_ = false;
  }

private:
  std::vector<core::MountinfoEntry> entries_;
  bool loaded_{false};
};

static MountinfoSnapshot g_mountinfo;

/// 单轮 bind 源元数据缓存。
///
/// 同一份源被所有 AI 用户共享：`/usr/maxx/.bashrc` 等 7 个 dotfile 每轮
/// 各被 stat 120 次（60 用户 × 源侧 + 内容比对侧），BeeGFS 单次 stat 实测
/// 0.3–0.8 ms。源侧 stat 整轮缓存即可（源文件在同一轮 5 s 内变化的概率
/// 可忽略，下一轮重新取证）。
class SourceStatCache {
public:
  /// @return 源 stat 结果；不存在返回 nullptr（仅缓存 stat 失败事实）
  const struct stat *get(const std::string &path) {
    auto it = cache_.find(path);
    if (it != cache_.end())
      return it->second.first ? &it->second.second : nullptr;
    struct stat st = {};
    const bool ok = ::stat(path.c_str(), &st) == 0;
    const auto ins = cache_.emplace(path, std::make_pair(ok, st));
    return ins.first->second.first ? &ins.first->second.second : nullptr;
  }

  bool exists(const std::string &path) { return get(path) != nullptr; }

  void reset() { cache_.clear(); }

private:
  std::unordered_map<std::string, std::pair<bool, struct stat>> cache_;
};

static SourceStatCache g_source_stat;

/// 单轮 canonical 缓存（键 = 主用户 home + raw 配置项）。
///
/// 配置里的 raw path 只取决于主用户 home，与 AI 用户无关；旧实现为每个
/// 用户重复 weakly_canonical（每轮 3360 次 readlink，全部失败），纯浪费。
class CanonCache {
public:
  /// @param key 缓存键（主用户 home + raw 字符串）
  /// @param path 待规范化路径
  /// @return canonical 字符串（失败为空串）
  const std::string &get(const std::string &key, const fs::path &path) {
    auto it = cache_.find(key);
    if (it != cache_.end())
      return it->second;
    std::error_code ec;
    const fs::path canon = fs::weakly_canonical(path, ec);
    auto ins = cache_.emplace(key, ec ? std::string{} : canon.string());
    return ins.first->second;
  }

  void reset() { cache_.clear(); }

private:
  std::unordered_map<std::string, std::string> cache_;
};

static CanonCache g_canon_cache;

/// 进程级配置缓存：同一份 .ai-mirror.toml 一轮内被多个用户复用（主用户配置
/// 被所有用户引用，项目配置也常重复）。避免每用户重复解析 TOML 与重复输出
/// key 探测日志。迁移与一致性检查共用同一份缓存。
static std::unordered_map<std::string, core::Config> g_config_cache;

/// Refresh .am_status after a repair.  No-op in dry-run mode (writing state
/// is a side effect; dry-run must leave the system untouched).
static bool persist_state(const std::string &username, const fs::path &home_dir,
                          const std::string &prefix) {
  if (g_dry_run) {
    utils::get_logger()->info("[dry-run] would refresh .am_status for {}",
                              username);
    return true;
  }
  return core::UserManager::update_state_mounts(username, home_dir, prefix);
}

/// Lazy detach one mount layer.  Returns true when the layer is gone
/// afterwards (including the already-gone case).
static bool do_umount(const fs::path &target) {
  auto logger = utils::get_logger();
  if (g_dry_run) {
    logger->info("[dry-run] umount -l {}", target.string());
    return true;
  }
  if (g_repair_actions >= kMaxRepairActionsPerCycle) {
    logger->debug("repair budget {}/{} reached, defer umount {}",
                  g_repair_actions, kMaxRepairActionsPerCycle, target.string());
    return false;
  }
  ++g_repair_actions;
  std::string err;
  if (core::lazy_umount(target.string(), &err)) {
    g_mountinfo.invalidate();
    return true;
  }
  logger->error("  lazy umount failed: {} ({})", target.string(), err);
  return false;
}

/// 拆掉 target 上全部挂载层，返回剩余层数（0 = 已清空）。
/// 终止性：每轮成功即剥离一层，max_layers 为进入时观测层数，故最多
/// max_layers 轮；剥离结果由 core::mount_layer_count 复核，残留即失败。
/// @param umount_failed 输出：是否出现真实剥离失败（预算耗尽的正常降载不算）
static int detach_all_layers(const std::string &target, int max_layers,
                             bool *umount_failed = nullptr) {
  if (umount_failed != nullptr)
    *umount_failed = false;
  for (int i = 0; i < max_layers; ++i) {
    if (!do_umount(target)) {
      // 预算耗尽属正常降载，由调用方按 defer 记录；其余失败才是真故障。
      if (umount_failed != nullptr && !repair_budget_exhausted())
        *umount_failed = true;
      break;
    }
  }
  if (g_dry_run)
    return 0; // 干跑不触碰内核，也不校验层数
  return core::mount_layer_count(target);
}

/// 判断 target 与 bind 源的内容是否等价（大小 + mtime）。
///
/// 空文件按等价处理：0 字节没有内容可陈旧。BeeGFS 的 bind 层不保证继承
/// mtime（同 inode 也会出现不同 mtime），若按 mtime 判定，`.hushlogin` 这类
/// 空文件每轮都被判「不一致」，在不可剥离的残留层上反复重建，层数无界增长
/// （2026-12-09 实测 `dev/pylib/crpyto_module/.hushlogin` 叠到 3 层）。
static bool same_file_meta(const fs::path &a, const fs::path &b) {
  // a 恒为 bind 源（所有用户共享，整轮缓存）；b 为目标，逐个 stat。
  const struct stat *sa = g_source_stat.get(a.string());
  struct stat sb;
  if (sa == nullptr || ::stat(b.c_str(), &sb) != 0)
    return false;
  if (sa->st_size != sb.st_size)
    return false;
  return sa->st_size == 0 || sa->st_mtime == sb.st_mtime;
}

/// 统计 target 上的挂载层数与其中 root 标记为 `//deleted` 的陈旧层数。
/// 文件级 bind 的源 inode 被替换后，内核把旧层 root 记为 `<path>//deleted`；
/// 该层仍留在 mountinfo，但路径解析已不指向它，umount2 只返回 EINVAL/ENOENT，
/// 按路径无法剥离（只能靠重启或 namespace 回收）。
/// @param target 挂载点路径
/// @param deleted 输出陈旧层数（非空时写入）
/// @return 该路径的挂载总层数
static int count_layers(const std::string &target, int *deleted) {
  if (deleted != nullptr)
    *deleted = 0;
  constexpr std::string_view kDeletedMark = "//deleted";
  int total = 0;
  for (const auto &e : g_mountinfo.get()) {
    if (e.target != target)
      continue;
    ++total;
    if (deleted != nullptr && e.root.size() >= kDeletedMark.size() &&
        e.root.compare(e.root.size() - kDeletedMark.size(), kDeletedMark.size(),
                       kDeletedMark) == 0) {
      ++(*deleted);
    }
  }
  return total;
}

/// Bind `source` onto `target` and restore the configured mode.
/// The caller is responsible for removing the old layer first — layering a
/// bind on top of an existing one is what produced 58 redundant layers on
/// 98.7 (see plan/20261208_mount-overload.md P0-4).
static bool do_bind_mount(const fs::path &source, const fs::path &target,
                          bool read_only) {
  auto logger = utils::get_logger();
  if (g_dry_run) {
    logger->info("[dry-run] mount --bind {} -> {}{}", source.string(),
                 target.string(), read_only ? " (ro)" : " (rw)");
    return true;
  }
  if (g_repair_actions >= kMaxRepairActionsPerCycle) {
    logger->debug("repair budget {}/{} reached, defer bind {} -> {}",
                  g_repair_actions, kMaxRepairActionsPerCycle, source.string(),
                  target.string());
    return false;
  }
  ++g_repair_actions;

  // Ensure target file exists — lazy umount may have freed the mount point
  // dentry on distributed filesystems (BeeGFS), causing mount --bind to fail
  // with ENOENT.  Use direct open() (touch is not in exec_safe whitelist).
  int touch_fd = ::open(target.c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW, 0644);
  if (touch_fd >= 0)
    ::close(touch_fd);

  auto bind =
      utils::exec_safe({"mount", "--bind", source.string(), target.string()});
  if (bind.exit_code != 0) {
    logger->error("  remount FAILED: {} -> {} - {}", source.string(),
                  target.string(), bind.stderr_output);
    return false;
  }

  // mount --bind 已改变内核挂载表：快照失效，下一次校验重新读取。
  g_mountinfo.invalidate();

  // mount --bind defaults to rw; restore the configured mode so a repaired
  // read-only mount never silently becomes writable.
  if (read_only) {
    auto remount =
        utils::exec_safe({"mount", "-o", "remount,bind,ro", target.string()});
    if (remount.exit_code != 0) {
      // Restoring ro failed: the mount stays writable, i.e. the read-only
      // guarantee is lost — a real fault, not a tolerated degradation.
      logger->error("  remount ro failed: {} - {}", target.string(),
                    remount.stderr_output);
      return false;
    }
  }

  return true;
}

/// safe_remount 的结果：done=已重建；already_valid=内容已与源一致、未做动作；
/// failed=重建失败。
enum class RemountResult { done, already_valid, failed };

/// Safely remount a stale bind mount.
/// 1. Lazy umount (detaches from namespace, keeps alive for open fds)
/// 2. Bind mount with current source
///
/// Safe under all conditions:
/// - Lazy umount never blocks and never fails on stale mounts (kernel drops
///   the mount reference, old inode kept alive for processes with open fds)
/// - New bind mount creates a fresh mapping to the current source inode
/// - Processes with old fds continue accessing old data (standard Linux
///   lazy-umount semantics, no data-loss risk)
static RemountResult safe_remount(const fs::path &source,
                                  const fs::path &target, bool read_only) {
  // 先确认旧层已全部剥离再 bind：只要残留一层，新 bind 就是叠层（P0-4 的
  // 根因）。但有两类层按路径剥离不掉：源 inode 被替换后内核保留的
  // `//deleted` 层，以及挂载钉在已解链 dentry 上的层（路径已解析不到该挂载，
  // umount2 恒返回 EINVAL，被 lazy_umount 当作已卸载）。对这类残留层只能在
  // 其上重建一层：内容立即恢复，残留层占 1 个 mount unit，重启后回收。
  //
  // target 内容已与源一致（空文件按等价处理，见 same_file_meta）时直接跳过
  // 重建，否则每轮都会在残留层上继续叠层（2026-12-09 实测：collapse 拆掉有效
  // 层后 target 退回 0 字节，Layer 0 每轮重复重建）。
  const std::string tgt = target.string();
  int dead = 0;
  const int total = count_layers(tgt, &dead);
  if (total > 0 && same_file_meta(source, target)) {
    utils::get_logger()->debug("  keep existing layer (content matches source, "
                               "total={}, deleted={}): {}",
                               total, dead, tgt);
    return RemountResult::already_valid;
  }
  const int remaining = detach_all_layers(tgt, total);
  if (!do_bind_mount(source, target, read_only))
    return RemountResult::failed;
  if (remaining != 0) {
    // [log-review] warn:降级自error——残留层不可剥离，但已在其上重建有效
    // 挂载保证内容正确，不阻断整轮巡检。
    utils::get_logger()->warn(
        "  rebound over {} unremovable layer(s) (deleted={}): {}", remaining,
        dead, tgt);
  }
  return RemountResult::done;
}

/// Expand a raw [mount].paths / write_paths entry against the MAIN USER's home
/// and map it onto an AI user home, mirroring PathResolver::to_ai_user_path.
///
/// The raw strings are required because ConfigParser::load() expands "~" with
/// utils::get_effective_home(), which is /root for this root process — using
/// Config::mount.paths here would produce /root/.bashrc for every entry.
///
/// @return target path -> read_only (explicit write_paths entries win)
static std::unordered_map<std::string, bool>
configured_targets(const core::Config &cfg, const std::string &main_user,
                   const fs::path &ai_home) {
  std::unordered_map<std::string, bool> out;
  const std::string main_home = local_home(main_user);
  if (main_home.empty() || ai_home.empty())
    return out;

  auto strip_slash = [](std::string s) {
    while (s.size() > 1 && s.back() == '/')
      s.pop_back();
    return s;
  };
  const std::string main_key = strip_slash(main_home);
  const std::string ai_key = strip_slash(ai_home.string());

  auto add = [&](const std::string &raw, bool read_only) {
    fs::path expanded = fs::path(raw);
    if (raw == "~") {
      expanded = fs::path(main_home);
    } else if (raw.rfind("~/", 0) == 0) {
      expanded = fs::path(main_home) / raw.substr(2);
    }
    // canonical 结果只取决于主用户 home 与 raw 字符串，与 AI 用户无关：
    // 整轮缓存，避免每用户重复 weakly_canonical（每轮 3360 次失败 readlink）。
    const std::string &canon =
        g_canon_cache.get(main_key + "\n" + raw, expanded);
    if (canon.empty())
      return;
    std::string key = strip_slash(canon);

    // Source under the main user's home mirrors onto the ai-user home;
    // anything else is exposed at its own absolute path.
    std::string target = key;
    if (key == main_key) {
      target = ai_key;
    } else if (key.size() > main_key.size() &&
               key.compare(0, main_key.size(), main_key) == 0 &&
               key[main_key.size()] == '/') {
      target = ai_key + key.substr(main_key.size());
    }
    auto it = out.find(target);
    if (it == out.end()) {
      out.emplace(target, read_only);
    } else if (!read_only) {
      it->second = false;
    }
  };

  for (const auto &raw : cfg.mount.raw_paths)
    add(raw, true);
  for (const auto &raw : cfg.mount.raw_write_paths)
    add(raw, false);
  return out;
}

/// 共享只读视图的单用户迁移计划（issue 3c0ef406）。
///
/// 只取 `[mount].paths`（只读项）：同源出现在 `write_paths` 时按可写处理，
/// 不共享。源无法映射到主用户 home 之下时跳过（保留每实体 bind）。
struct SharedPlanItem {
  core::SharedEntry entry;
  std::string target_key;
};

static std::vector<SharedPlanItem>
shared_plan_for_user(const core::Config &cfg, const std::string &main_user,
                     const fs::path &ai_home) {
  std::vector<SharedPlanItem> out;
  if (cfg.mount.raw_paths.empty() || ai_home.empty())
    return out;
  const std::string main_home = local_home(main_user);
  if (main_home.empty())
    return out;
  core::SharedHome view(cfg.mount.shared_root, main_home);
  if (!view.enabled())
    return out;

  auto expand = [&](const std::string &raw) -> fs::path {
    if (raw == "~")
      return fs::path(main_home);
    if (raw.rfind("~/", 0) == 0)
      return fs::path(main_home) / raw.substr(2);
    return fs::path(raw);
  };
  std::unordered_set<std::string> writable;
  for (const auto &raw : cfg.mount.raw_write_paths) {
    const std::string &canon =
        g_canon_cache.get(main_home + "\n" + raw, expand(raw));
    if (!canon.empty())
      writable.insert(canon);
  }
  std::unordered_set<std::string> seen;
  for (const auto &raw : cfg.mount.raw_paths) {
    const std::string &canon =
        g_canon_cache.get(main_home + "\n" + raw, expand(raw));
    if (canon.empty() || writable.count(canon) != 0)
      continue;
    if (!seen.insert(canon).second)
      continue;
    const fs::path source(canon);
    const fs::path sp = view.share_path_for(source);
    if (sp.empty())
      continue;
    SharedPlanItem item;
    item.entry.source = source;
    item.entry.share_path = sp;
    item.entry.link_path =
        ai_home / fs::path(canon).lexically_relative(main_home);
    item.entry.home = ai_home;
    item.target_key = item.entry.link_path.string();
    out.push_back(std::move(item));
  }
  return out;
}

/// 计算 copy_files 条目相对主用户 home 的路径。
/// 不复用 fs::relative（内含 weakly_canonical，按用户重复调用会放大到
/// 每轮 1800 次元数据查询）；这里只做前缀匹配，越界返回空。
static fs::path copy_relative(const std::string &raw,
                              const std::string &main_home) {
  std::string rel;
  if (raw == "~")
    return {};
  if (raw.rfind("~/", 0) == 0) {
    rel = raw.substr(2);
  } else {
    std::string home = main_home;
    while (home.size() > 1 && home.back() == '/')
      home.pop_back();
    if (raw.size() > home.size() && raw.compare(0, home.size(), home) == 0 &&
        raw[home.size()] == '/') {
      rel = raw.substr(home.size() + 1);
    } else {
      return {};
    }
  }
  if (rel.empty() || rel.front() == '/')
    return {};
  fs::path p(rel);
  for (const auto &part : p) {
    if (part == "..")
      return {};
  }
  return p;
}

/// 共享视图是否已就绪：本路径恰好 1 层、只读、且源未解链。
/// 用本轮 mountinfo 快照判定（不重读 /proc），避免每用户重复整表解析。
static bool shared_mount_ready(const fs::path &share_path) {
  int layers = 0;
  bool ro = true;
  std::string key = share_path.string();
  for (const auto &e : g_mountinfo.get()) {
    if (e.target != key)
      continue;
    ++layers;
    if (!core::has_mount_option(e.options, "ro"))
      ro = false;
    std::string root = e.root;
    if (core::strip_deleted_bind_marker(root))
      return false;
  }
  return layers == 1 && ro;
}

/// Check if a path has a readable .am_status file.
/// Uses std::error_code overload to avoid throwing filesystem_error on NFS
/// root_squash.
static bool has_status_file(const fs::path &home_dir) {
  std::error_code ec;
  return fs::exists(home_dir / ".am_status", ec);
}

/// Read /proc/self/mountinfo for bind mounts under the given home directory.
/// Unlike /proc/mounts, mountinfo preserves the real source path for bind
/// mounts even on virtual filesystems like BeeGFS (where /proc/mounts shows
/// only "beegfs_nodev" with no path).
///
/// Source reconstruction uses the mount point of the same device whose root is
/// "/" (core::bind_source_of), NOT the parent mount.  Using the parent mount is
/// the historical bug that produced non-existent sources such as
/// "/home/usr/maxx/.gitconfig" for BeeGFS binds under /home.
static std::vector<core::MountEntry>
read_mountinfo_for_user(const fs::path &home_dir) {
  std::vector<core::MountEntry> entries;
  const auto &all = g_mountinfo.get();
  if (all.empty())
    return entries;

  const std::string home = home_dir.string();
  for (const auto &e : all) {
    // Skip full filesystem mounts (root == "/"), keep bind mounts only.
    if (e.root == "/")
      continue;
    if (e.target.compare(0, home.size(), home) != 0)
      continue;
    if (e.target.size() <= home.size())
      continue;

    std::string abs_source = core::bind_source_of(all, e);
    if (abs_source.empty())
      continue;
    // Kernel marks an unlinked bind source with a trailing "//deleted".
    core::strip_deleted_bind_marker(abs_source);

    core::MountEntry me;
    me.source = fs::path(abs_source);
    me.target = fs::path(e.target);
    me.fstype = e.fstype;
    me.read_only = core::has_mount_option(e.options, "ro");
    me.active = true;
    entries.push_back(std::move(me));
  }

  return entries;
}

/// Build MountInfo from MountEntry by stat-ing the source.
/// For virtual device names (beegfs_nodev, tmpfs, proc, etc.), source is not
/// a real path — skip source stat to avoid ::stat() on a pseudo-device name.
static core::MountInfo mount_entry_to_info(const core::MountEntry &me) {
  core::MountInfo mi;
  mi.source = me.source.string();
  mi.target = me.target.string();
  mi.fstype = me.fstype;
  mi.read_only = me.read_only;
  // Virtual filesystems (proc, tmpfs, beegfs_nodev, etc.) have no real
  // device backing.  Uses fstype when available, falls back to source
  // heuristic for backward compat.
  if (!ai_mirror::core::is_virtual_source(mi.source, mi.fstype)) {
    if (const struct stat *st = g_source_stat.get(me.source.string())) {
      mi.source_stat.ino = st->st_ino;
      mi.source_stat.dev = st->st_dev;
      mi.source_stat.mode = st->st_mode;
      mi.source_stat.uid = st->st_uid;
      mi.source_stat.gid = st->st_gid;
      mi.source_stat.size = st->st_size;
      mi.source_stat.mtime = st->st_mtime;
    }
  }
  return mi;
}

/// Check if a mount target is still alive by stat(2) on the target.
/// A bind mount becomes stale when its source is deleted, making the target
/// inaccessible. We do NOT compare inode/device numbers (see health_check in
/// graft.cpp for details on BeeGFS false-positive avoidance).
static bool is_mount_alive(const fs::path &target) {
  struct stat st;
  return ::stat(target.c_str(), &st) == 0;
}

/// Check if a mount source still exists via stat(2).
static bool source_exists(const fs::path &source) {
  return g_source_stat.exists(source.string());
}

/// 一次性权限状态台账的指纹：主用户 + UID + 期望组列表。
/// 任一变化（换主用户、改 [ai-user] groups、账号重建换了 UID）都需要重新
/// 执行一次组核对/ACL/锁定，因此必须进指纹。
static std::string enforce_fingerprint(const std::string &main_user, uid_t uid,
                                       const std::vector<std::string> &groups) {
  std::string fp = main_user + "|" + std::to_string(uid);
  for (const auto &g : groups)
    fp += "|" + g;
  return fp;
}

// ---------------------------------------------------------------------------
// Cycle / resident daemon
// ---------------------------------------------------------------------------

// 常驻进程自身调度（2026-12-11 用户指令：只保留一个后台维护进程，不再用
// timer + oneshot 两个 unit）。周期沿用原 OnCalendar=*:0/5 的 300s 与
// RandomizedDelaySec=30 的多节点错峰；单轮预算链路不变：
// 90s(分片) < 120s(看门狗) < 300s(周期)。
static constexpr int kCyclePeriodSec = 300;
static constexpr int kCycleJitterSec = 30;

/// 关闭分片（--all）。文件级开关：原实现每轮重扫 argv，常驻模式下改由
/// main 解析一次。
static bool g_sweep_all = false;

/// 读取 key=value 戳文件；文件不存在或不可读返回 false（调用方按缺数据跳过）。
static bool read_stamp_file(const fs::path &path, core::StampFields *fields) {
  std::ifstream in(path);
  if (!in)
    return false;
  std::stringstream buffer;
  buffer << in.rdbuf();
  *fields = core::parse_stamp(buffer.str());
  return true;
}

/// 每轮巡检收尾执行一次部署收敛检查（issue 1268fc31）。
///
/// 判定链：本机安装戳存在 → 取其 build/build_dir/release_dir → 读共享构建戳 →
/// 两侧 build 不同才 drift。任一环节缺数据即 debug 跳过，不猜测、不触发。
/// 触发失败只记录，下一轮自动重试（不引入次数上限）。
static void check_deploy_convergence() {
  auto logger = utils::get_logger();
  if (g_no_deploy_converge) {
    logger->debug("deploy converge: disabled by --no-deploy-converge");
    return;
  }

  std::array<char, 256> host_buf{};
  if (::gethostname(host_buf.data(), host_buf.size() - 1) != 0) {
    logger->warn("deploy converge: gethostname failed: {}",
                 std::strerror(errno));
    return;
  }
  const std::string hostname(host_buf.data());
  const auto stamp_path = core::deploy_stamp_path(kDeployDataDir, hostname);
  if (!stamp_path) {
    logger->warn("deploy converge: unusable hostname '{}'", hostname);
    return;
  }

  core::StampFields installed;
  if (!read_stamp_file(*stamp_path, &installed)) {
    // 首次上线本特性的节点还没有安装戳：无法判定已装版本，跳过等下次安装。
    logger->debug("deploy converge: no installed stamp {} (bootstrap, skip)",
                  stamp_path->string());
    return;
  }
  const auto installed_build = installed.find("build");
  const auto build_dir = installed.find("build_dir");
  const auto release_dir = installed.find("release_dir");
  if (installed_build == installed.end() || build_dir == installed.end() ||
      release_dir == installed.end() || installed_build->second.empty() ||
      build_dir->second.empty() || release_dir->second.empty()) {
    logger->warn("deploy converge: incomplete installed stamp {}",
                 stamp_path->string());
    return;
  }

  const fs::path build_stamp_path =
      fs::path(build_dir->second) / ".build-stamp";
  core::StampFields artifact;
  if (!read_stamp_file(build_stamp_path, &artifact)) {
    logger->debug("deploy converge: no build stamp {} (shared build not ready)",
                  build_stamp_path.string());
    return;
  }
  const auto expected_build = artifact.find("build");
  if (expected_build == artifact.end() || expected_build->second.empty()) {
    logger->warn("deploy converge: build stamp {} has no build field",
                 build_stamp_path.string());
    return;
  }

  if (!core::deploy_drift(expected_build->second, installed_build->second)) {
    logger->debug("deploy converge: up to date build={}",
                  installed_build->second);
    return;
  }
  logger->info("deploy converge: drift=yes expected={} installed={}",
               expected_build->second, installed_build->second);

  if (g_dry_run) {
    logger->info("deploy converge: would trigger install.sh --deploy-only in "
                 "{}",
                 release_dir->second);
    return;
  }
  if (!g_daemon_mode) {
    // 一次性运行只做只读报告：部署会重启本服务，单次调用链不等它完成。
    logger->info("deploy converge: single-shot run, not triggering");
    return;
  }

  std::string error;
  const auto argv = core::build_deploy_converge_argv(
      release_dir->second, kDeployUnit, kDeployLog, &error);
  if (argv.empty()) {
    logger->warn("deploy converge: cannot build systemd-run argv: {}", error);
    return;
  }
  // 固定 unit 名互斥：先查一次是否已在运行，避免每轮 drift 都撞一次
  // "already loaded" 并把它记成 warning（2026-12-11 实测 10:05/10:25 各一次）。
  // 只读查询，不改变任何状态。
  {
    const auto active = utils::exec_safe(
        "systemctl", {"systemctl", "is-active", "--quiet", kDeployUnit}, 5);
    if (!active.timed_out && active.exit_code == 0) {
      logger->info("deploy converge: previous deployment still running in {}, "
                   "skip",
                   kDeployUnit);
      return;
    }
  }
  const auto result = utils::exec_safe("systemd-run", argv, 60);
  if (result.timed_out) {
    logger->warn("deploy converge: systemd-run timed out");
    return;
  }
  if (result.exit_code != 0) {
    const bool already_loaded =
        result.stderr_output.find("already exists") != std::string::npos ||
        result.stderr_output.find("already loaded") != std::string::npos ||
        result.stderr_output.find("already active") != std::string::npos;
    if (already_loaded) {
      // 固定 unit 名互斥：上一轮触发的部署仍在执行，属正常节流。
      logger->info("deploy converge: previous deployment still running, skip");
    } else {
      logger->warn("deploy converge: systemd-run failed (exit {}): {}",
                   result.exit_code, result.stderr_output);
    }
    return;
  }
  logger->info("deploy converge: triggered install.sh --deploy-only in unit {}",
               kDeployUnit);
}

static void print_usage(const char *argv0) {
  std::cout
      << "Usage: " << argv0
      << " [--daemon] [--verbose] [--all] [--dry-run] "
         "[--reset-breaker] [--force] [--restore-bind] "
         "[--no-deploy-converge]\n"
      << "  (default)        run one maintenance cycle and exit\n"
      << "  --daemon         resident mode: one cycle now, then every "
      << kCyclePeriodSec << "s\n"
      << "  --verbose        per-path drift details (debug level)\n"
      << "  --all            scan every AI user in this cycle "
         "(disable sharding)\n"
      << "  --dry-run        report planned repairs only (non-root ok)\n"
      << "  --reset-breaker  clear the failure breaker, then run\n"
      << "  --force          ignore the host-overload gate this cycle\n"
      << "  --restore-bind   roll the shared-ro view back to per-user "
         "bind mounts\n"
      << "  --no-deploy-converge  do not trigger install.sh --deploy-only "
         "on build drift\n";
}

/// 执行一轮巡检。返回进程语义退出码（0 正常/退让，2 非 root，3 预算超时）；
/// 常驻模式忽略返回值，按周期继续下一轮。
static int run_maintenance_cycle(bool verbose, bool force, bool restore_bind) {
  auto logger = utils::get_logger();
  g_repair_actions = 0;

  // 单实例 + 熔断 + 宿主压力门禁（2026-12-11 用户指令：先降载与限额，
  // 再修复；自愈不得以重启节点为默认手段）。三者都只做退让，不做修复：
  // 命中即直接 return 0，本轮不产生任何挂载/状态变更。
  if (!g_dry_run) {
    if (!acquire_instance_lock()) {
      logger->warn("another am-mount-watch holds {} (likely stuck in D "
                   "state); skipping this cycle",
                   kInstanceLockPath);
      return 0;
    }
    const int failures = breaker_read();
    if (failures >= kBreakerThreshold) {
      std::error_code bec;
      const auto last = fs::last_write_time(kBreakerPath, bec);
      long cooldown_left = static_cast<long>(kBreakerCooldownSec);
      if (!bec) {
        const auto age = std::chrono::duration_cast<std::chrono::seconds>(
                             fs::file_time_type::clock::now() - last)
                             .count();
        cooldown_left = static_cast<long>(kBreakerCooldownSec) - age;
      }
      if (cooldown_left > 0) {
        logger->error("failure breaker open: {} consecutive failed cycle(s), "
                      "cooldown {}s remaining; skipping (use --reset-breaker "
                      "to force)",
                      failures, cooldown_left);
        return 0;
      }
      logger->warn("failure breaker cooldown elapsed after {} failure(s); "
                   "resuming cycle",
                   failures);
      breaker_reset();
    }
    std::string overload_reason;
    if (!force && host_overloaded(&overload_reason)) {
      logger->warn("host overloaded ({}); skipping repair this cycle to "
                   "avoid adding load",
                   overload_reason);
      return 0;
    }
  }
  g_cycle_done = false;
  if (!g_dry_run)
    start_cycle_watchdog();

  logger->info("am-mount-watch starting");

  // Load optional system config for prefix.
  // The mount_watch binary runs as root (systemd), so we look for the config
  // in the system-wide install location only. We no longer scan main user
  // home directories for .ai-mirror.toml (NFS root_squash crash risk).
  core::Config config;
  std::string prefix = "i";
  {
    fs::path system_cfg("/etc/ai-mirror/config.toml");
    std::error_code ec;
    if (fs::exists(system_cfg, ec)) {
      // ConfigParser::load 内部已捕获 TOML 异常并写入 load_error，调用方
      // 无需 try/catch；按 loaded 判定即可。
      config = core::ConfigParser::load(system_cfg);
      prefix = config.user.prefix.empty() ? "i" : config.user.prefix;
      if (config.loaded) {
        logger->info("Loaded system config from {}", system_cfg.string());
      } else {
        logger->warn("Failed to parse system config {}, using defaults: {}",
                     system_cfg.string(), config.load_error);
      }
    } else {
      config = core::ConfigParser::load_default();
      prefix = config.user.prefix.empty() ? "i" : config.user.prefix;
      logger->info(
          "No system config at {}, using defaults (prefix={}, groups={})",
          system_cfg.string(), prefix,
          config.ai_user.groups.empty() ? "(none)" : config.ai_user.groups[0]);
    }
  }

  // Discover AI users from the local /etc/passwd snapshot (no NSS/D-Bus).
  // Any user with a readable $HOME/.am_status is treated as an AI user.
  // This replaces the old naming-convention + prefix approach.
  std::vector<std::pair<std::string, fs::path>> ai_users; // username, home_dir
  int status_file_found = 0;
  {
    load_local_passwd();
    for (const auto &u : g_passwd_users) {
      if (u.home.empty() || u.home == "/" || u.home == "/root")
        continue;
      // Check for .am_status (NFS-safe: uses error_code)
      if (has_status_file(u.home)) {
        ai_users.emplace_back(u.name, fs::path(u.home));
        status_file_found++;
        if (status_file_found <= 3) {
          logger->debug("  found AI user: {} (home: {})", u.name, u.home);
        }
      }
    }
  }
  logger->info("passwd scan: {} entries, {} with .am_status",
               g_passwd_users.size(), status_file_found);

  if (ai_users.empty()) {
    logger->info("No AI users found (no .am_status files found)");
    g_cycle_done = true;
    if (!g_dry_run)
      breaker_reset();
    return 0;
  }
  logger->info("Found {} AI user(s) via .am_status", ai_users.size());

  // 分片状态：游标在循环真正结束后才推进，所以中途被时间预算打断也不会
  // 跳过节拍内的用户（跳过 = 永不覆盖）。
  fs::path shard_cursor_path;
  std::size_t shard_cursor = 0;
  std::size_t shard_total = 0;
  std::size_t shard_processed = 0;
  bool sharded = false;
  std::chrono::steady_clock::time_point shard_deadline{};

  // ---------------------------------------------------------------------
  // 分片巡检（P0-5）：单轮耗时必须远小于巡检周期
  //
  // 全量一轮 = 每用户 (读状态 + 逐 target 比对 + 必要 mount/umount)。
  // 595 个沙箱时一轮超过 5 min 周期，进程会被杀在半路，游标不推进则永远
  // 覆盖不到全集（积压只增不减，98.7 实测）。
  // 因此按固定分片推进并把游标持久化：每轮处理 shard 个用户，
  // (cursor + shard) % total 递增，保证有限轮次覆盖全集。
  // 判据是确定性事实（用户数、游标），不是活跃度阈值。
  // --all 关闭分片（手动全量巡检用）。
  // ---------------------------------------------------------------------
  {
    // 2026-12-10：分片 60 → 30。单轮耗时与用户数线性相关（mountinfo 快照
    // 与源 stat 缓存已把固定开销摊平），30 用户/轮把自身 CPU 再减半；
    // 全量周期 601 用户 ≈ 20 轮 × 5 min ≈ 100 min，仍满足巡检时效。
    constexpr std::size_t kDefaultShard = 30;
    shard_cursor_path = fs::path("/var/lib/ai-mirror/mount-watch.cursor");
    if (g_sweep_all) {
      logger->info("Sharding disabled (--all): scanning {} users",
                   ai_users.size());
    } else if (ai_users.size() > kDefaultShard) {
      // 固定顺序是游标正确推进的前提（passwd 顺序会随账号增删漂移）
      std::sort(ai_users.begin(), ai_users.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
      {
        std::ifstream in(shard_cursor_path);
        if (in) {
          in >> shard_cursor;
          if (in.fail())
            shard_cursor = 0;
        }
      }
      shard_total = ai_users.size();
      shard_cursor %= shard_total;
      const std::size_t take = std::min(kDefaultShard, shard_total);
      std::vector<std::pair<std::string, fs::path>> shard;
      shard.reserve(take);
      for (std::size_t i = 0; i < take; ++i) {
        shard.push_back(ai_users[(shard_cursor + i) % shard_total]);
      }
      logger->info("Sharding: users [{}, +{}) of {} ({} scheduled this cycle)",
                   shard_cursor, take, shard_total, shard.size());
      // 时间预算必须小于单轮预算与巡检周期，否则进程仍会被杀在半路、
      // 游标停在中间。90s(分片) < 120s(单轮预算看门狗) < 300s(周期，
      // 由常驻进程自身调度，见 run_daemon)。
      shard_deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(90);
      sharded = true;
      ai_users = std::move(shard);
    }
  }

  // Per-cycle counters.  The summary line is the machine-checkable evidence
  // used by the logind-starvation regression (issue 9fa55bf5):
  // `linger_disable_calls=0` proves no D-Bus round-trip is made for users
  // whose /var/lib/systemd/linger marker is absent.
  struct CycleStats {
    int linger_disable_calls{0};
    int linger_disabled{0};
    int drift_users{0};
    std::size_t drift_missing{0};
    std::size_t drift_mode_changed{0};
    // P0 清理计数（plan/20261208_mount-overload.md）
    int repaired{0};        ///< mounts remounted from an authoritative source
    int dup_collapsed{0};   ///< stacked targets collapsed to a single layer
    int pruned{0};          ///< config-external home-root mounts removed
    int unrecoverable{0};   ///< stale mounts dropped for lack of any source
    int shared_migrated{0}; ///< per-entity mounts replaced by shared-view links
    int files_copied{0};    ///< copy_files 复制/更新次数
    int orphan_dropins_pruned{0}; ///< 已删账号的 user@ 锁定 drop-in 回收数
  } stats;
  const auto cycle_start = std::chrono::steady_clock::now();

  // 单轮快照/缓存：mountinfo（整表 ~1.1 MB，逐用户重读是最大开销）、
  // bind 源元数据（同一源被所有用户共享）、配置 raw path 的 canonical 结果。
  // 每轮开始清空；mount/umount 动作会单独让 mountinfo 失效。
  g_mountinfo.reset();
  g_source_stat.reset();
  g_canon_cache.reset();

  // /tmp 是 tmpfs（重启即清空 ACL），且 AI 用户可能自助改回，故 ACL 不能
  // 落台账永久跳过。这里每轮读一次权威 ACL（1 次 getfacl，605 条条目，
  // 实测 ~0.1 s），只对缺失或非 r-x 的用户执行 setfacl；读不到时不假设
  // 状态，退回逐用户设置（原行为）。
  //
  // 2026-12-10 修复：getfacl 曾不在 exec_safe 白名单，快照恒为空、每个用户
  // 每轮都 setfacl 并把整张 605 条 ACL 重写一遍；现已在白名单注册，快照
  // 不可用时输出 warn（含原因）而不是静默退化。
  std::unordered_set<std::string> tmp_acl_ready;
  bool tmp_acl_known = false;
  if (!g_dry_run) {
    auto acl = utils::exec_safe("getfacl", {"getfacl", "-p", "/tmp"}, 5);
    if (acl.exit_code == 0) {
      tmp_acl_known = true;
      const std::string user_prefix = "user:";
      std::istringstream lines(acl.stdout_output);
      std::string line;
      while (std::getline(lines, line)) {
        if (line.rfind(user_prefix, 0) != 0)
          continue;
        const auto sep = line.find(':', user_prefix.size());
        if (sep == std::string::npos)
          continue;
        std::string perms = line.substr(sep + 1);
        const auto tab = perms.find('\t'); // 去掉 "#effective:" 注释
        if (tab != std::string::npos)
          perms.resize(tab);
        if (perms != "r-x")
          continue;
        std::string name =
            line.substr(user_prefix.size(), sep - user_prefix.size());
        // getfacl 对 passwd 解析不到的 UID 打印数字条目；按 UID 反查用户名，
        // 否则该条目永远匹配不上用户，setfacl 每轮重写整张 ACL。
        // （实测 /tmp ACL：599 条名字条目 + 5 条数字条目。）
        const bool numeric =
            !name.empty() &&
            std::all_of(name.begin(), name.end(),
                        [](unsigned char c) { return c >= '0' && c <= '9'; });
        if (numeric) {
          errno = 0;
          char *end = nullptr;
          const unsigned long uid = std::strtoul(name.c_str(), &end, 10);
          if (errno == 0 && end != nullptr && *end == '\0' &&
              uid <= std::numeric_limits<uid_t>::max()) {
            const auto uit = g_passwd_name_by_uid.find(static_cast<uid_t>(uid));
            if (uit != g_passwd_name_by_uid.end())
              name = uit->second;
          }
        }
        tmp_acl_ready.insert(std::move(name));
      }
    } else {
      // [log-review] warn:降级——ACL 快照不可用时不能假设 ACL 已就绪，退回
      // 逐用户 setfacl（每用户重写整张 ACL），下一轮重试；如实输出原因。
      logger->warn("  /tmp ACL snapshot unavailable ({}), falling back to "
                   "per-user setfacl",
                   acl.stderr_output);
    }
  }

  // 每用户的一次性权限状态（组核对 / /tmp ACL / systemd --user 锁定 /
  // linger）落台账：指纹不变即整段跳过，避免每轮重复 pkill 与 setfacl。
  // 台账只记录本工具已做过什么，不做每轮全量权限巡检（2026-12-09 用户
  // 原则：定时任务职责是把自身 CPU 占用降到最低）。
  const fs::path enforce_ledger_path =
      fs::path("/var/lib/ai-mirror/mount-watch-enforce.tsv");
  std::unordered_map<std::string, std::string> enforce_ledger;
  bool enforce_ledger_dirty = false;
  {
    std::ifstream in(enforce_ledger_path);
    std::string line;
    while (std::getline(in, line)) {
      const auto tab = line.find('\t');
      if (tab == std::string::npos)
        continue;
      enforce_ledger.emplace(line.substr(0, tab), line.substr(tab + 1));
    }
  }

  // linger 标记目录整体不可读时，is_linger_enabled() 按保守策略对每个用户
  // 返回 true，会退化成逐用户串行 D-Bus 调用（issue 20261211_100134 的
  // 39–43 分钟成因）。目录可用性每轮只判一次；不可用则本轮跳过 linger
  // 执行，下轮重试，避免把观测失败放大成 login1 压力。
  const bool linger_state_ok = core::linger_state_available();
  if (!linger_state_ok) {
    // [log-review] warn：只影响一轮 linger 压制，不影响挂载巡检
    logger->warn("linger state dir {} unavailable; skipping disable-linger "
                 "this cycle (retry next cycle)",
                 std::string(core::kLingerStateDir));
  }

  // 预算推迟只在一轮里提示一次：预算耗尽后每个用户都记一行会淹没日志。
  bool prune_budget_logged = false;
  for (const auto &[username, home_dir] : ai_users) {
    // 时间预算在循环顶部判定：所有 continue 路径都已计入 shard_processed，
    // 游标推进量与真实处理量严格一致（不跳用户，也不重复卡死）。
    if (sharded && std::chrono::steady_clock::now() >= shard_deadline) {
      logger->info("shard time budget reached after {} user(s); the rest "
                   "continues next cycle",
                   shard_processed);
      break;
    }
    ++shard_processed;
    if (verbose) {
      logger->info("Checking user: {} (home: {})", username, home_dir.string());
    }

    // .am_status 属主归一化（root:root 0644，安全策略）。旧版在扫描前对全部
    // 601 个文件逐个 stat/chown，BeeGFS 上等于数百次元数据往返；改为只对
    // 本轮分片用户做，代价降到每轮 ≤ shard 次 stat。
    if (!g_dry_run) {
      const fs::path sp = home_dir / ".am_status";
      struct stat st{};
      if (::stat(sp.c_str(), &st) == 0 && st.st_uid != 0 &&
          ::chown(sp.c_str(), 0, 0) == 0) {
        logger->info("  user {}: normalized .am_status ownership to root",
                     username);
      }
    }

    // Read full state from .am_status (includes main_user, project_path,
    // mounts)
    auto user_info = core::UserManager::read_state(home_dir);
    std::vector<core::MountInfo> expected_mounts;
    std::string main_user;
    if (user_info) {
      expected_mounts = user_info->mounts;
      main_user = user_info->main_user;
    }

    // ── Load user config from ~main_user/.ai-mirror.toml ─────────────
    // The [ai-user] groups in this config are the SOLE AUTHORITY for
    // what supplementary groups AI users should have.  The system
    // config at /etc/ai-mirror/config.toml is a fallback.
    static std::string cached_main_user;
    static std::vector<std::string> user_group_config;
    if (!main_user.empty() && main_user != cached_main_user) {
      user_group_config = config.ai_user.groups; // system config baseline
      fs::path user_cfg = fs::path(local_home(main_user)) / ".ai-mirror.toml";
      std::error_code ec;
      if (fs::exists(user_cfg, ec)) {
        // ConfigParser::load 内部已捕获 TOML 解析异常并置 loaded=false，
        // 这里无需再包 try/catch（原封装是无效兜底）。
        auto uc = core::ConfigParser::load(user_cfg);
        if (uc.loaded && !uc.ai_user.groups.empty()) {
          user_group_config = uc.ai_user.groups;
          logger->info("Loaded [ai-user] groups from {}: {} group(s)",
                       user_cfg.string(), user_group_config.size());
        } else if (!uc.loaded && !uc.load_error.empty()) {
          logger->warn("Failed to load {}, using system defaults: {}",
                       user_cfg.string(), uc.load_error);
        }
      }
      cached_main_user = main_user;
    }

    // dry-run 只做检测：组/TMP ACL/systemd --user/linger 都是副作用操作。
    // 昂贵的一次性权限状态（组核对 / pkill）落台账
    // /var/lib/ai-mirror/mount-watch-enforce.tsv：指纹（主用户 + UID + 期望
    // 组列表）不变即跳过（2026-12-09 用户原则：定时任务职责是把自身 CPU
    // 占用降到最低，不需要每次都 pkill、每次都配置权限）。
    // 可被自助改回或随重启丢失的状态每轮仍校验：/tmp ACL（1 次 getfacl
    // 快照）、drop-in 文件（1 次 stat + 小文件读）、linger 标记（1 次 stat）。
    // 被改回会直接复活 systemd --user 与 session scope。
    if (!g_dry_run) {
      uid_t enforce_uid = 0;
      if (user_info)
        enforce_uid = user_info->uid;
      else
        enforce_uid = local_uid(username);
      const std::string enforce_fp =
          enforce_fingerprint(main_user, enforce_uid, user_group_config);
      const auto ledger_it = enforce_ledger.find(username);
      const bool already_enforced =
          ledger_it != enforce_ledger.end() && ledger_it->second == enforce_fp;
      bool enforce_ok = true;
      if (!already_enforced) {
        // ── Group audit & reconciliation ───────────────────────────────────
        // Reconcile AI user's supplementary groups against the configured
        // groups from .ai-mirror.toml [ai-user] groups.
        // This cleans up unauthorized group memberships (e.g. 'ai-mirror',
        // other AI users' imaxx_* groups) and adds any missing groups.
        // 每用户只在此指纹首次出现时执行一次；失败不记台账，下一轮重试。
        if (!main_user.empty()) {
          int grp_changes = utils::reconcile_ai_user_groups(username, main_user,
                                                            user_group_config);
          if (grp_changes > 0) {
            logger->info("  user {}: reconciled {} group change(s)", username,
                         grp_changes);
          } else if (grp_changes < 0) {
            enforce_ok = false;
            logger->warn("  user {}: group reconciliation failed (main='{}')",
                         username, main_user);
          }
        } else {
          logger->debug("  user {}: no main_user in .am_status, skipping group "
                        "reconciliation",
                        username);
        }
      }

      // ── /tmp/ ACL lockdown（每轮按快照补，不进台账）
      // AI users must NOT have
      // write permission on /tmp/ to prevent them from using it as a working
      // directory and filling up the tmpfs/disk. This also enforces the
      // project's "禁止 /tmp/ 目录操作" hard rule (root.md Section 11).
      //
      // The ACL is set as: u:{ai_user}:r-x (read + execute, no write)
      // This replaces the default rwx for the user with read-only.
      // setfacl -m modifies the ACL; -x removes entries.
      // /tmp 是 tmpfs，重启后 ACL 消失；快照里缺失即补写。
      const bool acl_ready =
          tmp_acl_known && tmp_acl_ready.find(username) != tmp_acl_ready.end();
      if (!acl_ready) {
        auto acl_result = utils::exec_safe(
            "setfacl", {"setfacl", "-m", "u:" + username + ":r-x", "/tmp"}, 5);
        if (acl_result.exit_code == 0) {
          tmp_acl_ready.insert(username);
          logger->info("  user {}: /tmp/ ACL set to r-x (write blocked)",
                       username);
        } else {
          logger->warn("  user {}: /tmp/ ACL set failed: {}", username,
                       acl_result.stderr_output);
        }
      }

      // ── systemd --user lockdown（每轮校验：1 次 stat + 小文件读）
      // Maintain the systemd --user restriction for AI users. This is the
      // watchdog counterpart of the same logic in do_configure()
      // (commands.cpp).
      //
      // The drop-in overrides ExecStart of user@<UID>.service to /bin/false,
      // preventing the systemd user instance from starting. Combined with
      // disable-linger and SIGKILL of any running instance, this provides
      // multi-layer protection.
      //
      // Using SIGKILL instead of systemctl stop avoids TimeoutStopSec=120s.
      {
        // Resolve UID: prefer from .am_status, fall back to local passwd
        uid_t uid = 0;
        if (user_info) {
          uid = user_info->uid;
        } else {
          uid = local_uid(username);
        }

        // ── MAIN USER PROTECTION (hard rule) ──────────────────────────────
        // The main user's systemd --user must NEVER be touched. Only AI
        // users are subject to the systemd lockdown: legacy
        // {prefix}{main_user}_{hash} names or current /home/ai_<hash> homes.
        // Guards:
        //   1. username == main_user (name-level)
        //   2. uid == main_user's uid (UID-level, catches renamed users)
        //   3. main_user empty → cannot confirm it's an AI user → skip
        bool is_main_user = false;
        uid_t main_uid = 0;
        if (!main_user.empty()) {
          main_uid = local_uid(main_user);
          is_main_user = (username == main_user) ||
                         (main_uid != 0 && uid != 0 && uid == main_uid);
        }
        bool is_legacy_ai_user = !main_user.empty() &&
                                 username.size() > prefix.size() &&
                                 username.rfind(prefix, 0) == 0;
        bool is_ai_user_by_name =
            (is_legacy_ai_user || core::is_ai_user_home(home_dir)) &&
            !is_main_user;

        if (uid == 0) {
          logger->warn(
              "  user {}: cannot resolve UID, skipping systemd lockdown",
              username);
        } else if (is_main_user) {
          logger->debug(
              "  user {}: is main user (UID {}), preserving systemd --user",
              username, uid);
        } else if (!is_ai_user_by_name) {
          logger->debug(
              "  user {}: not an AI user (main_user='{}'), skipping systemd "
              "lockdown",
              username, main_user);
        } else {
          auto uid_str = std::to_string(uid);
          fs::path dropin_dir = fs::path("/etc/systemd/system") /
                                ("user@" + uid_str + ".service.d");
          fs::path conf = dropin_dir / "00-ai-mirror-lockdown.conf";

          // Check if drop-in is already up-to-date
          bool need_deploy = false;
          std::error_code stat_ec;
          if (!fs::exists(conf, stat_ec)) {
            need_deploy = true;
          } else {
            std::ifstream existing(conf);
            std::string content((std::istreambuf_iterator<char>(existing)),
                                std::istreambuf_iterator<char>());
            if (content.find("ExecStart=/bin/false") == std::string::npos) {
              need_deploy = true;
            }
          }

          if (need_deploy) {
            std::error_code ec;
            fs::create_directories(dropin_dir, ec);
            if (!ec) {
              std::ofstream ofs(conf);
              if (ofs) {
                ofs << "# Managed by ai-mirror (mount_watch): disable "
                       "systemd "
                       "--user\n";
                ofs << "# for " << username << " (UID " << uid_str << ")\n";
                ofs << "[Unit]\n";
                ofs << "Description=ai-mirror lockdown - systemd --user "
                       "disabled\n";
                ofs << "[Service]\n";
                ofs << "ExecStart=\n";
                ofs << "ExecStart=/bin/false\n";
                ofs << "Restart=no\n";
                ofs << "RestartSec=0\n";
                ofs.close();
                logger->info("  user {}: systemd --user disabled (UID {}, "
                             "drop-in written)",
                             username, uid_str);
              }
            }

            // Reload systemd to pick up the new drop-in
            utils::exec_safe("systemctl", {"daemon-reload"}, 30);
          }

          // 台账已记录同一指纹时不再 pkill：drop-in 已把 user@ 管理器
          // 的 ExecStart 换成 /bin/false，管理器根本无法启动，无需每轮
          // 扫全表。首次接管（指纹新增/变化）仍立即清理现场。
          if (!already_enforced) {
            // Kill any running systemd --user via pkill (bypasses polkit).
            // systemctl kill uses DBus KillUnit() which requires polkit
            // authentication; it fails in non-interactive contexts even for
            // root. pkill sends signal via kill() syscall directly.
            //
            // 只有用户管理器私有 socket 存在时才可能有进程可杀：
            // /run/user/<uid>/systemd/private 由 user manager 创建，AI 用户的
            // 管理器被 dropin 禁用后不会创建（2026-12-09 实测 AI 样本均无该
            // 目录）。无条件 pkill 每次都要扫全部 /proc（实测 0.25-0.32 s，
            // 60 用户/轮约 17 s）。socket 状态不可判定时按原行为执行。
            const fs::path um_socket =
                fs::path("/run/user") / uid_str / "systemd" / "private";
            std::error_code um_ec;
            const bool um_present = fs::exists(um_socket, um_ec);
            if (um_ec || um_present) {
              auto pkill_result = utils::exec_safe(
                  "pkill",
                  {"pkill", "-9", "-u", uid_str, "-f", "systemd --user"}, 5);
              if (pkill_result.exit_code == 0) {
                logger->info("  user {}: killed systemd --user (UID {})",
                             username, uid_str);
              }
            }
          }

          // Ensure linger is disabled, but only when logind actually records
          // a linger marker for this user.  /var/lib/systemd/linger/<user> is
          // the authoritative state file; calling `loginctl disable-linger`
          // for users that never lingered costs one D-Bus round-trip to
          // login1 per user per cycle (25s each when logind is degraded,
          // which made a full 547-user cycle take ~42min).  A short explicit
          // timeout bounds the worst case even for genuine linger users when
          // login1 is stuck.
          //
          // 这一项不进台账：AI 用户可自助 enable-linger，被改回就会复活
          // session scope（本机 497 个 failed session-*.scope 的来源），
          // 而校验代价只是 1 次 stat，必须每轮做。
          if (linger_state_ok && core::is_linger_enabled(username)) {
            stats.linger_disable_calls++;
            auto linger = utils::exec_safe(
                "loginctl", {"loginctl", "disable-linger", username}, 5);
            if (linger.exit_code == 0) {
              stats.linger_disabled++;
              logger->info("  user {}: lingering disabled", username);
            } else {
              enforce_ok = false;
              // [log-review] warn:降级自error——单个用户 disable-linger
              // 失败不阻断整轮巡检
              logger->warn("  user {}: disable-linger failed rc={}: {}",
                           username, linger.exit_code, linger.stderr_output);
            }
          }
        }
      }
      if (enforce_ok) {
        enforce_ledger[username] = enforce_fp;
        enforce_ledger_dirty = true;
      }
    }

    // ================================================================
    // Shared read-only view migration (issue 3c0ef406)
    // ================================================================
    // 只读配置项不再每实体 bind：share_root 下每项 1 条全局 ro bind，
    // AI home 内一个符号链接。遗留 per-entity bind 层先剥离再建链；
    // 非空实体会被改名备份，绝不静默丢数据。任一项失败即保留原挂载，
    // 下一轮重试（fail-closed）。
    std::unordered_set<std::string> shared_link_targets;
    fs::path shared_root_used;
    bool shared_changed = false;
    if (!main_user.empty() && !g_dry_run && !restore_bind) {
      const std::string shared_main_home = local_home(main_user);
      uid_t link_uid = user_info ? user_info->uid : 0;
      gid_t link_gid = user_info ? user_info->gid : 0;
      if (!user_info) {
        link_uid = local_uid(username);
        link_gid = local_gid(username);
      }
      if (shared_main_home.empty()) {
        // 无法定位主用户 home：不退化为猜测，保持每实体 bind。
        logger->debug("  user {}: main home unresolved, skip shared view",
                      username);
      } else {
        auto merge_shared = [&](const fs::path &cfg_path) {
          std::error_code cec;
          if (cfg_path.empty() || !fs::exists(cfg_path, cec))
            return;
          const std::string key = cfg_path.string();
          auto cit = g_config_cache.find(key);
          if (cit == g_config_cache.end())
            cit =
                g_config_cache.emplace(key, core::ConfigParser::load(cfg_path))
                    .first;
          const core::Config &ucfg = cit->second;
          if (!ucfg.loaded || ucfg.mount.raw_paths.empty())
            return;
          core::SharedHome view(ucfg.mount.shared_root, shared_main_home);
          if (!view.enabled())
            return;
          shared_root_used = ucfg.mount.shared_root;
          for (const auto &item :
               shared_plan_for_user(ucfg, main_user, home_dir)) {
            shared_link_targets.insert(item.target_key);
            if (!shared_mount_ready(item.entry.share_path)) {
              std::string err;
              if (!view.ensure_mount(item.entry, &err)) {
                logger->warn("  user {}: shared view mount failed ({}): {}",
                             username, item.entry.share_path.string(), err);
                continue;
              }
              g_mountinfo.invalidate();
            }
            std::string action;
            std::string err;
            if (!view.ensure_link(item.entry, link_uid, link_gid, &action,
                                  &err)) {
              logger->warn("  user {}: shared view link failed ({}): {}",
                           username, item.entry.link_path.string(), err);
              continue;
            }
            if (action != "none") {
              shared_changed = true;
              stats.shared_migrated++;
              logger->info("  user {}: shared view {}: {} -> {}", username,
                           action, item.entry.link_path.string(),
                           item.entry.share_path.string());
            }
          }
        };
        merge_shared((user_info && !user_info->project_path.empty()
                          ? fs::path(user_info->project_path)
                          : home_dir) /
                     ".ai-mirror.toml");
        merge_shared(fs::path(shared_main_home) / ".ai-mirror.toml");
      }
      if (shared_changed) {
        // 内核挂载表已变：后续归属判定与 .am_status 重建必须看最新状态。
        g_mountinfo.invalidate();
        persist_state(username, home_dir, prefix);
      }
      if (!shared_link_targets.empty()) {
        // 已迁移目标现在是链接，若仍留在期望列表，Layer 1b 会判
        // “kernel 缺挂载”并重建 per-entity bind，抵消迁移。
        expected_mounts.erase(
            std::remove_if(expected_mounts.begin(), expected_mounts.end(),
                           [&](const core::MountInfo &m) {
                             return shared_link_targets.count(m.target) != 0 &&
                                    core::SharedHome::is_shared_link(
                                        m.target, shared_root_used);
                           }),
            expected_mounts.end());
      }
    }
    // ================================================================
    // copy_files：主用户文件复制到 AI home（不挂载，属主为主用户）
    // ================================================================
    // [mount].copy_files 列出的单文件（shell 入口等）不做 bind，直接复制：
    // 属主保留主用户 UID/GID（AI 用户不是 owner，不能 chmod/chown），权限
    // 无写位（源有执行位时 0555，否则 0444）。目标上的历史 bind 层先剥离，
    // 再由 ensure_copy 以临时文件 + rename 原子替换；内容/属主/权限全一致
    // 时跳过，避免每轮重写触发 BeeGFS 元数据更新。
    std::unordered_set<std::string> copy_targets;
    bool copy_changed = false;
    if (!main_user.empty() && !restore_bind) {
      const std::string copy_main_home = local_home(main_user);
      struct passwd *copy_pw =
          copy_main_home.empty() ? nullptr : getpwnam(main_user.c_str());
      if (copy_pw == nullptr) {
        if (!copy_main_home.empty())
          logger->warn("  user {}: cannot resolve main user '{}', copy_files "
                       "skipped",
                       username, main_user);
      } else {
        auto merge_copy = [&](const fs::path &cfg_path) {
          std::error_code cec;
          if (cfg_path.empty() || !fs::exists(cfg_path, cec))
            return;
          const std::string key = cfg_path.string();
          auto cit = g_config_cache.find(key);
          if (cit == g_config_cache.end())
            cit =
                g_config_cache.emplace(key, core::ConfigParser::load(cfg_path))
                    .first;
          const core::Config &ucfg = cit->second;
          if (!ucfg.loaded || ucfg.mount.raw_copy_files.empty())
            return;
          for (const auto &raw : ucfg.mount.raw_copy_files) {
            const fs::path rel = copy_relative(raw, copy_main_home);
            if (rel.empty()) {
              logger->warn("  user {}: copy_files entry '{}' is outside main "
                           "home {}, skipped",
                           username, raw, copy_main_home);
              continue;
            }
            const fs::path source =
                core::expand_against_home(raw, copy_main_home);
            const fs::path target = home_dir / rel;
            copy_targets.insert(target.string());
            if (g_dry_run) {
              logger->info("[dry-run] would copy {} -> {} (owner {}, "
                           "read-only)",
                           source.string(), target.string(), main_user);
              continue;
            }
            std::string err;
            const auto outcome = core::ensure_copy(
                source, target, copy_pw->pw_uid, copy_pw->pw_gid, &err);
            if (outcome == core::CopyOutcome::copied) {
              stats.files_copied++;
              copy_changed = true;
              logger->info("  user {}: copied {} -> {} (owner {}, read-only)",
                           username, source.string(), target.string(),
                           main_user);
            } else if (outcome == core::CopyOutcome::failed) {
              logger->warn("  user {}: copy_files {} -> {} failed: {}",
                           username, source.string(), target.string(), err);
            }
          }
        };
        merge_copy((user_info && !user_info->project_path.empty()
                        ? fs::path(user_info->project_path)
                        : home_dir) /
                   ".ai-mirror.toml");
        merge_copy(fs::path(copy_main_home) / ".ai-mirror.toml");
      }
    }
    if (!copy_targets.empty()) {
      const std::size_t before = expected_mounts.size();
      // 已复制目标是普通文件，若仍留在期望列表，Layer 1b 会判“kernel 缺
      // 挂载”并重建 per-entity bind，抵消复制。
      expected_mounts.erase(
          std::remove_if(expected_mounts.begin(), expected_mounts.end(),
                         [&](const core::MountInfo &m) {
                           return copy_targets.count(m.target) != 0;
                         }),
          expected_mounts.end());
      const bool state_pruned = expected_mounts.size() != before;
      if ((copy_changed || state_pruned) && !g_dry_run) {
        // 内核挂载表与 .am_status 都需更新：复制已剥离历史 bind，台账里的
        // 旧挂载条目必须移除，否则下一轮又被判缺失并重建。
        g_mountinfo.invalidate();
        persist_state(username, home_dir, prefix);
      }
    }
    // --restore-bind: 显式回滚路径（迁移的单向保险）。把共享视图链接换回
    // 每实体 ro bind；只在带该参数时执行，正常巡检绝不触发。
    if (restore_bind && !g_dry_run && !main_user.empty()) {
      const std::string restore_main_home = local_home(main_user);
      auto restore_from = [&](const fs::path &cfg_path) {
        std::error_code cec;
        if (cfg_path.empty() || !fs::exists(cfg_path, cec))
          return;
        const std::string key = cfg_path.string();
        auto cit = g_config_cache.find(key);
        if (cit == g_config_cache.end())
          cit = g_config_cache.emplace(key, core::ConfigParser::load(cfg_path))
                    .first;
        const core::Config &ucfg = cit->second;
        if (!ucfg.loaded || ucfg.mount.raw_paths.empty())
          return;
        core::SharedHome view(ucfg.mount.shared_root, restore_main_home);
        if (!view.enabled())
          return;
        for (const auto &item :
             shared_plan_for_user(ucfg, main_user, home_dir)) {
          if (!core::SharedHome::is_shared_link(item.entry.link_path,
                                                ucfg.mount.shared_root))
            continue;
          if (!core::SharedHome::remove_shared_link(item.entry.link_path,
                                                    ucfg.mount.shared_root)) {
            logger->warn("  user {}: restore-bind: cannot remove link {}",
                         username, item.entry.link_path.string());
            continue;
          }
          std::error_code dec;
          fs::create_directories(item.entry.link_path, dec);
          if (do_bind_mount(item.entry.source, item.entry.link_path, true)) {
            logger->info("  user {}: restored per-entity bind {}", username,
                         item.entry.link_path.string());
            stats.repaired++;
            shared_changed = true;
          } else {
            logger->warn("  user {}: restore-bind failed for {}", username,
                         item.entry.link_path.string());
          }
        }
      };
      restore_from((user_info && !user_info->project_path.empty()
                        ? fs::path(user_info->project_path)
                        : home_dir) /
                   ".ai-mirror.toml");
      restore_from(fs::path(restore_main_home) / ".ai-mirror.toml");
      if (shared_changed) {
        g_mountinfo.invalidate();
        persist_state(username, home_dir, prefix);
      }
    }
    // [补充机制] Legacy AI user: .am_status exists but no mounts field yet.
    // Read actual mounts from /proc/mounts, stat sources, and write back.
    if (expected_mounts.empty()) {
      auto proc_mounts = read_mountinfo_for_user(home_dir);
      if (!proc_mounts.empty()) {
        logger->info(
            "  user {}: .am_status has no mounts, filling {} from /proc/mounts",
            username, proc_mounts.size());

        // Convert MountEntry to MountInfo
        std::vector<core::MountInfo> filled;
        for (const auto &me : proc_mounts) {
          filled.push_back(mount_entry_to_info(me));
        }
        expected_mounts = std::move(filled);

        // Persist back to .am_status (skipped in dry-run)
        if (!persist_state(username, home_dir, prefix)) {
          logger->warn(
              "  user {}: failed to write initial mounts to .am_status",
              username);
        }
      } else {
        if (verbose) {
          logger->info("  user {}: no mounts in .am_status or /proc/mounts, "
                       "skipping",
                       username);
        }
        continue;
      }
    }

    // Pre-read /proc/self/mountinfo once per ROUND (shared snapshot, see
    // MountinfoSnapshot) and filter it per user.
    //
    // mountinfo_sources: target -> authoritative source path reconstructed from
    // the same-device filesystem root + root field (core::bind_source_of).
    // layer_counts: target -> number of stacked bind layers (P0-4).
    // deleted_source_targets: targets whose source inode was unlinked
    // ("//deleted"); target stat() may still succeed, so this is checked
    // before the liveness layers.
    std::unordered_map<std::string, std::string> mountinfo_sources;
    std::unordered_map<std::string, int> layer_counts;
    std::unordered_map<std::string, bool> mountinfo_readonly;
    std::unordered_set<std::string> deleted_source_targets;
    {
      const auto &all = g_mountinfo.get();
      const std::string home = home_dir.string();
      for (const auto &e : all) {
        if (e.root == "/")
          continue;
        if (e.target.compare(0, home.size(), home) != 0)
          continue;
        if (e.target.size() <= home.size())
          continue;
        ++layer_counts[e.target];
        mountinfo_readonly[e.target] = core::has_mount_option(e.options, "ro");
        std::string abs_source = core::bind_source_of(all, e);
        if (abs_source.empty())
          continue;
        if (core::strip_deleted_bind_marker(abs_source))
          deleted_source_targets.insert(e.target);
        mountinfo_sources[e.target] = abs_source;
      }
    }

    // Authoritative source for a target.  Order is deterministic:
    //   1) mountinfo reconstruction (kernel fact, current inode)
    //   2) layout inverse mapping: <main_home>/<target relative to home>, which
    //      is exactly how "~/x" entries in [mount].paths are mapped onto an
    //      ai-user home (PathResolver::to_ai_user_path)
    //   3) the source recorded in .am_status (may predate the mountinfo fix and
    //      contain a bogus "/home/..." prefix)
    const std::string main_home =
        main_user.empty() ? std::string{} : local_home(main_user);
    auto layout_source = [&](const std::string &target) -> fs::path {
      if (main_home.empty())
        return {};
      const std::string home = home_dir.string();
      if (target.compare(0, home.size(), home) != 0)
        return {};
      if (target.size() <= home.size() || target[home.size()] != '/')
        return {};
      std::string rel = target.substr(home.size() + 1);
      if (rel.empty() || rel.find("..") != std::string::npos)
        return {};
      return fs::path(main_home) / rel;
    };
    auto resolve_target_source = [&](const std::string &target,
                                     const std::string &recorded) -> fs::path {
      auto mit = mountinfo_sources.find(target);
      if (mit != mountinfo_sources.end() && !mit->second.empty() &&
          source_exists(mit->second)) {
        return fs::path(mit->second);
      }
      fs::path mirrored = layout_source(target);
      if (!mirrored.empty() && source_exists(mirrored))
        return mirrored;
      if (!recorded.empty() && source_exists(recorded))
        return fs::path(recorded);
      return {};
    };

    // ================================================================
    // P0-4: 同一 target 的重复 bind 层收敛为 1 层
    // ================================================================
    // 内核允许对同一 mount point 反复 bind，每次叠一层（每层各占一条
    // mountinfo 与一个 systemd mount unit）。旧版 Graft::bind_mount() 命中
    // 已挂载仍继续 bind，98.7 实测 57 个 target 叠了 58 层。整叠弹出后按
    // 权威源重新挂一层；源不可确定时只记录不改动（fail-closed：宁可留冗余
    // 也不丢挂载）。
    for (const auto &[tgt, layers] : layer_counts) {
      if (layers <= 1)
        continue;
      fs::path src = resolve_target_source(tgt, "");
      if (src.empty()) {
        logger->warn("  duplicate mount layers={} at {} but no resolvable "
                     "source, left unchanged",
                     layers, tgt);
        continue;
      }
      // 预算耗尽后继续尝试只会得到「拆不动」的假故障，整段推迟到下一轮。
      if (repair_budget_exhausted()) {
        logger->debug("  duplicate-layer collapse deferred (repair budget)");
        break;
      }
      const bool ro = mountinfo_readonly[tgt];
      logger->warn("  duplicate mount layers={} at {} -> collapsing to one",
                   layers, tgt);
      const int remaining = detach_all_layers(tgt, layers);
      if (remaining == 0 && do_bind_mount(src, tgt, ro)) {
        logger->info("  collapsed duplicate layers: {} ({} -> 1)", tgt, layers);
        stats.dup_collapsed++;
        persist_state(username, home_dir, prefix);
        continue;
      }
      // 残留层钉在已解链 dentry 上（umount2 恒 EINVAL，被 lazy_umount 当作
      // 已卸载），按路径剥离只能拆掉上层有效 bind、把 target 退回空文件。
      // 内容已正确就保留现状；否则在残留层之上重建一层恢复内容。
      if (same_file_meta(src, tgt)) {
        logger->debug("  keep content over {} unremovable layer(s): {}",
                      remaining, tgt);
        continue;
      }
      if (do_bind_mount(src, tgt, ro)) {
        // [log-review] warn:降级自error——残留层不可剥离但内容已重建，不阻断
        // 整轮巡检；dup_collapsed 只统计真正收敛到 1 层的 target。
        logger->warn("  rebound over {} unremovable layer(s): {}", remaining,
                     tgt);
        persist_state(username, home_dir, prefix);
      } else {
        logger->error("  collapse failed, target left with unremovable "
                      "layer(s): {}",
                      tgt);
      }
    }

    for (const auto &mi : expected_mounts) {
      const fs::path target(mi.target);

      // Remount from the authoritative source (mountinfo → layout inverse →
      // recorded).  Returns false when no source can be resolved, in which
      // case the caller decides whether to drop the mount.
      auto repair = [&](const char *reason) -> bool {
        fs::path src = resolve_target_source(mi.target, mi.source);
        if (src.empty()) {
          logger->warn("  {}: {} (src: {})", reason, mi.target, mi.source);
          return false;
        }
        const RemountResult res = safe_remount(src, target, mi.read_only);
        if (res == RemountResult::failed)
          return false;
        if (res == RemountResult::already_valid) {
          // [log-review] debug：陈旧标记仍在但内容已与源一致，无动作，不虚报
          // repaired。
          logger->debug("  already valid, nothing to do ({}): {}", reason,
                        mi.target);
          return true;
        }
        logger->info("  remounted ({}): {} -> {}", reason, src.string(),
                     mi.target);
        stats.repaired++;
        persist_state(username, home_dir, prefix);
        return true;
      };
      auto mounted_source = [&](const core::MountInfo &m) -> fs::path {
        auto it = mountinfo_sources.find(m.target);
        if (it != mountinfo_sources.end() && !it->second.empty())
          return fs::path(it->second);
        return fs::path(m.source);
      };

      // ================================================================
      // Layer 0: Unlinked bind source ("//deleted" in mountinfo root)
      // ================================================================
      // When the source is replaced atomically (tmp+mv) or deleted, the
      // kernel keeps the mount on the old inode and marks the mountinfo root
      // field with "//deleted".  重挂会立刻再指向一个已替换的临时 inode，
      // 每轮重复 repair（日志 94 次卡死全部停在此路径的 .am_status 写）。
      // 因此这里不再重挂：只剥离 + 如实报告，残留层留给重启回收。
      if (deleted_source_targets.count(mi.target)) {
        const bool detached = do_umount(target);
        int dead_after = 0;
        const int left = count_layers(mi.target, &dead_after);
        if (detached && left == 0) {
          logger->info("  unmounted stale mount (unlinked source): {}",
                       mi.target);
          stats.unrecoverable++;
        } else if (left > 0) {
          // [log-review] warn:降级自error——陈旧层只能靠重启回收，不阻断
          // 整轮巡检；如实记录，不谎报已卸载（umount2 对不可达层返回
          // EINVAL，会被 lazy_umount 当作已卸载）。
          logger->warn("  stale mount not removable (layers={}, deleted={}): "
                       "{}",
                       left, dead_after, mi.target);
        }
        continue;
      }

      // ================================================================
      // Layer 1: Target liveness check (ALL mounts, all filesystems)
      // ================================================================
      // A bind mount becomes stale when its source file is atomically
      // replaced (tmp+mv). The old source inode is unlinked and becomes
      // inaccessible.  stat(target) returns ENOENT — the only universal
      // stale-mount signal across ALL filesystem types (ext4, BeeGFS, NFS).
      //
      // We MUST check this for every mount, even those with "virtual"
      // fstype labels (BeeGFS), because the target is always a real path
      // on a real filesystem and stat() on it always works.
      const bool is_virtual_source_path =
          ai_mirror::core::is_virtual_source(mi.source, mi.fstype);

      if (!is_mount_alive(target)) {
        repair("stale mount target (ENOENT)");
        continue;
      }

      // ================================================================
      // Layer 1b: Kernel mount table consistency check
      // ================================================================
      // A bind mount can be silently removed (umounted externally) while
      // leaving the target file behind.  stat(target) returns 0 (the file
      // exists), but the mount is MISSING — the file is a regular file,
      // not a mount point.
      if (mountinfo_sources.find(mi.target) == mountinfo_sources.end() &&
          layer_counts.find(mi.target) == layer_counts.end()) {
        repair("mount missing from kernel table");
        continue;
      }

      // ================================================================
      // Layer 1c: Source-target metadata comparison (ALL mounts)
      // ================================================================
      // When a bind mount's source file is atomically replaced (tmp+mv),
      // the kernel mount may still reference the old (unlinked) inode.
      // stat(target) returns 0 (mount exists) but the file content is
      // stale or empty.  Compare source and target size/mtime to detect.
      {
        const struct stat *src_st =
            g_source_stat.get(mounted_source(mi).string());
        struct stat tgt_stat;
        const bool tgt_ok = (::stat(target.c_str(), &tgt_stat) == 0);
        if (src_st != nullptr && tgt_ok &&
            (src_st->st_size != tgt_stat.st_size ||
             src_st->st_mtime != tgt_stat.st_mtime)) {
          repair("metadata mismatch (source replaced)");
          continue;
        }
      }

      // ================================================================
      // Layer 2: Inode comparison (non-virtual FS only)
      // ================================================================
      // On ext4/xfs/btrfs, a healthy bind mount preserves the source's
      // inode at the target.  If source and target inodes differ, the
      // source file was atomically replaced and the mount points to
      // stale (unlinked) data.
      //
      // On BeeGFS (is_virtual_source_path=true), bind mounts do NOT
      // preserve inode — inode comparison would false-positive on every
      // healthy mount.  We skip inode check for virtual fstypes and rely
      // on Layer 1 (target ENOENT) instead.
      if (!is_virtual_source_path) {
        struct stat tgt_st;
        const fs::path cmp_src = mounted_source(mi);
        const struct stat *src_st = g_source_stat.get(cmp_src.string());
        const bool tgt_ok = (::stat(target.c_str(), &tgt_st) == 0);
        if (src_st != nullptr && tgt_ok &&
            (src_st->st_ino != tgt_st.st_ino ||
             src_st->st_dev != tgt_st.st_dev)) {
          repair("inode mismatch (source replaced)");
          continue;
        }
      }

      // ================================================================
      // Layer 3: Source existence (virtual FS skip, real FS check)
      // ================================================================
      // Skip source stat for virtual fstypes (proc, tmpfs, beegfs, etc.)
      // to avoid stat() on a pseudo-device name that would always fail.
      if (is_virtual_source_path)
        continue;

      if (!source_exists(mi.source)) {
        fs::path corrected = resolve_target_source(mi.target, mi.source);
        if (!corrected.empty()) {
          logger->warn("  stale source in .am_status: {} -> {} (correct: {})",
                       mi.source, mi.target, corrected.string());
          persist_state(username, home_dir, prefix);
        } else {
          logger->warn("  source missing, cannot recover: {} -> {}", mi.source,
                       mi.target);
        }
      }
    }

    // ================================================================
    // Layer 4: Config consistency check
    // ================================================================
    // Expected targets come from the mounts' own configs, expanded against the
    // MAIN USER's home.  Config.mount.paths cannot be used directly: load()
    // expanded "~" with get_effective_home(), which is /root for this root
    // process, so every path would point at /root.
    std::unordered_map<std::string, bool> configured;
    bool have_config = false;
    // 同一份 .ai-mirror.toml 一轮内被多个用户复用（主用户配置被所有用户
    // 引用，项目配置也常重复）。进程级缓存避免每用户重复解析 TOML 并重复
    // 输出 key 探测日志。
    static std::unordered_map<std::string, core::Config> &config_cache =
        g_config_cache;
    auto merge_config = [&](const fs::path &path) {
      std::error_code cec;
      if (path.empty() || !fs::exists(path, cec))
        return;
      const std::string key = path.string();
      auto cit = config_cache.find(key);
      if (cit == config_cache.end())
        cit = config_cache.emplace(key, core::ConfigParser::load(path)).first;
      const core::Config &cfg = cit->second;
      if (!cfg.loaded ||
          (cfg.mount.raw_paths.empty() && cfg.mount.raw_write_paths.empty()))
        return;
      have_config = true;
      for (auto &[tgt, ro] : configured_targets(cfg, main_user, home_dir)) {
        auto it = configured.find(tgt);
        if (it == configured.end())
          configured.emplace(tgt, ro);
        else if (!ro)
          it->second = false; // explicit write wins
      }
    };
    if (!main_user.empty()) {
      merge_config((user_info && !user_info->project_path.empty()
                        ? fs::path(user_info->project_path)
                        : home_dir) /
                   ".ai-mirror.toml");
      merge_config(fs::path(local_home(main_user)) / ".ai-mirror.toml");
    }

    if (have_config && !configured.empty()) {
      // 共享视图目标已是链接而非挂载：它们由全局 ro bind + 链接满足，
      // 不再参与每实体挂载漂移统计（否则每轮误报 missing）。
      if (!shared_root_used.empty()) {
        for (auto it = configured.begin(); it != configured.end();) {
          if (core::SharedHome::is_shared_link(it->first, shared_root_used))
            it = configured.erase(it);
          else
            ++it;
        }
      }
      std::unordered_map<std::string, bool> state_modes;
      for (const auto &m : expected_mounts)
        state_modes[m.target] = m.read_only;

      std::vector<std::string> missing;
      std::vector<std::string> mode_mismatch;
      for (const auto &[tgt, ro] : configured) {
        auto sit = state_modes.find(tgt);
        if (sit == state_modes.end()) {
          missing.push_back(tgt);
        } else if (sit->second != ro) {
          // Reported only: mode changes are a permission-model decision and
          // are not applied here (user instruction 2026-12-08).
          mode_mismatch.push_back(tgt);
        }
      }
      // Drift is aggregated into one summary line per cycle: the same
      // users/paths repeat every cycle until 'am update' runs, so per-path
      // warnings flooded the log (4,578,224 [warning] lines / 1.6GB).
      // Per-user detail stays available at debug (--verbose).
      if (!missing.empty() || !mode_mismatch.empty()) {
        stats.drift_users++;
        stats.drift_missing += missing.size();
        stats.drift_mode_changed += mode_mismatch.size();
        for (const auto &m : missing) {
          logger->debug("  user {}: config mount not in .am_status: {}",
                        username, m);
        }
        for (const auto &m : mode_mismatch) {
          logger->debug("  user {}: mount mode changed: {}", username, m);
        }
      }

      // ================================================================
      // P0-2: 剪掉「配置已不包含」的 home 根级挂载
      // ================================================================
      // 判据全部是结构事实，不给数值阈值：
      //   1) 配置成功加载且非空（否则无法判定“多余”，一律不动）
      //   2) target 直接位于 ai-user home 下（<home>/<name>，home 根级镜像）
      //   3) target 出现在 .am_status 里（确实由 am 创建过，不是外部挂载）
      //   4) target 不在配置展开集合中
      //   5) 权威源解析成功且其父目录等于主用户 home（确认是 ~/ 镜像项）
      // 更深层的挂载（如 ~/dev/proj）不在此处裁剪，交由 am update 处理。
      const std::string home_prefix = home_dir.string() + "/";
      for (const auto &[tgt, layers] : layer_counts) {
        if (configured.count(tgt))
          continue;
        if (state_modes.find(tgt) == state_modes.end())
          continue;
        if (tgt.compare(0, home_prefix.size(), home_prefix) != 0)
          continue;
        const std::string name = tgt.substr(home_prefix.size());
        if (name.find('/') != std::string::npos)
          continue;
        fs::path src = resolve_target_source(tgt, "");
        if (src.empty())
          continue;
        if (main_home.empty() || src.parent_path() != fs::path(main_home))
          continue;
        // 预算已耗尽：本轮无法再剥离任何层，剩余目标整体推迟到下一轮。
        // 这是正常降载，不是故障，故只在首次命中时记一条 info。
        if (repair_budget_exhausted()) {
          if (!prune_budget_logged) {
            logger->info("repair budget {}/{} reached; remaining prune "
                         "targets deferred to next cycle",
                         g_repair_actions, kMaxRepairActionsPerCycle);
            prune_budget_logged = true;
          }
          break;
        }
        logger->warn("  mount not in config (home-root mirror), removing: {} "
                     "(src: {})",
                     tgt, src.string());
        bool umount_failed = false;
        if (detach_all_layers(tgt, layers, &umount_failed) != 0) {
          // 预算在剥离过程中耗尽：部分层已拆、剩余留待下一轮，同样不是故障。
          if (repair_budget_exhausted()) {
            logger->debug("  prune partially deferred (repair budget): {}",
                          tgt);
            continue;
          }
          if (!umount_failed) {
            // 层钉在已解链 dentry 上：路径已解析不到该挂载点，umount2 恒返回
            // EINVAL 被 lazy_umount 视为已卸载，按路径不可剥离，只能由重启/
            // 命名空间销毁回收（与 safe_remount 的残留层同类），不是本轮故障。
            logger->warn("  prune deferred: layer(s) pinned to unlinked dentry "
                         "(reclaimed on reboot): {}",
                         tgt);
            continue;
          }
          logger->error("  prune skipped, layers not detached: {}", tgt);
          continue;
        }
        stats.pruned++;
        persist_state(username, home_dir, prefix);
      }
    }
    if (verbose) {
      logger->info("  user {}: {} mount(s) healthy", username,
                   expected_mounts.size());
    }
    continue;
  }

  if (sharded && !g_dry_run) {
    const std::size_t next = (shard_cursor + shard_processed) % shard_total;
    std::error_code ec;
    fs::create_directories(shard_cursor_path.parent_path(), ec);
    fs::path tmp = shard_cursor_path;
    tmp += ".tmp";
    bool saved = false;
    {
      std::ofstream out(tmp, std::ios::trunc);
      if (out) {
        out << next << "\n";
        out.flush();
        saved = static_cast<bool>(out);
      }
    }
    if (saved) {
      std::error_code rec;
      fs::rename(tmp, shard_cursor_path, rec);
      if (rec) {
        logger->warn("Cannot persist shard cursor {}: {}",
                     shard_cursor_path.string(), rec.message());
        std::error_code rec2;
        fs::remove(tmp, rec2);
      } else {
        logger->info("shard cursor advanced to {}/{} ({} scanned)", next,
                     shard_total, shard_processed);
      }
    } else {
      logger->warn("Cannot write shard cursor {}", tmp.string());
    }
  }

  // 台账原子落盘（tmp + rename）：只在本轮确实新增/更新了用户时才写。
  if (enforce_ledger_dirty && !g_dry_run) {
    std::error_code ec;
    fs::create_directories(enforce_ledger_path.parent_path(), ec);
    fs::path ledger_tmp = enforce_ledger_path;
    ledger_tmp += ".tmp";
    bool saved = false;
    {
      std::ofstream out(ledger_tmp, std::ios::trunc);
      if (out) {
        for (const auto &[user, fp] : enforce_ledger)
          out << user << '\t' << fp << '\n';
        out.flush();
        saved = static_cast<bool>(out);
      }
    }
    if (saved) {
      std::error_code rec;
      fs::rename(ledger_tmp, enforce_ledger_path, rec);
      if (rec) {
        logger->warn("Cannot persist enforce ledger {}: {}",
                     enforce_ledger_path.string(), rec.message());
        std::error_code rec2;
        fs::remove(ledger_tmp, rec2);
      }
    } else {
      logger->warn("Cannot write enforce ledger {}", ledger_tmp.string());
    }
  }

  // ── 回收已删账号的 systemd --user 锁定 drop-in（issue 75e4ccc9）──
  // 写入侧只遍历现存 AI 用户，账号删除后 drop-in 永久残留；drop-in 以 UID
  // 为键，UID 被新账号复用时会把新账号的 systemd --user 静默换成
  // /bin/false。判据全部是结构事实（UID 不存在 + 目录恰好只有本项目锁定
  // 文件 + 首行管理标记），任一不满足即跳过，绝不误删；主用户与现存 AI
  // 用户的 UID 必然存在，因此天然落在跳过集合内。
  {
    const auto uid_alive = [](uid_t uid) { return ::getpwuid(uid) != nullptr; };
    auto orphan_scan = core::prune_orphan_lockdown_dropins(
        "/etc/systemd/system", uid_alive, g_dry_run);
    if (!orphan_scan.error.empty()) {
      logger->warn("orphan lockdown scan failed: {}", orphan_scan.error);
    }
    for (const auto &path : orphan_scan.removed) {
      logger->info("  orphan lockdown drop-in {}: {}",
                   g_dry_run ? "would remove" : "removed", path);
    }
    for (const auto &entry : orphan_scan.skipped) {
      const bool benign =
          entry.rfind("alive ", 0) == 0 || entry.rfind("root ", 0) == 0;
      if (benign)
        logger->debug("  orphan lockdown skip: {}", entry);
      else
        logger->warn("  orphan lockdown skip: {}", entry);
    }
    stats.orphan_dropins_pruned = static_cast<int>(orphan_scan.removed.size());
    if (!orphan_scan.removed.empty() && !g_dry_run) {
      auto reload =
          utils::exec_safe("systemctl", {"systemctl", "daemon-reload"}, 30);
      if (reload.exit_code != 0) {
        logger->warn("systemctl daemon-reload failed after orphan cleanup: {}",
                     reload.stderr_output);
      }
    }
  }

  if (stats.drift_users > 0) {
    logger->info("mount config drift: {} user(s), {} missing mount(s), "
                 "{} mode change(s) — run 'am update <project>' for each "
                 "affected user (per-user paths: rerun with --verbose)",
                 stats.drift_users, stats.drift_missing,
                 stats.drift_mode_changed);
  }

  // 会话水位（issue 20261211_100134）：只读 /run/systemd/sessions，不调
  // D-Bus。closing 计数给出被 session-*.scope 钉住、尚未回收的记录数；
  // 达到 am 软上限时 am cd 会开始拒绝新会话，必须让运维提前看到。
  std::string session_err;
  const auto sessions =
      core::snapshot_logind_sessions("/run/systemd/sessions", &session_err);
  if (!sessions.readable) {
    // [log-review] warn：会话观测失败不阻断巡检
    logger->warn("cannot read logind sessions ({}): {}",
                 "/run/systemd/sessions", session_err);
  } else if (sessions.total >= core::kLogindSessionSoftLimit) {
    logger->error("logind sessions {} >= am soft limit {}: am cd is refusing "
                  "new sessions; run server-manager "
                  "restart-logind-clear-stale-sessions.sh as root",
                  sessions.total, core::kLogindSessionSoftLimit);
  }

  const double elapsed_s = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - cycle_start)
                               .count();
  logger->info("am-mount-watch finished{}: "
               "users={} of {} repaired={} dup_collapsed={} pruned={} "
               "unrecoverable={} shared_migrated={} files_copied={} "
               "linger_disable_calls={} linger_disabled={} "
               "orphan_dropins={} sessions={} sessions_closing={} "
               "elapsed={:.1f}s",
               g_dry_run ? " (DRY RUN, nothing changed)" : "",
               sharded ? shard_processed : ai_users.size(),
               sharded ? shard_total : ai_users.size(), stats.repaired,
               stats.dup_collapsed, stats.pruned, stats.unrecoverable,
               stats.shared_migrated, stats.files_copied,
               stats.linger_disable_calls, stats.linger_disabled,
               stats.orphan_dropins_pruned, sessions.total, sessions.closing,
               elapsed_s);

  // 部署收敛放在巡检收尾：本轮挂载修复已完成，且触发失败不影响巡检结论。
  check_deploy_convergence();

  g_cycle_done = true;
  if (!g_dry_run)
    breaker_reset();
  return 0;
}

/// 计算到下一个 5 分钟节拍的等待秒数（含 0..30s 抖动，多节点错峰）。
/// 判据是时钟与常量，不受单轮耗时影响。
static long seconds_until_next_tick(std::mt19937 &rng) {
  std::uniform_int_distribution<int> jitter(0, kCycleJitterSec);
  const auto now = std::chrono::system_clock::now();
  const auto now_s =
      std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch())
          .count();
  const auto next =
      (now_s / kCyclePeriodSec + 1) * kCyclePeriodSec + jitter(rng);
  const auto wait_s = next - now_s;
  return wait_s > 0 ? static_cast<long>(wait_s) : kCyclePeriodSec;
}

/// 常驻主循环：先跑一轮（安装/重启后立即自检，等价旧 install 的 immediate
/// check），再按节拍等待。单轮超预算由看门狗 _exit(3)，交给 systemd
/// Restart=on-failure 拉起；D 状态由 flock 挡住新实例。
///
/// 终止性：本循环是服务主循环，不设次数上限（次数上限会掩盖周期调度缺陷）。
/// 每次迭代先完成整轮（含全部早退分支）再 sleep 正秒数，g_cycle_done 与
/// 看门狗均按轮复位；进程终止由 systemd SIGTERM 默认动作完成（无信号捕获），
/// 因此单轮内不存在无限等待点。
static int run_daemon(bool verbose, bool force, bool restore_bind) {
  auto logger = utils::get_logger();
  logger->info("daemon mode: maintenance every {}s (jitter 0..{}s)",
               kCyclePeriodSec, kCycleJitterSec);
  std::mt19937 rng(std::random_device{}());
  for (;;) {
    const int rc = run_maintenance_cycle(verbose, force, restore_bind);
    if (rc != 0)
      logger->warn("daemon: cycle returned {}; continuing", rc);
    const long wait_s = seconds_until_next_tick(rng);
    logger->info("daemon: next maintenance cycle in {}s", wait_s);
    std::this_thread::sleep_for(std::chrono::seconds(wait_s));
  }
  return 0;
}

int main(int argc, char *argv[]) {
  bool verbose = false;
  bool reset_breaker = false;
  bool force = false;
  bool restore_bind = false;
  bool daemon_mode = false;
  for (int i = 1; i < argc; i++) {
    const std::string arg(argv[i]);
    if (arg == "--daemon") {
      daemon_mode = true;
    } else if (arg == "--verbose" || arg == "-v") {
      verbose = true;
    } else if (arg == "--dry-run") {
      g_dry_run = true;
    } else if (arg == "--reset-breaker") {
      reset_breaker = true;
    } else if (arg == "--force") {
      force = true;
    } else if (arg == "--restore-bind") {
      restore_bind = true;
    } else if (arg == "--all") {
      g_sweep_all = true;
    } else if (arg == "--no-deploy-converge") {
      g_no_deploy_converge = true;
    } else if (arg == "--help" || arg == "-h") {
      print_usage(argv[0]);
      return 0;
    } else {
      std::cerr << "unknown argument: " << arg << "\n";
      print_usage(argv[0]);
      return 2;
    }
  }

  // Logger: stderr → systemd append file.  --verbose raises the level to
  // debug so per-path drift details are visible without keeping them at warn.
  auto logger = utils::get_logger();
  logger->set_level(verbose ? spdlog::level::debug : spdlog::level::info);

  // Must be root for mount operations.  --dry-run only reads mountinfo and
  // reports the planned actions, so it is allowed for any user (used for
  // verification and regression without touching the kernel mount table).
  if (geteuid() != 0 && !g_dry_run) {
    logger->error("am-mount-watch requires root privileges");
    return 2;
  }
  if (g_dry_run) {
    logger->info("DRY RUN: no mount/umount/ACL/group change will be executed");
  }

  if (reset_breaker) {
    breaker_reset();
    logger->info("failure breaker reset by --reset-breaker");
  }

  g_daemon_mode = daemon_mode;
  if (daemon_mode)
    return run_daemon(verbose, force, restore_bind);
  return run_maintenance_cycle(verbose, force, restore_bind);
}

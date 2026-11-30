// DESIGN BACKGROUND
// 新建 AI 用户名的哈希改为随机（不依赖项目路径），因此“项目路径 → AI 用户”
// 的映射必须持久化到本机索引，否则 am cd 无法由路径找到用户。
// DESIGN RATIONALE
// 索引按路径词法规范化后的 SHA-256 命名，单条目单文件：查找 = 一次本机小文件
// 读取（约几十微秒），远快于遍历 /home 下百余个 .am_status（实测 170ms 量级），
// 且完全不 stat 目标项目路径 —— stale BeeGFS bind mount 上的 stat 会进入
// 不可中断 D 状态，使 am cd 永久卡死（issue 2026-06-23-stale-mount-d-state）。
// 写入走临时文件 + rename，避免半写文件；非 root 写失败只降级为日志。
// EVIDENCE
// tests/unit/test_ai_user_index.cpp 覆盖登记/查找/反注册/规范化与扫描兜底；
// am cd 的 fast path 只依赖本文件，不触碰项目挂载点。

#include "ai_mirror/core/ai_user_index.hpp"

#include "ai_mirror/core/ai_user_hash.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/unique_fd.hpp"

#include <algorithm>
#include <array>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <unistd.h>
#include <vector>

#include <openssl/evp.h>

namespace ai_mirror::core {
namespace {

constexpr std::size_t kMaxIndexFileSize = 64 * 1024;

std::string sha256_hex(std::string_view input) {
  unsigned char digest[32];
  unsigned int digest_len = 0;
  const char *data = input.empty() ? "" : input.data();
  if (EVP_Digest(data, input.size(), digest, &digest_len, EVP_sha256(),
                 nullptr) != 1 ||
      digest_len != 32) {
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (unsigned char byte : digest) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0f]);
  }
  return out;
}

// 只接受 "ai_" + 12 位小写 base36，拒绝被篡改的索引条目。
bool is_ai_username(std::string_view name) {
  constexpr std::string_view kPrefix = "ai_";
  return name.size() == kPrefix.size() + kAiUserHashLength &&
         name.compare(0, kPrefix.size(), kPrefix) == 0 &&
         is_valid_ai_user_hash(name.substr(kPrefix.size()));
}

std::optional<std::string> read_small_file(const fs::path &path) {
  utils::unique_fd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  if (!fd) {
    return std::nullopt;
  }
  std::string content;
  content.resize(4096);
  std::size_t total = 0;
  while (true) {
    if (total + 1 >= content.size()) {
      if (content.size() >= kMaxIndexFileSize) {
        return std::nullopt;
      }
      content.resize(std::min(content.size() * 2, kMaxIndexFileSize));
    }
    const ssize_t n =
        ::read(fd.get(), content.data() + total, content.size() - total - 1);
    if (n < 0) {
      return std::nullopt;
    }
    if (n == 0) {
      break;
    }
    total += static_cast<std::size_t>(n);
  }
  content.resize(total);
  return content;
}

std::optional<AiUserIndexEntry>
read_entry_file(const fs::path &path, std::string_view expected_path) {
  auto content = read_small_file(path);
  if (!content || content->empty()) {
    return std::nullopt;
  }
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(*content);
  } catch (const nlohmann::json::parse_error &) {
    return std::nullopt;
  }
  const std::string project_path = j.value("project_path", "");
  const std::string username = j.value("username", "");
  if (project_path.empty() || !is_ai_username(username)) {
    return std::nullopt;
  }
  if (ai_user_index_normalize_path(project_path) !=
      ai_user_index_normalize_path(expected_path)) {
    return std::nullopt;
  }
  return AiUserIndexEntry{project_path, username};
}

fs::path entry_path(const fs::path &index_root, std::string_view path) {
  return index_root /
         (sha256_hex(ai_user_index_normalize_path(path)) + ".json");
}

bool write_entry_file(const fs::path &file, const std::string &content) {
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  if (ec) {
    return false;
  }
  fs::path tmp = file;
  tmp += ".tmp." + std::to_string(::getpid());
  utils::unique_fd fd(
      ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
             0644));
  if (!fd) {
    return false;
  }
  if (::write(fd.get(), content.c_str(), content.size()) !=
      static_cast<ssize_t>(content.size())) {
    fd.reset();
    ::unlink(tmp.c_str());
    return false;
  }
  fd.reset();
  if (::rename(tmp.c_str(), file.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

} // namespace

fs::path ai_user_index_root() { return fs::path(kAiUserIndexRoot); }

std::string ai_user_index_normalize_path(std::string_view path) {
  if (path.empty()) {
    return {};
  }
  std::string normalized =
      fs::path(std::string(path)).lexically_normal().string();
  while (normalized.size() > 1 && normalized.back() == '/') {
    normalized.pop_back();
  }
  return normalized;
}

std::optional<AiUserIndexEntry>
ai_user_index_lookup(std::string_view project_path,
                     const fs::path &index_root) {
  if (project_path.empty()) {
    return std::nullopt;
  }
  return read_entry_file(entry_path(index_root, project_path), project_path);
}

bool ai_user_index_register(std::string_view project_path,
                            std::string_view username,
                            const fs::path &index_root) {
  if (project_path.empty() || !is_ai_username(username)) {
    return false;
  }
  const std::string canonical = ai_user_index_normalize_path(project_path);
  nlohmann::ordered_json j;
  j["project_path"] = canonical;
  j["username"] = std::string(username);
  const fs::path file = entry_path(index_root, canonical);
  if (!write_entry_file(file, j.dump(2) + "\n")) {
    // WARN: 索引写入失败不阻断创建/更新（旧路径哈希兜底查找仍可用），
    // 下一次以 root 身份执行 am update 会重试登记。
    utils::get_logger()->warn("Failed to write AI user index entry: {}",
                              file.string());
    return false;
  }
  return true;
}

bool ai_user_index_unregister_user(std::string_view username,
                                   const fs::path &index_root) {
  if (username.empty()) {
    return false;
  }
  std::error_code ec;
  fs::directory_iterator it(index_root, ec);
  if (ec) {
    return false;
  }
  bool removed = false;
  for (const auto &entry : it) {
    if (!entry.is_regular_file(ec) || ec) {
      continue;
    }
    auto content = read_small_file(entry.path());
    if (!content || content->empty()) {
      continue;
    }
    nlohmann::json j;
    try {
      j = nlohmann::json::parse(*content);
    } catch (const nlohmann::json::parse_error &) {
      continue;
    }
    if (j.value("username", "") != username) {
      continue;
    }
    if (::unlink(entry.path().c_str()) == 0) {
      removed = true;
    }
  }
  return removed;
}

std::optional<AiUserIndexEntry>
ai_user_index_scan(std::string_view project_path, const fs::path &home_root) {
  const std::string wanted = ai_user_index_normalize_path(project_path);
  if (wanted.empty()) {
    return std::nullopt;
  }
  std::error_code ec;
  fs::directory_iterator it(home_root, ec);
  if (ec) {
    return std::nullopt;
  }
  for (const auto &entry : it) {
    const std::string name = entry.path().filename().string();
    if (!is_ai_username(name)) {
      continue;
    }
    auto content = read_small_file(entry.path() / ".am_status");
    if (!content || content->empty()) {
      continue;
    }
    nlohmann::json j;
    try {
      j = nlohmann::json::parse(*content);
    } catch (const nlohmann::json::parse_error &) {
      continue;
    }
    const std::string stored = j.value("project_path", "");
    if (stored.empty()) {
      continue;
    }
    if (ai_user_index_normalize_path(stored) == wanted) {
      return AiUserIndexEntry{stored, name};
    }
  }
  return std::nullopt;
}

} // namespace ai_mirror::core

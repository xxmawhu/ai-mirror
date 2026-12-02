// DESIGN BACKGROUND
// AI 用户 home 目录名需要与项目路径解耦：多台服务器上同一项目路径必须得到
// 不同的 AI 用户，避免跨机同名账号互相干扰；历史用户仍按路径哈希命名。
// DESIGN RATIONALE
// 新建用户名取 CSPRNG 随机值按 base36 编码 12 位（约 62 bit），字符集仅
// [0-9a-z]，可直接用于 Linux 用户名与目录名。旧路径哈希保留为兼容查找通道。
// EVIDENCE
// 12 位 base36 约 62 bit，碰撞概率可忽略；随机源失败返回空串，由调用方
// 拒绝创建。项目路径 → 用户名的映射由 ai_user_index 持久化。

#include "ai_mirror/core/ai_user_hash.hpp"

#include <algorithm>
#include <array>
#include <vector>

#include <openssl/evp.h>
#include <openssl/rand.h>

namespace ai_mirror::core {
namespace {

constexpr std::size_t kSha256Bytes = 32;

std::array<unsigned char, kSha256Bytes> sha256_digest(std::string_view input,
                                                      bool &ok) {
  std::array<unsigned char, kSha256Bytes> digest{};
  unsigned int digest_len = 0;
  const char *data = input.empty() ? "" : input.data();
  ok = EVP_Digest(data, input.size(), digest.data(), &digest_len, EVP_sha256(),
                  nullptr) == 1 &&
       digest_len == kSha256Bytes;
  return digest;
}

} // namespace

std::string sha256_hex(std::string_view input) {
  bool digest_ok = false;
  const auto digest = sha256_digest(input, digest_ok);
  if (!digest_ok) {
    return {};
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(kSha256Bytes * 2);
  for (unsigned char byte : digest) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0F]);
  }
  return out;
}

std::string make_ai_user_hash(std::string_view seed) {
  bool digest_ok = false;
  const auto digest = sha256_digest(seed, digest_ok);
  if (!digest_ok) {
    return {};
  }

  // 每轮按 36 取余并整除，剩余数值严格递减；高位零字节被移除，
  // 因此循环在至多 kSha256Bytes * 8 / log2(36) 轮后必然终止。
  std::vector<unsigned char> bytes(digest.begin(), digest.end());
  std::string reversed;
  reversed.reserve(52);
  while (!bytes.empty()) {
    unsigned int remainder = 0;
    for (auto &byte : bytes) {
      const unsigned int current = remainder * 256u + byte;
      byte = static_cast<unsigned char>(current / 36u);
      remainder = current % 36u;
    }
    reversed.push_back(kAiUserHashAlphabet[remainder]);
    while (!bytes.empty() && bytes.front() == 0) {
      bytes.erase(bytes.begin());
    }
  }

  std::reverse(reversed.begin(), reversed.end());
  if (reversed.size() < kAiUserHashLength) {
    reversed.insert(0, kAiUserHashLength - reversed.size(), '0');
  }
  return reversed.substr(0, kAiUserHashLength);
}

std::string make_random_ai_user_hash() {
  // 12 位 base36 需要 12 个独立均匀取样。252 = 36 * 7，故拒绝 >= 252 的
  // 字节即可保持均匀分布；单轮 24 字节足以填满 12 位，最多 4 轮（失败概率
  // 约 (5/256)^96），仍失败则返回空串，由调用方拒绝创建（fail-closed）。
  std::array<unsigned char, 24> buf{};
  std::string out;
  out.reserve(kAiUserHashLength);
  for (int attempt = 0; attempt < 4 && out.size() < kAiUserHashLength;
       ++attempt) {
    if (RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1) {
      return {};
    }
    for (unsigned char byte : buf) {
      if (byte >= 252) {
        continue;
      }
      out.push_back(kAiUserHashAlphabet[byte % 36]);
      if (out.size() == kAiUserHashLength) {
        break;
      }
    }
  }
  if (out.size() != kAiUserHashLength) {
    return {};
  }
  return out;
}

bool is_valid_ai_user_hash(std::string_view value) {
  if (value.size() != kAiUserHashLength) {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char c) {
    return kAiUserHashAlphabet.find(c) != std::string_view::npos;
  });
}

} // namespace ai_mirror::core

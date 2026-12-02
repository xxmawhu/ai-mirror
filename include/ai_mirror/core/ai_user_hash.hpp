#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ai_mirror::core {

/// 哈希长度（字符数）。
inline constexpr std::size_t kAiUserHashLength = 12;
/// 哈希字符集（小写 base36）。
inline constexpr std::string_view kAiUserHashAlphabet =
    "0123456789abcdefghijklmnopqrstuvwxyz";

/// SHA-256 十六进制摘要（小写，64 字符）。
/// @param input 待哈希字节串
/// @return 64 位小写十六进制串；SHA-256 不可用时返回空串
std::string sha256_hex(std::string_view input);

/// 由种子生成 AI 用户哈希：SHA-256 后按 base36 截取 kAiUserHashLength 位。
/// 旧布局（2026-11 前创建的用户）用项目路径作种子，保留该函数仅用于
/// 兼容查找；新建用户一律使用 make_random_ai_user_hash()。
/// @param seed 稳定种子，历史调用方传规范绝对项目路径
/// @return 12 位小写 base36 字符串；SHA-256 不可用时为空串
std::string make_ai_user_hash(std::string_view seed);

/// 生成随机 AI 用户哈希：不依赖项目路径，每次调用独立取样。
/// 同一项目路径在不同服务器上得到不同用户名（多机隔离要求）。
/// @return 12 位小写 base36 字符串；随机源不可用时为空串
std::string make_random_ai_user_hash();

/// 判断字符串是否为合法 AI 用户哈希。
/// @param value 待校验字符串
/// @return 长度与字符集均合法时为 true
bool is_valid_ai_user_hash(std::string_view value);

} // namespace ai_mirror::core

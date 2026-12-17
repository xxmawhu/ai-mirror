#pragma once

#include <string>

namespace ai_mirror::core {

/// passwd 中存在但无法正常工作的 AI 用户（孤儿）。
/// 判据是确定性的文件系统事实：home 目录缺失，或 home 下 `.am_status` 缺失。
struct OrphanUserInfo {
  std::string username;
  std::string home_dir;
  bool home_missing = false;
  bool state_missing = false;
};

/// 对单个 passwd 条目做孤儿判定（不修改任何东西）。
/// home 缺失优先；home 存在时再检查 `.am_status` 是否为常规文件。
OrphanUserInfo classify_ai_user_account(const std::string &username,
                                        const std::string &home_dir);

} // namespace ai_mirror::core

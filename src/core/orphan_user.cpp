// DESIGN BACKGROUND
// `am health`/`am list` must surface AI accounts whose home directory or
// `.am_status` disappeared (manual cleanup, failed migration).  The decision is
// kept in a tiny standalone unit so it can be unit-tested without root and
// without a real passwd database.
//
// DESIGN RATIONALE
// Only deterministic file-system facts are used: home is a directory, and
// `<home>/.am_status` is a regular file.  No activity thresholds.
//
// EVIDENCE
// issue e5ad812c (2026-12-17): `ai_xpcizlzrj6g6` had no home; `imaxx_4c352f`
// pointed at a removed project directory.
#include "ai_mirror/core/orphan_user.hpp"
#include "ai_mirror/core/ai_user_home.hpp"

#include <system_error>

namespace ai_mirror::core {

OrphanUserInfo classify_ai_user_account(const std::string &username,
                                        const std::string &home_dir) {
  OrphanUserInfo info;
  info.username = username;
  info.home_dir = home_dir;

  const std::filesystem::path home(home_dir);
  std::error_code ec;
  info.home_missing = !std::filesystem::is_directory(home, ec);
  if (!info.home_missing) {
    info.state_missing = !std::filesystem::is_regular_file(
        home / std::string(kAiUserStatusFileName), ec);
  }
  return info;
}

} // namespace ai_mirror::core

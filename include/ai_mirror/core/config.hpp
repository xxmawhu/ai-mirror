#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace ai_mirror::core {

struct SSHKeyEntry {
  std::string name;
  std::string public_key;
};

struct Config {
  struct UserConfig {
    std::string prefix = "i";
    std::vector<fs::path> allowed_bases; // extra allowed base paths beyond
                                         // $HOME (e.g. BeeGFS mount points)
  } user;

  /// 单个挂载项：路径与挂载模式。
  struct MountSpec {
    fs::path path;
    bool read_only{true};
  };

  struct MountConfig {
    std::vector<fs::path> paths;       // 只读挂载列表
    std::vector<fs::path> write_paths; // 可读可写挂载列表
    // 复制文件列表：不做挂载，把主用户文件复制到 AI home，属主为主用户、
    // 权限无写位（脚本保留执行位）。用于 shell 入口等单文件配置项。
    std::vector<fs::path> copy_files;
    // 配置文件中的原始字符串（未做 ~ 展开）。root 进程（sudo 提升后的
    // am）用 get_effective_home() 展开 "~" 会得到 /root，
    // 必须保留原文才能按「主用户 home」重新展开。
    std::vector<std::string> raw_paths;
    std::vector<std::string> raw_write_paths;
    std::vector<std::string> raw_copy_files;
  } mount;

  struct SSHConfig {
    std::string key_type = "ed25519";
    fs::path key_path;
    fs::path ai_default_key;
  } ssh;

  struct AiUserConfig {
    std::vector<std::string>
        groups; // supplementary groups for ai-user (e.g. "docker")
  } ai_user;

  fs::path config_path;
  bool loaded = false;
  std::string load_error;

  /// 返回挂载清单：paths 只读、write_paths 可写，同一路径可写优先。
  /// @return 已去重的挂载项列表（同一路径只出现一次）
  std::vector<MountSpec> mount_specs() const;
};

class ConfigParser {
public:
  static Config load(const fs::path &config_path);
  static Config load_default();
  static bool save(const Config &config, const fs::path &config_path);
  static Config create_default_config(const fs::path &config_path);

  /// 返回自动生成配置使用的只读挂载清单（每实体 3 条目录项）。
  /// @return 相对主用户 home 的目录列表，顺序固定。
  static std::vector<fs::path> default_mount_paths();

  /// 返回平台固定入口文件集（不做挂载，按 copy_files 复制到 AI home）。
  /// 这 5 项是 shell/git 读取的固定入口，任何配置都必须受 copy_files 属主
  /// 口径保护；`am update` 的有效复制集合 = 配置 copy_files ∪ 本集合。
  /// @return 相对主用户 home 的路径列表，顺序固定。
  static std::vector<fs::path> platform_copy_files();

private:
  static fs::path expand_path(const std::string &path);
  static fs::path resolve_home(const fs::path &path);
};

} // namespace ai_mirror::core

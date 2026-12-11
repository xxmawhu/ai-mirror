// DESIGN BACKGROUND
// 配置文件（.ai-mirror.toml）加载/保存与默认值的唯一入口：安全校验（属主、权限、
// 软链目标）→ TOML 解析 → 路径展开；自动生成配置的挂载清单由
// default_mount_paths() 提供。
//
// DESIGN RATIONALE
// 默认清单按「每条必须对应一个真实读取方」维护：缺 ~/.bash_profile 时登录 shell
// 读不到 rc，缺 ~/.local/lib 时平台 python CLI
// 缺失依赖；源目录为空（~/.share）与 bash 从不读取的 ~/.profile 不占挂载条目。
//
// EVIDENCE
// 逐条目消费方取证与存量收敛：plan/20261210_mount-entries-reduction.md；
// 单测：tests/unit/test_config_mount.cpp（defaults: eight minimal entries）。

#include "ai_mirror/core/config.hpp"
#include "ai_mirror/core/path_key.hpp"
#include "ai_mirror/security/path_validator.hpp"
#include "ai_mirror/utils/logger.hpp"
#include "ai_mirror/utils/shell.hpp"
#include "ai_mirror/utils/unique_fd.hpp"
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <toml.hpp>

namespace ai_mirror::core {

static constexpr size_t MAX_CONFIG_SIZE = 1048576;

// Detect existing standard SSH key, return path if found, empty otherwise
static fs::path detect_existing_ssh_key(const fs::path &ssh_dir) {
  // Priority: ed25519 > rsa > ecdsa
  std::vector<std::string> standard_keys = {"id_ed25519", "id_rsa", "id_ecdsa"};
  std::error_code ec;
  for (const auto &key : standard_keys) {
    fs::path key_path = ssh_dir / key;
    if (fs::exists(key_path, ec) && !ec) {
      return key_path;
    }
  }
  return {};
}

// SSH 登录 key 默认值唯一入口：优先已存在的标准 key，否则用 ai-mirror。
// 曾有三处各自展开同一段回退逻辑（load 的 key_path 分支、load_default 的
// 安全校验失败分支与无配置文件分支），任一处改动都会让行为分叉。
static void apply_default_ssh_key(Config &config) {
  fs::path ssh_dir = fs::path(utils::get_effective_home()) / ".ssh";
  fs::path detected = detect_existing_ssh_key(ssh_dir);
  if (!detected.empty()) {
    config.ssh.key_path = detected;
    utils::get_logger()->debug("Auto-detected SSH key: {}", detected.string());
    return;
  }
  config.ssh.key_path = ssh_dir / "ai-mirror";
  utils::get_logger()->info("No standard SSH key found, will use: {}",
                            config.ssh.key_path.string());
}

static bool validate_config_file_security(const fs::path &p) {
  struct stat st;
  if (lstat(p.c_str(), &st) != 0) {
    return false;
  }

  uid_t expected_uid = utils::get_login_uid();
  if (expected_uid == 0)
    expected_uid = getuid();

  if (S_ISLNK(st.st_mode)) {
    // Symlink allowed: validate target file security
    struct stat target_st;
    if (stat(p.c_str(), &target_st) != 0) {
      utils::get_logger()->error(
          "Config symlink target does not exist or cannot be resolved: {}",
          p.string());
      return false;
    }
    if (target_st.st_uid != expected_uid) {
      utils::get_logger()->error("Config symlink target not owned by expected "
                                 "user (uid {} != {}), rejecting: {}",
                                 target_st.st_uid, expected_uid, p.string());
      return false;
    }
    if (target_st.st_mode & (S_IWGRP | S_IWOTH)) {
      utils::get_logger()->warn(
          "Config symlink target is group/world writable: {}", p.string());
    }
    utils::get_logger()->info("Config file is a symlink, target validated: {}",
                              p.string());
    return true;
  }

  if (st.st_uid != expected_uid) {
    utils::get_logger()->error(
        "Config file not owned by expected user (uid {} != {}), rejecting: {}",
        st.st_uid, expected_uid, p.string());
    return false;
  }
  if (st.st_mode & (S_IWGRP | S_IWOTH)) {
    utils::get_logger()->warn("Config file is group/world writable: {}",
                              p.string());
  }
  return true;
}

static std::string toml_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '"':
      out += "\\\"";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      out += c;
      break;
    }
  }
  return out;
}

fs::path ConfigParser::resolve_home(const fs::path &p) {
  auto str = p.string();
  if (str == "~") {
    return fs::path(utils::get_effective_home());
  }
  if (str.size() >= 2 && str[0] == '~' && str[1] == '/') {
    return fs::path(utils::get_effective_home()) / str.substr(2);
  }
  if (str.size() > 1 && str[0] == '~') {
    auto slash_pos = str.find('/');
    std::string username = (slash_pos == std::string::npos)
                               ? str.substr(1)
                               : str.substr(1, slash_pos - 1);
    std::string rest =
        (slash_pos == std::string::npos) ? "" : str.substr(slash_pos + 1);
    std::string home = utils::get_home_dir(username);
    if (home.empty())
      return p;
    return rest.empty() ? fs::path(home) : fs::path(home) / rest;
  }
  return p;
}

fs::path ConfigParser::expand_path(const std::string &path) {
  return resolve_home(fs::path(path));
}

std::vector<Config::MountSpec> Config::mount_specs() const {
  std::vector<MountSpec> specs;
  // 挂载去重按 path_key() 归一（去尾斜杠），否则 "/data/x/" 与 "/data/x"
  // 会被当成两个挂载。路径键实现见 path_key.hpp，不在此处重复。
  auto upsert = [&specs](const fs::path &p, bool read_only) {
    const std::string key = path_key(p);
    for (auto &spec : specs) {
      if (path_key(spec.path) == key) {
        // 同一路径同时出现在两个列表时按可写处理（显式可写优先）
        if (!read_only) {
          spec.read_only = false;
        }
        return;
      }
    }
    MountSpec spec;
    spec.path = p;
    spec.read_only = read_only;
    specs.push_back(std::move(spec));
  };

  for (const auto &p : mount.paths) {
    upsert(p, true);
  }
  for (const auto &p : mount.write_paths) {
    upsert(p, false);
  }
  return specs;
}

Config ConfigParser::load(const fs::path &config_path) {
  Config config;
  config.config_path = config_path;

  std::error_code ec;
  auto file_size = fs::file_size(config_path, ec);
  if (ec || file_size > MAX_CONFIG_SIZE) {
    utils::get_logger()->error(
        "Config file too large or inaccessible (size={}, max={}): {}",
        ec ? 0 : file_size, MAX_CONFIG_SIZE, config_path.string());
    return config;
  }

  try {
    auto data = toml::parse(config_path.string());

    if (data.as_table().contains("user")) {
      try {
        auto &user = data["user"];
        if (user.as_table().contains("prefix")) {
          config.user.prefix = toml::get<std::string>(user["prefix"]);
        }
        if (user.as_table().contains("allowed_bases")) {
          auto bases =
              toml::get<std::vector<std::string>>(user["allowed_bases"]);
          for (const auto &b : bases) {
            fs::path expanded = expand_path(b);
            // Replace {user} placeholder with actual username
            std::string base_str = expanded.string();
            size_t pos = base_str.find("{user}");
            if (pos != std::string::npos) {
              std::string main_user = utils::get_effective_username();
              base_str.replace(pos, 6, main_user);
              expanded = fs::path(base_str);
            }
            config.user.allowed_bases.push_back(expanded);
          }
        }
      } catch (const std::exception &e) {
        std::string field_err = std::string("user section: ") + e.what();
        config.load_error +=
            (config.load_error.empty() ? "" : "; ") + field_err;
        utils::get_logger()->warn("Config field error: {}", field_err);
      }
    }

    if (data.as_table().contains("mount")) {
      auto &mount = data["mount"];
      if (mount.as_table().contains("shared_root")) {
        try {
          const auto raw = toml::get<std::string>(mount["shared_root"]);
          // 空字符串 = 关闭共享视图（回滚到每实体 bind）；expand_path 对空
          // 串会返回 home，必须单独判空。
          config.mount.shared_root =
              raw.empty() ? fs::path{} : expand_path(raw);
        } catch (const std::exception &e) {
          std::string field_err = std::string("mount.shared_root: ") + e.what();
          config.load_error +=
              (config.load_error.empty() ? "" : "; ") + field_err;
          utils::get_logger()->warn("Config field error: {}", field_err);
        }
      }
      if (mount.as_table().contains("paths")) {
        try {
          auto paths = toml::get<std::vector<std::string>>(mount["paths"]);
          for (const auto &p : paths) {
            config.mount.raw_paths.push_back(p);
            config.mount.paths.push_back(expand_path(p));
          }
        } catch (const std::exception &e) {
          std::string field_err = std::string("mount.paths: ") + e.what();
          config.load_error +=
              (config.load_error.empty() ? "" : "; ") + field_err;
          utils::get_logger()->warn("Config field error: {}", field_err);
        }
      }
      if (mount.as_table().contains("write_paths")) {
        try {
          auto write_paths =
              toml::get<std::vector<std::string>>(mount["write_paths"]);
          for (const auto &p : write_paths) {
            config.mount.raw_write_paths.push_back(p);
            config.mount.write_paths.push_back(expand_path(p));
          }
        } catch (const std::exception &e) {
          std::string field_err = std::string("mount.write_paths: ") + e.what();
          config.load_error +=
              (config.load_error.empty() ? "" : "; ") + field_err;
          utils::get_logger()->warn("Config field error: {}", field_err);
        }
      }
      if (mount.as_table().contains("copy_files")) {
        try {
          auto copy_files =
              toml::get<std::vector<std::string>>(mount["copy_files"]);
          for (const auto &p : copy_files) {
            config.mount.raw_copy_files.push_back(p);
            config.mount.copy_files.push_back(expand_path(p));
          }
        } catch (const std::exception &e) {
          std::string field_err = std::string("mount.copy_files: ") + e.what();
          config.load_error +=
              (config.load_error.empty() ? "" : "; ") + field_err;
          utils::get_logger()->warn("Config field error: {}", field_err);
        }
      }
    }

    if (data.as_table().contains("ssh")) {
      try {
        auto &ssh = data["ssh"];
        if (ssh.as_table().contains("key_type")) {
          config.ssh.key_type = toml::get<std::string>(ssh["key_type"]);
        }
        if (ssh.as_table().contains("key_path")) {
          config.ssh.key_path =
              expand_path(toml::get<std::string>(ssh["key_path"]));
        } else {
          apply_default_ssh_key(config);
        }
        if (ssh.as_table().contains("ai_default_key")) {
          config.ssh.ai_default_key =
              expand_path(toml::get<std::string>(ssh["ai_default_key"]));
        }
      } catch (const std::exception &e) {
        std::string field_err = std::string("ssh: ") + e.what();
        config.load_error +=
            (config.load_error.empty() ? "" : "; ") + field_err;
        utils::get_logger()->warn("Config field error: {}", field_err);
      }
    }

    if (data.as_table().contains("ai-user")) {
      try {
        auto &ai_user = data["ai-user"];
        if (ai_user.as_table().contains("groups")) {
          auto groups = toml::get<std::vector<std::string>>(ai_user["groups"]);
          for (const auto &g : groups) {
            // Security: filter out invalid group names
            if (g.empty() || g.find("ai-mirror") != std::string::npos) {
              utils::get_logger()->warn(
                  "Ignoring invalid/ai-mirror group in config: {}", g);
              continue;
            }
            config.ai_user.groups.push_back(g);
          }
          if (!config.ai_user.groups.empty()) {
            std::string group_list;
            for (size_t i = 0; i < config.ai_user.groups.size(); ++i) {
              if (i > 0)
                group_list += ", ";
              group_list += config.ai_user.groups[i];
            }
            utils::get_logger()->debug(
                "Loaded ai-user supplementary groups: {}", group_list);
          }
        }
      } catch (const std::exception &e) {
        std::string field_err = std::string("ai-user: ") + e.what();
        config.load_error +=
            (config.load_error.empty() ? "" : "; ") + field_err;
        utils::get_logger()->warn("Config field error: {}", field_err);
      }
    }

    config.loaded = true;
  } catch (const std::exception &e) {
    config.load_error = std::string("TOML parse error: ") + e.what();
    utils::get_logger()->warn("Failed to parse config: {}, using defaults",
                              config.load_error);
  } catch (...) {
    config.load_error = "Unknown error during config parsing";
    utils::get_logger()->warn(
        "Failed to parse config: unknown error, using defaults");
  }

  return config;
}

// Atomic config file creation with TOCTOU protection:
// 1. O_CREAT|O_EXCL: Rejects if file already exists (prevents pre-placement
// attacks)
// 2. O_NOFOLLOW: Rejects symlink targets (prevents symlink attacks)
// 3. EEXIST case: Verify file exists rather than blindly trusting errno
// 4. Cleanup on write failure: Remove newly created empty file
static bool try_auto_create_config(const fs::path &config_path) {
  auto parent = config_path.parent_path();
  if (!parent.empty()) {
    if (!security::safe_create_directories(parent)) {
      utils::get_logger()->warn("Failed to create parent directory: {}",
                                parent.string());
      return false;
    }
  }

  utils::unique_fd ufd(open(config_path.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
  if (!ufd) {
    if (errno == EEXIST) {
      return fs::exists(config_path);
    }
    utils::get_logger()->warn("Failed to create config (O_EXCL|O_NOFOLLOW): {}",
                              config_path.string());
    return false;
  }
  ufd.reset();

  uid_t login_uid = utils::get_login_uid();
  if (login_uid != 0) {
    if (chown(config_path.c_str(), login_uid, (gid_t)-1) != 0) {
      utils::get_logger()->warn("Failed to chown config to uid {}: {}",
                                login_uid, strerror(errno));
    }
  }

  auto default_cfg = ConfigParser::create_default_config(config_path);
  if (!ConfigParser::save(default_cfg, config_path)) {
    utils::get_logger()->warn("Failed to auto-create config: {}",
                              config_path.string());
    fs::remove(config_path);
    return false;
  }

  utils::get_logger()->info("Auto-created config: {}", config_path.string());
  return true;
}

Config ConfigParser::load_default() {
  fs::path default_path =
      fs::path(utils::get_effective_home()) / ".ai-mirror.toml";

  try_auto_create_config(default_path);

  if (fs::exists(default_path)) {
    if (!validate_config_file_security(default_path)) {
      utils::get_logger()->error(
          "Config file security validation failed, using defaults");
      Config config;
      config.config_path = default_path;
      apply_default_ssh_key(config);
      config.loaded = false;
      return config;
    }
    return load(default_path);
  }

  Config config;
  config.config_path = default_path;
  apply_default_ssh_key(config);
  config.loaded = false;

  return config;
}

std::vector<fs::path> ConfigParser::default_mount_paths() {
  // 最小必要集，逐条取证见 plan/20261210_mount-entries-reduction.md：
  //   ~/.bashrc, ~/.bash_profile  非登录 / 登录 shell 入口
  //   ~/.hushlogin                0 字节，抑制登录 banner
  //   ~/.gitconfig                git 身份与 safe.directory
  //   ~/.git-complete.sh          由 bash_config/bashrc source
  //   ~/.config                   bash_config/git/opencode 配置
  //   ~/.local/bin                平台 CLI
  //   ~/.local/lib                python user-site 依赖
  // 已剔除 ~/.share（源目录 0 条目、无引用）与 ~/.profile（有
  // .bash_profile 时 bash 从不读）。
  return {
      fs::path("~/.bashrc"),          fs::path("~/.bash_profile"),
      fs::path("~/.hushlogin"),       fs::path("~/.gitconfig"),
      fs::path("~/.git-complete.sh"), fs::path("~/.config"),
      fs::path("~/.local/bin"),       fs::path("~/.local/lib"),
  };
}

Config ConfigParser::create_default_config(const fs::path &config_path) {
  Config config;
  config.config_path = config_path;
  config.mount.paths = default_mount_paths();
  config.ssh.key_type = "ed25519";
  // key_path: Leave empty to enable runtime auto-detection (id_ed25519 > id_rsa
  // > id_ecdsa > ai-mirror) ai_default_key: Public key path for authorizing
  // additional key to ai user
  config.ssh.ai_default_key = fs::path("~/.ssh/id_ed25519.pub");

  // Default supplementary groups for ai-user
  // "docker" allows ai-user to use Docker without sudo
  config.ai_user.groups = {"docker"};

  return config;
}

bool ConfigParser::save(const Config &config, const fs::path &config_path) {
  struct stat st;
  if (lstat(config_path.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
    // Symlink allowed: validate target ownership
    uid_t expected_uid = utils::get_login_uid();
    if (expected_uid == 0)
      expected_uid = getuid();
    struct stat target_st;
    if (stat(config_path.c_str(), &target_st) != 0) {
      utils::get_logger()->error("Config symlink target cannot be resolved: {}",
                                 config_path.string());
      return false;
    }
    if (target_st.st_uid != expected_uid) {
      utils::get_logger()->error("Config symlink target not owned by expected "
                                 "user (uid {} != {}), rejecting: {}",
                                 target_st.st_uid, expected_uid,
                                 config_path.string());
      return false;
    }
    // Target is valid - write to the resolved path
    utils::get_logger()->info("Config path is a symlink, target validated: {}",
                              config_path.string());
  }

  fs::path tmp_path = config_path;
  tmp_path += ".tmp";

  utils::unique_fd ufd(
      ::open(tmp_path.c_str(),
             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (!ufd) {
    if (errno == EEXIST) {
      fs::remove(tmp_path);
      ufd.reset(::open(tmp_path.c_str(),
                       O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                       0600));
    }
    if (!ufd) {
      utils::get_logger()->error("Failed to create temp config file: {}",
                                 tmp_path.string());
      return false;
    }
  }

  std::ostringstream oss;
  oss << "[user]\n"
      << "prefix = \"" << toml_escape(config.user.prefix) << "\"\n";
  if (!config.user.allowed_bases.empty()) {
    oss << "allowed_bases = [\n";
    for (const auto &b : config.user.allowed_bases) {
      oss << "    \"" << toml_escape(b.string()) << "\",\n";
    }
    oss << "]\n";
  }
  oss << "\n[mount]\n"
      << "paths = [\n";
  for (const auto &p : config.mount.paths) {
    oss << "    \"" << toml_escape(p.string()) << "\",\n";
  }
  oss << "]\n";
  oss << "shared_root = \"" << toml_escape(config.mount.shared_root.string())
      << "\"\n";
  if (config.mount.write_paths.empty()) {
    oss << "write_paths = []\n";
  } else {
    oss << "write_paths = [\n";
    for (const auto &p : config.mount.write_paths) {
      oss << "    \"" << toml_escape(p.string()) << "\",\n";
    }
    oss << "]\n";
  }
  if (config.mount.copy_files.empty()) {
    oss << "copy_files = []\n";
  } else {
    oss << "copy_files = [\n";
    for (const auto &p : config.mount.copy_files) {
      oss << "    \"" << toml_escape(p.string()) << "\",\n";
    }
    oss << "]\n";
  }
  oss << "\n[ssh]\n"
      << "key_type = \"" << toml_escape(config.ssh.key_type) << "\"\n";
  // Only write key_path if explicitly set; omit to enable runtime
  // auto-detection
  if (!config.ssh.key_path.empty()) {
    oss << "key_path = \"" << toml_escape(config.ssh.key_path.string())
        << "\"\n";
  }
  oss << "ai_default_key = \""
      << toml_escape(config.ssh.ai_default_key.string()) << "\"\n";

  // [ai-user] section
  if (!config.ai_user.groups.empty()) {
    oss << "\n[ai-user]\n"
        << "groups = [\n";
    for (const auto &g : config.ai_user.groups) {
      oss << "    \"" << toml_escape(g) << "\",\n";
    }
    oss << "]\n";
  }

  std::string content = oss.str();
  ssize_t written = ::write(ufd.get(), content.c_str(), content.size());
  ufd.reset();

  if (written != static_cast<ssize_t>(content.size())) {
    utils::get_logger()->error("Failed to write config content: {}",
                               tmp_path.string());
    fs::remove(tmp_path);
    return false;
  }

  std::error_code ec;
  fs::rename(tmp_path, config_path, ec);
  if (ec) {
    utils::get_logger()->error("Atomic rename failed for config: {} -> {}: {}",
                               tmp_path.string(), config_path.string(),
                               ec.message());
    fs::remove(tmp_path);
    return false;
  }

  // When running via sudo, the renamed file is owned by root.
  // Chown to the real user so subsequent ownership checks pass.
  uid_t login_uid = utils::get_login_uid();
  if (login_uid != 0) {
    if (chown(config_path.c_str(), login_uid, (gid_t)-1) != 0) {
      utils::get_logger()->warn(
          "Failed to chown config to uid {} after save: {}", login_uid,
          strerror(errno));
    }
  }

  return true;
}

} // namespace ai_mirror::core

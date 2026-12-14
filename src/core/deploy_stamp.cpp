// 多节点部署收敛的纯逻辑（issue 1268fc31）。
//
// 背景：post-merge 只在 repo-keeper 真正拉到新提交的节点触发，scan lease 跨节点
// 互斥使其余节点永远没有 pull 事件；install.sh 又是节点级安装，结果同一提交只在
// 一个节点落地且没有任何「本节点尚未安装」的记录。
//
// 设计：install.sh 构建成功后写共享 `<build_dir>/.build-stamp`，安装成功后写
// 本机 `/var/lib/ai-mirror/deployed.<hostname>`；开机单次运行的
// am-mount-watch 比较两个 build stamp，drift 时用 systemd-run transient unit
// 执行 `install.sh --deploy-only`（不新增 timer、不跨节点 SSH、不各自 git
// pull）。
//
// 为什么判定放在纯函数：stamp 解析、路径校验、drift 判定与 argv 构造都只依赖
// 字符串/路径，不 stat 共享 worktree（BeeGFS stale mount 会进入不可中断 D
// 状态）， 便于单测边界；文件读写留在调用方。
//
// 安全边界：transient unit 以固定名天然互斥；argv 以独立元素传给 exec_safe，
// 不经过 shell；路径含控制字符或非绝对路径一律拒绝（fail-closed）。

#include "ai_mirror/core/deploy_stamp.hpp"

#include <algorithm>
#include <cctype>

namespace ai_mirror::core {
namespace fs = std::filesystem;

namespace {

bool has_control_or_nul(const std::string &s) {
  return std::any_of(s.begin(), s.end(), [](char c) {
    const unsigned char u = static_cast<unsigned char>(c);
    return u == 0 || u == '\n' || u == '\r';
  });
}

bool is_name_safe(std::string_view name) {
  if (name.empty() || name.size() > 255)
    return false;
  // `.`/`..` 会改变拼接路径的语义（目录自身/父目录），不属于合法主机名或
  // systemd unit 名。
  if (name == "." || name == "..")
    return false;
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
  });
}

bool is_usable_abs_path(const fs::path &p) {
  const std::string s = p.string();
  return !s.empty() && p.is_absolute() && s != "/" && !has_control_or_nul(s);
}

std::string trim(std::string_view s) {
  std::size_t begin = 0;
  std::size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin])) != 0)
    ++begin;
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(s[end - 1])) != 0)
    --end;
  return std::string(s.substr(begin, end - begin));
}

// systemd 对 WorkingDirectory=/ExecStart= 参数做 specifier 展开（`%` 开头），
// 路径里出现 `%` 会被当成未知 specifier 导致 unit 启动失败，故转义为 `%%`。
std::string escape_specifiers(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '%') {
      out += "%%";
    } else {
      out += c;
    }
  }
  return out;
}

} // namespace

StampFields parse_stamp(std::string_view text) {
  StampFields fields;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const auto nl = text.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? text.substr(pos)
                                : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    if (line.empty() || line.front() == '#')
      continue;
    const auto eq = line.find('=');
    if (eq == std::string_view::npos)
      continue;
    const std::string key = trim(line.substr(0, eq));
    if (key.empty())
      continue;
    fields[key] = trim(line.substr(eq + 1));
  }
  return fields;
}

std::string format_stamp(const StampFields &fields) {
  std::string out;
  for (const auto &[key, value] : fields) {
    if (key.empty() || key.find('=') != std::string::npos ||
        has_control_or_nul(key) || has_control_or_nul(value))
      continue;
    out += key;
    out += '=';
    out += value;
    out += '\n';
  }
  return out;
}

std::optional<fs::path> deploy_stamp_path(const fs::path &data_dir,
                                          std::string_view hostname) {
  if (!is_name_safe(hostname))
    return std::nullopt;
  return data_dir / ("deployed." + std::string(hostname));
}

bool deploy_drift(std::string_view expected, std::string_view installed) {
  if (expected.empty() || installed.empty())
    return false;
  return expected != installed;
}

std::vector<std::string>
build_deploy_converge_argv(const fs::path &release_dir,
                           const std::string &unit_name,
                           const fs::path &log_path, std::string *error) {
  if (error != nullptr)
    error->clear();
  if (!is_usable_abs_path(release_dir)) {
    if (error != nullptr)
      *error = "release dir must be an absolute path other than '/': " +
               release_dir.string();
    return {};
  }
  if (!is_name_safe(unit_name)) {
    if (error != nullptr)
      *error = "invalid unit name: " + unit_name;
    return {};
  }
  if (!is_usable_abs_path(log_path)) {
    if (error != nullptr)
      *error = "log path must be an absolute path other than '/': " +
               log_path.string();
    return {};
  }

  const std::string release = escape_specifiers(release_dir.string());
  const std::string log = escape_specifiers(log_path.string());
  return {
      "systemd-run",
      "--unit=" + unit_name,
      "--collect",
      "--quiet",
      "--property=Type=oneshot",
      "--working-directory=" + release,
      "--property=StandardOutput=append:" + log,
      "--property=StandardError=append:" + log,
      "--description=ai-mirror deploy convergence (issue 1268fc31)",
      "/bin/bash",
      release + "/install.sh",
      "--deploy-only",
  };
}

} // namespace ai_mirror::core

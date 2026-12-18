#!/usr/bin/env bash
#
# ai-mirror installer
# Builds from source and installs ai-mirror CLI.
#
# Usage:
#   bash install.sh            # full install (build + deploy, sudo used only when needed)
#   bash install.sh --build    # build only, no sudo needed
#   bash install.sh --deploy-only  # install shared build-release artifacts, no rebuild
#   bash install.sh --clean    # remove installed files (sudo needed)
#
# 部署范围 = 节点级：install.sh 只写执行它的节点（/usr/local/bin、
# /etc/systemd/system、/etc/logrotate.d）。共享 release worktree 下 git pull 只在
# 实际拉取的节点触发 post-merge，其余节点由运维按节点部署。
#
# 权限策略（2026-08-30）：不再预检查 sudo 可用性（旧 require_sudo 在无权限时
# exit 0 静默"成功"，导致生产机以为装好了实为未部署 —— neotrino 免密失效同源）。
# 改为直接执行 sudo 命令：成功即成功，失败（无 sudo/需密码且非交互）由
# set -euo pipefail + trap 生成失败报告并以非零退出 —— 遇到问题明确报错。
# 完整 sudo 权限清单见 docs/install-sudo-permissions.md。
#
set -euo pipefail

# ---- Configuration ----
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build-release"
LOG_DIR="${SCRIPT_DIR}/log"
# 共享 release worktree 下各节点会同时写日志，必须按节点分文件避免相互覆盖。
HOST_NAME="$(uname -n)"
INSTALL_LOG="${LOG_DIR}/install.${HOST_NAME}.log"

PREFIX="${AI_MIRROR_PREFIX:-/usr/local}"
CONFIG_DIR="${AI_MIRROR_CONFIG_DIR:-/etc/ai-mirror}"
DATA_DIR="${AI_MIRROR_DATA_DIR:-/var/lib/ai-mirror}"
BIN_NAME="ai-mirror-bin"
WRAPPER_NAME="am"
BOOT_AUTO_FIX_UNIT="am-boot-auto-fix-all.service"
BOOT_AUTO_FIX_UNIT_PATH="/etc/systemd/system/${BOOT_AUTO_FIX_UNIT}"

# ---- Error Tracking ----
CURRENT_PHASE="init"
ERROR_MSG=""
# ---- Colors ----
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[0;33m'
CYAN='\033[0;36m'
NC='\033[0m'

# ---- Helpers ----
# Screen + log (key status lines only)
_log() {
	local ts
	ts=$(date '+%Y-%m-%d %H:%M:%S')
	local msg="${ts} $1"
	echo -e "$msg"
	# [防御] Permission denied 时静默降级（log 文件被其他用户创建时），set -e 不阻断
	[[ -n "${LOG_DIR_READY:-}" ]] && echo -e "$msg" >>"$INSTALL_LOG" 2>/dev/null || true
}
# Log only (verbose steps — never shown on screen)
_log_file() {
	# [防御] Permission denied 时静默降级，set -e 不阻断
	[[ -n "${LOG_DIR_READY:-}" ]] && echo -e "$(date '+%Y-%m-%d %H:%M:%S') $1" >>"$INSTALL_LOG" 2>/dev/null || true
}

log() { _log "${GREEN}[install]${NC} $*"; }
# warn:降级自error——安装过程中某些步骤失败不影响整体流程（如可选组件缺失），属于预期内可容忍的异常
warn() { _log "${YELLOW}[warn]${NC} $*"; }
error() { _log "${RED}[error]${NC} $*" >&2; }
info() { _log "${CYAN}[info]${NC} $*"; }
# Key step status: the ONLY lines a user sees for routine progress
ok() { _log "${GREEN}[OK]${NC}   $*"; }
# FAIL 属错误输出，须走 stderr（与 error() 一致），便于日志分流
fail() { _log "${RED}[FAIL]${NC} $*" >&2; }

# ---- Error Report ----
generate_fail_report() {
	local exit_code=$?
	# Only generate report on non-zero exit
	[[ $exit_code -eq 0 ]] && return 0
	local report_ts
	report_ts=$(date '+%Y%m%d-%H%M%S')
	local report_file="${LOG_DIR}/install-fail.${HOST_NAME}-${report_ts}.md"

	mkdir -p "${LOG_DIR}" 2>/dev/null || true

	# Atomic write: use tempfile then mv (Rule 11)
	local tmp_file
	tmp_file=$(mktemp "${LOG_DIR}/install-fail-XXXXXX.tmp" 2>/dev/null) || {
		echo "[install] INSTALL FAILED (exit=$exit_code)" >&2
		echo "[install] Cannot write failure report to ${LOG_DIR}/ (Permission denied)" >&2
		return $exit_code
	}

	local report_content
	report_content=$(
		cat <<REPORT_EOF
# ai-mirror Install Failure Report

- **Date**: $(date '+%Y-%m-%d %H:%M:%S')
- **Exit Code**: ${exit_code}
- **Failed Phase**: ${CURRENT_PHASE}
- **Error Message**: ${ERROR_MSG:-unknown (check ${INSTALL_LOG} for details)}

## System Information

| Item | Value |
|------|-------|
| Hostname | $(hostname 2>/dev/null || echo 'N/A') |
| OS | $(cat /etc/os-release 2>/dev/null | grep '^PRETTY_NAME=' | cut -d'"' -f2 || uname -s) |
| Kernel | $(uname -r 2>/dev/null || echo 'N/A') |
| Architecture | $(uname -m 2>/dev/null || echo 'N/A') |
| CPU Cores | $(nproc 2>/dev/null || echo 'N/A') |
| Memory | $(free -h 2>/dev/null | awk '/^Mem:/{print $2}' || echo 'N/A') |
| Disk (root) | $(df -h / 2>/dev/null | awk 'NR==2{print $2" total, "$3" used, "$4" available ("$5" used)"}' || echo 'N/A') |
| g++ | $(g++ -dumpversion 2>/dev/null || echo 'not found') |
| cmake | $(cmake --version 2>/dev/null | head -1 || echo 'not found') |
| make | $(make --version 2>/dev/null | head -1 || echo 'not found') |
| git | $(git --version 2>/dev/null || echo 'not found') |
| ssh | $(ssh -V 2>&1 || echo 'not found') |
| sudo | $(sudo --version 2>/dev/null | head -1 || echo 'not found') |

## Git Information

| Item | Value |
|------|-------|
| Remote URL | $(git -C "${SCRIPT_DIR}" remote get-url origin 2>/dev/null || echo 'no remote configured') |
| Branch | $(git -C "${SCRIPT_DIR}" rev-parse --abbrev-ref HEAD 2>/dev/null || echo 'N/A') |
| Commit | $(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo 'N/A') |
| Commit Date | $(git -C "${SCRIPT_DIR}" log -1 --format='%ci' 2>/dev/null || echo 'N/A') |
| Commit Message | $(git -C "${SCRIPT_DIR}" log -1 --format='%s' 2>/dev/null || echo 'N/A') |
| Dirty | $(if git -C "${SCRIPT_DIR}" diff --quiet 2>/dev/null; then echo 'no'; else echo 'yes'; fi) |

## Build Configuration

| Item | Value |
|------|-------|
| PREFIX | ${PREFIX} |
| CONFIG_DIR | ${CONFIG_DIR} |
| DATA_DIR | ${DATA_DIR} |
| BUILD_DIR | ${BUILD_DIR} |
| Build Type | Release |

## Install Log (last 50 lines)

\`\`\`
$(tail -50 "${INSTALL_LOG}" 2>/dev/null || echo "${INSTALL_LOG} not available")
\`\`\`

## Actions

1. Review the error message and failed phase above
2. Check install log for full details: \`${INSTALL_LOG}\`
3. Fix the issue and re-run on this node: \`bash install.sh\`
REPORT_EOF
	)

	echo -e "$report_content" >"$tmp_file"
	chmod 0644 "$tmp_file"
	mv "$tmp_file" "$report_file"

	echo "" >&2
	echo -e "${RED}[install] INSTALL FAILED${NC}" >&2
	echo -e "${RED}[install] Failure report saved to: ${report_file}${NC}" >&2
	echo -e "${RED}[install] Please review and fix the issue, then re-run install.sh${NC}" >&2

	return $exit_code
}

trap generate_fail_report EXIT

# ---- Phase: Setup ----
phase_setup() {
	CURRENT_PHASE="setup"
	mkdir -p "${LOG_DIR}" 2>/dev/null || true
	mkdir -p "${BUILD_DIR}" 2>/dev/null || true
	LOG_DIR_READY=1

	# [防御] 清空 log 文件可能因权限失败（文件被其他用户创建），静默降级
	: >"$INSTALL_LOG" 2>/dev/null || true

	info "ai-mirror installer v0.1.0 (log: ${INSTALL_LOG})"
	local head_short
	head_short=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)
	_log_file "Install started at $(date -u '+%Y-%m-%dT%H:%M:%SZ') host=${HOST_NAME} head=${head_short}"
	_log_file "PREFIX=${PREFIX} CONFIG_DIR=${CONFIG_DIR} DATA_DIR=${DATA_DIR} host=${HOST_NAME}"
}

# ---- Phase: Install system deps ----
phase_system_deps() {
	CURRENT_PHASE="system_deps"

	local -A pkg_cmd=(
		[cmake]=cmake
		[g++]=g++
		[make]=make
		[git]=git
		[openssh - server]=sshd
		[sudo]=sudo
	)
	local missing=()

	for pkg in "${!pkg_cmd[@]}"; do
		if ! command -v "${pkg_cmd[$pkg]}" &>/dev/null; then
			missing+=("$pkg")
		fi
	done

	if [[ ${#missing[@]} -gt 0 ]]; then
		# [2026-08-30] 移除 sudo 预检查：直接执行，失败即报错（见 main 注释）
		info "Installing missing packages: ${missing[*]}"
		if ! sudo apt-get update -qq 2>&1 | sudo tee -a "$INSTALL_LOG" >/dev/null; then
			ERROR_MSG="apt-get update failed"
			fail "依赖安装失败 (apt-get update)"
			return 1
		fi
		if ! sudo apt-get install -y -qq "${missing[@]}" 2>&1 | sudo tee -a "$INSTALL_LOG" >/dev/null; then
			ERROR_MSG="apt-get install failed for: ${missing[*]}"
			fail "依赖安装失败: ${missing[*]}"
			return 1
		fi
	fi

	# Versions go to log only
	_log_file "g++=$(g++ -dumpversion 2>/dev/null || echo unknown) cmake=$(cmake --version 2>/dev/null | head -1 || echo unknown) git=$(git --version 2>/dev/null || echo unknown)"

	ok "系统依赖"
}

# ---- Build cache guard ----
# release 目录迁移（如 /home/maxx/... → /mnt/beegfs_data/usr/maxx/...）后，
# build-release 内生成的 CMakeCache/Makefile/CMakeFiles 仍记录旧绝对路径，
# cmake 首次重配置直接报
#   The current CMakeCache.txt directory ... is different than the directory ...
# 且该状态不会自愈（迁移整个构建树后连续两次 configure 均失败，已用
# .var/relocA→relocB 复现），会让 post-merge 部署永久失败（issue 32be5e19）。
# 处理方式：配置前预检 + 配置失败按错误签名清理后重试一次。依赖源在
# third_party/，重建构建树不引入联网依赖。
reset_build_dir() {
	local reason="$1"
	# 防误删：只允许清理 ${SCRIPT_DIR}/build* 之下的目录
	case "$BUILD_DIR" in
	"${SCRIPT_DIR}"/build*) ;;
	*)
		ERROR_MSG="Refusing to reset build dir outside project: ${BUILD_DIR}"
		return 1
		;;
	esac
	_log_file "build cache reset (${reason}): ${BUILD_DIR}"
	info "清理陈旧构建缓存（${reason}）"
	if ! rm -rf "${BUILD_DIR}" || ! mkdir -p "${BUILD_DIR}"; then
		ERROR_MSG="Failed to reset build dir: ${BUILD_DIR}"
		return 1
	fi
	return 0
}

# 缓存记录的构建/源码绝对路径与当前不一致时返回 0（陈旧）。
build_cache_is_stale() {
	local cache="${BUILD_DIR}/CMakeCache.txt"
	[[ -f "$cache" ]] || return 1
	local recorded
	recorded=$(grep -m1 '^CMAKE_CACHEFILE_DIR:INTERNAL=' "$cache" 2>/dev/null | cut -d= -f2-)
	if [[ -n "$recorded" && "$recorded" != "$BUILD_DIR" ]]; then
		_log_file "stale cache: CMAKE_CACHEFILE_DIR=${recorded} != ${BUILD_DIR}"
		return 0
	fi
	recorded=$(grep -m1 '^CMAKE_HOME_DIRECTORY:INTERNAL=' "$cache" 2>/dev/null | cut -d= -f2-)
	if [[ -n "$recorded" && "$recorded" != "$SCRIPT_DIR" ]]; then
		_log_file "stale cache: CMAKE_HOME_DIRECTORY=${recorded} != ${SCRIPT_DIR}"
		return 0
	fi
	return 1
}

# ---- Phase: Build ----
phase_build() {
	CURRENT_PHASE="build"
	info "构建中 (C++20)..."

	# [防御] build dir 创建失败时静默降级（Permission denied）
	mkdir -p "${BUILD_DIR}" 2>/dev/null || true

	local head_short
	head_short=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)

	# Check CMakeLists.txt content hash for reliable change detection
	# (timestamp -nt fails when git pull or cp -p preserves timestamps)
	local cmake_hash_file="${BUILD_DIR}/.cmake-lists-hash"
	local current_hash prev_hash=""
	current_hash=$(md5sum "${SCRIPT_DIR}/CMakeLists.txt" 2>/dev/null | cut -d' ' -f1 || echo "no-hash")
	[[ -f "$cmake_hash_file" ]] && prev_hash=$(cat "$cmake_hash_file" 2>/dev/null || echo "")

	local need_configure=false
	if build_cache_is_stale; then
		need_configure=true
		if ! reset_build_dir "stale CMake cache path"; then
			fail "构建失败 (清理陈旧缓存)"
			return 1
		fi
	fi
	if [[ ! -f "${BUILD_DIR}/CMakeCache.txt" ]]; then
		need_configure=true
	elif [[ ! -f "${BUILD_DIR}/Makefile" ]]; then
		need_configure=true
	elif [[ "$current_hash" != "$prev_hash" ]]; then
		_log_file "CMakeLists.txt changed (hash: ${prev_hash:-none} -> $current_hash)"
		need_configure=true
	else
		# cache_mtime intentionally removed: we use find -newer below which is
		# more reliable (handles mtime comparison correctly across filesystems)
		local newer_src
		newer_src=$(find "${SCRIPT_DIR}/src" "${SCRIPT_DIR}/include" \
			-type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \) \
			-newer "${BUILD_DIR}/CMakeCache.txt" -print -quit 2>/dev/null)
		if [[ -n "$newer_src" ]]; then
			need_configure=true
		fi
	fi
	# 构建戳必须对应当前 HEAD：仅改非源码文件（如 install.sh/文档）时
	# 源码 mtime 不触发 reconfigure，version.hpp 会残留旧 commit 戳。
	local existing_stamp
	existing_stamp=$(artifact_build_stamp 2>/dev/null || true)
	if [[ -n "$existing_stamp" && "$head_short" != "unknown" && "$existing_stamp" != "$head_short" ]]; then
		_log_file "build stamp drift: build=${existing_stamp} head=${head_short}"
		need_configure=true
	fi
	_log_file "need_configure=$need_configure host=${HOST_NAME} head=${head_short}"

	if $need_configure; then
		local -a configure_args=(
			-S "${SCRIPT_DIR}"
			-B "${BUILD_DIR}"
			-DCMAKE_CXX_COMPILER=g++
			-DCMAKE_BUILD_TYPE=Release
		)
		# 失败签名：目录迁移遗留缓存，可自动清理恢复
		local stale_signature='is different than the directory|does not match the source'
		local configure_ok=false
		local log_offset
		log_offset=$(stat -c %s "$INSTALL_LOG" 2>/dev/null || echo 0)
		if cmake "${configure_args[@]}" >>"$INSTALL_LOG" 2>&1; then
			configure_ok=true
		elif tail -c "+$((log_offset + 1))" "$INSTALL_LOG" 2>/dev/null | grep -qaE "$stale_signature"; then
			# [log-review] warn:降级自error——陈旧缓存属可自动恢复的环境漂移
			warn "检测到目录迁移遗留的 CMake 缓存，清理后重试"
			if reset_build_dir "stale CMake cache on configure" &&
				cmake "${configure_args[@]}" >>"$INSTALL_LOG" 2>&1; then
				configure_ok=true
				_log_file "configure retry after cache reset: OK"
			fi
		fi
		if ! $configure_ok; then
			ERROR_MSG="CMake configure failed"
			fail "构建失败 (cmake 配置)"
			{
				echo ""
				echo "── cmake 配置错误 ──"
				grep -i -E "CMake (Error|Warning)|^CMake Error|error:" "$INSTALL_LOG" 2>/dev/null ||
					tail -15 "$INSTALL_LOG" 2>/dev/null
				echo "────────────────────"
			} >&2
			return 1
		fi
		# Save hash after successful configure (only if cmake succeeded)
		echo "$current_hash" >"$cmake_hash_file" 2>/dev/null || true
	fi

	if ! cmake --build "${BUILD_DIR}" -j"$(nproc)" >>"$INSTALL_LOG" 2>&1; then
		ERROR_MSG="Build compilation failed"
		fail "构建失败 (编译)"
		{
			echo ""
			echo "── 编译错误 ──"
			grep -i -E "error:|fatal error:|undefined reference|cannot find|CMake Error" "$INSTALL_LOG" 2>/dev/null |
				head -30 ||
				tail -15 "$INSTALL_LOG" 2>/dev/null
			echo "──────────────"
		} >&2
		return 1
	fi

	local build_stamp build_sha256
	build_stamp=$(binary_build_stamp 2>/dev/null || true)
	build_sha256=$(sha256sum "${BUILD_DIR}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1 || true)
	# 构建产物自带戳：deploy-only / summary 用它判定产物对应当前 HEAD
	printf '%s\n' "${build_stamp:-unknown}" >"${BUILD_DIR}/bin/${BIN_NAME}.build" 2>/dev/null || true
	_log_file "build_result host=${HOST_NAME} head=${head_short} build=${build_stamp:-unknown} sha256=${build_sha256:-unknown}"

	ok "构建"
}

# ---- Phase: Verify ----
phase_verify() {
	CURRENT_PHASE="verify"

	local bin="${BUILD_DIR}/bin/${BIN_NAME}"

	if [[ ! -x "$bin" ]]; then
		ERROR_MSG="Binary not found or not executable: ${bin}"
		fail "验证失败 (二进制缺失)"
		return 1
	fi

	_log_file "binary=$(stat -c%s "$bin") bytes"

	local help_output help_exit
	help_output=$("$bin" --help 2>&1) && help_exit=0 || help_exit=$?

	if [[ $help_exit -ne 0 ]]; then
		_log_file "${BIN_NAME} --help returned non-zero (exit=$help_exit): ${help_output}"
		# [log-review] warn:降级自error——--help 非零退出可能是终端兼容问题，不影响安装
		warn "验证: --help 返回非零 (exit=$help_exit，可能终端兼容问题)"
	else
		ok "验证"
	fi
}

# ---- Version Management ----
get_version() {
	# Extract version from CMakeLists.txt: project(ai-mirror VERSION <major>.<minor>)
	local version
	version=$(grep -oP 'project\([^)]*VERSION\s+\K[0-9]+\.[0-9]+' "${SCRIPT_DIR}/CMakeLists.txt" 2>/dev/null || echo "1.0")
	echo "$version"
}

cleanup_old_versions() {
	local bin_dir="$1"
	local name="$2"
	local current_version="$3"
	local max_keep=2 # Keep at most 2 old versions

	# Find all versioned files, sorted by modification time (newest first)
	local versions=()
	while IFS= read -r -d '' f; do
		versions+=("$f")
	done < <(find "${bin_dir}" -maxdepth 1 -type f -name "${name}.*" \
		-regextype posix-extended -regex ".*/${name}\.[0-9]+\.[0-9]+$" \
		-printf '%T@ %p\0' 2>/dev/null | sort -rn | cut -z -d' ' -f2-)

	local count
	count=${#versions[@]}
	if [[ $count -le $max_keep ]]; then
		return 0
	fi

	# Delete oldest versions beyond max_keep
	local i
	for ((i = max_keep; i < count; i++)); do
		local f="${versions[$i]}"
		if [[ "$f" != "${bin_dir}/${name}.${current_version}" ]]; then
			log "  Removing old version: $(basename "$f")"
			sudo rm -f "$f"
		fi
	done
}

# ---- Legacy watch cleanup ----
# 2026-12-14 用户指令：删除所有 watch 相关代码与后台进程。旧版本安装过
# am-mount-watch（timer / Type=simple 常驻 / Type=oneshot 三种形态），升级到
# 本版本后这些单元必须彻底移除，否则残留单元会在开机或定时器触发时启动一个
# 已不存在的 binary（或旧 binary）形成后台进程。
# 幂等：无残留时只做存在性检查，不调用 systemctl 的写操作。
remove_legacy_mount_watch() {
	local legacy=0 unit_file legacy_log
	for unit_file in /etc/systemd/system/am-mount-watch.service /etc/systemd/system/am-mount-watch.timer; do
		if sudo test -f "$unit_file" || sudo test -d "${unit_file}.d"; then
			legacy=1
			sudo systemctl stop "$(basename "$unit_file")" 2>/dev/null || true
			sudo systemctl disable "$(basename "$unit_file")" 2>/dev/null || true
			sudo rm -f "$unit_file"
			sudo rm -rf "${unit_file}.d"
		fi
	done
	if sudo test -f "${PREFIX}/bin/am-mount-watch"; then
		legacy=1
		sudo rm -f "${PREFIX}/bin/am-mount-watch"
	fi
	if sudo test -f /etc/logrotate.d/am-mount-watch; then
		legacy=1
		sudo rm -f /etc/logrotate.d/am-mount-watch
	fi
	local f
	legacy_log=0
	for f in /var/log/ai-mirror/mount-watch.log /var/log/ai-mirror/deploy-converge.log; do
		if sudo test -f "$f"; then
			legacy_log=1
			sudo rm -f "$f"
		fi
	done
	if ((legacy_log == 1)); then
		sudo rmdir /var/log/ai-mirror 2>/dev/null || true
	fi
	if ((legacy == 1)); then
		if command -v systemctl &>/dev/null; then
			sudo systemctl daemon-reload 2>/dev/null || true
			sudo systemctl reset-failed am-mount-watch.service am-mount-watch.timer 2>/dev/null || true
		fi
		log "已移除旧 am-mount-watch 单元/二进制/日志轮转配置（watch 功能已删除）"
		_log_file "removed legacy am-mount-watch unit/binary/logrotate/logs"
	fi
	return 0
}

# ---- Boot auto-fix-all unit ----
# 开机单次执行 am auto-fix-all，并由 Before=cron.service 保证在所有用户 cron 任务前完成。
# 内联维护：子模块不包含 scripts/ 目录，install.sh 必须自包含（口径同旧 am-mount-watch）。
systemd_available() {
	command -v systemctl >/dev/null 2>&1 && [[ -d /run/systemd/system ]]
}

configure_boot_auto_fix_all() {
	if ! systemd_available; then
		# [log-review] warn:降级自error——容器/CI 等无 systemd 环境跳过配置，不影响主程序安装
		warn "systemd 未运行，跳过 ${BOOT_AUTO_FIX_UNIT} 配置"
		_log_file "boot-auto-fix: skipped (systemd unavailable)"
		return 0
	fi
	local tmp_unit is_enabled
	if ! tmp_unit=$(sudo mktemp "${BOOT_AUTO_FIX_UNIT_PATH}.tmp.XXXXXX"); then
		ERROR_MSG="Failed to create temp unit file for ${BOOT_AUTO_FIX_UNIT}"
		fail "配置开机 am auto-fix-all 失败 (mktemp)"
		return 1
	fi
	if ! {
		printf '%s\n' \
			'[Unit]' \
			'Description=ai-mirror boot mount repair (am auto-fix-all)' \
			'After=local-fs.target remote-fs.target beegfs-client.service' \
			'Wants=beegfs-client.service' \
			'Before=cron.service' \
			'' \
			'[Service]' \
			'Type=oneshot'
		printf 'ExecStart=%s/bin/%s auto-fix-all\n' "$PREFIX" "$WRAPPER_NAME"
		printf '%s\n' \
			'TimeoutStartSec=300' \
			'RemainAfterExit=no' \
			'' \
			'[Install]' \
			'WantedBy=multi-user.target'
	} | sudo tee "$tmp_unit" >/dev/null; then
		sudo rm -f "$tmp_unit" 2>/dev/null || true
		ERROR_MSG="Failed to write ${BOOT_AUTO_FIX_UNIT}"
		fail "配置开机 am auto-fix-all 失败 (写单元)"
		return 1
	fi
	if ! sudo chmod 0644 "$tmp_unit" || ! sudo mv -f "$tmp_unit" "$BOOT_AUTO_FIX_UNIT_PATH"; then
		sudo rm -f "$tmp_unit" 2>/dev/null || true
		ERROR_MSG="Failed to install ${BOOT_AUTO_FIX_UNIT}"
		fail "配置开机 am auto-fix-all 失败 (落盘)"
		return 1
	fi
	if ! sudo systemctl daemon-reload; then
		ERROR_MSG="systemd daemon-reload failed for ${BOOT_AUTO_FIX_UNIT}"
		fail "配置开机 am auto-fix-all 失败 (daemon-reload)"
		return 1
	fi
	if ! sudo systemctl enable "${BOOT_AUTO_FIX_UNIT}"; then
		ERROR_MSG="Failed to enable ${BOOT_AUTO_FIX_UNIT}"
		fail "配置开机 am auto-fix-all 失败 (enable)"
		return 1
	fi
	is_enabled=$(systemctl is-enabled "${BOOT_AUTO_FIX_UNIT}" 2>/dev/null || true)
	if [[ "$is_enabled" != "enabled" ]]; then
		ERROR_MSG="${BOOT_AUTO_FIX_UNIT} not enabled after install"
		fail "配置开机 am auto-fix-all 失败 (is-enabled=${is_enabled:-unknown})"
		return 1
	fi
	_log_file "boot auto-fix-all: unit=${BOOT_AUTO_FIX_UNIT_PATH} enabled=${is_enabled} before=cron.service"
	log "  已配置开机单次挂载修复（${BOOT_AUTO_FIX_UNIT}，cron 前执行）"
	return 0
}

remove_boot_auto_fix_all() {
	local removed=0
	if sudo test -f "${BOOT_AUTO_FIX_UNIT_PATH}" ||
		sudo test -L "${BOOT_AUTO_FIX_UNIT_PATH}" ||
		sudo test -d "${BOOT_AUTO_FIX_UNIT_PATH}.d"; then
		removed=1
		if systemd_available; then
			sudo systemctl disable --now "${BOOT_AUTO_FIX_UNIT}" 2>/dev/null || true
			sudo systemctl stop "${BOOT_AUTO_FIX_UNIT}" 2>/dev/null || true
			sudo systemctl reset-failed "${BOOT_AUTO_FIX_UNIT}" 2>/dev/null || true
		fi
		sudo rm -f "${BOOT_AUTO_FIX_UNIT_PATH}"
		sudo rm -rf "${BOOT_AUTO_FIX_UNIT_PATH}.d"
		sudo rm -f "/etc/systemd/system/multi-user.target.wants/${BOOT_AUTO_FIX_UNIT}"
		if systemd_available; then
			sudo systemctl daemon-reload 2>/dev/null || true
		fi
	fi
	if ((removed == 1)); then
		log "  Removed ${BOOT_AUTO_FIX_UNIT}"
		_log_file "removed ${BOOT_AUTO_FIX_UNIT}"
	fi
	return 0
}

# ---- Phase: Install ----
phase_install() {
	CURRENT_PHASE="install"

	local VERSION
	VERSION=$(get_version)

	# [2026-08-30] 提示语义：部署到系统目录（/usr/local/bin、/etc/sudoers.d 等）
	# 需要 root。若本机 userId 未配置免密 sudo，sudo 会提示输入一次密码 ——
	# 这是 install 的正常交互，不是失败；输入密码后继续完成部署。
	info "开始部署系统文件（需要 root 权限，未配置免密时 sudo 会提示输入密码）..."
	if ! sudo install -d "${PREFIX}/bin"; then
		ERROR_MSG="Failed to create directory: ${PREFIX}/bin"
		fail "安装失败 (创建 ${PREFIX}/bin)"
		return 1
	fi

	local _install_verified=false
	local _src_chk _dst_chk _attempt
	# 安装顺序（issue 1f953ce5）：版本化实体 → ai-mirror-bin 软链 → wrapper。
	# 每步先写同目录临时文件再 mv -f 原子替换，窗口内不会出现「文件缺失」或
	# 「文件半写」；wrapper 最后落位，升级期间旧 am 始终可完整执行。
	local VERSIONED_BIN="${BIN_NAME}.${VERSION}"
	for _attempt in 1 2 3; do
		_src_chk=$(md5sum "${BUILD_DIR}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1)
		if ! sudo install -m 0755 -o root -g root \
			"${BUILD_DIR}/bin/${BIN_NAME}" \
			"${PREFIX}/bin/.${VERSIONED_BIN}.tmp.$$" 2>&1 |
			tee -a "$INSTALL_LOG" >/dev/null; then
			sudo rm -f "${PREFIX}/bin/.${VERSIONED_BIN}.tmp.$$" 2>/dev/null
			sleep 1
			continue
		fi
		if ! sudo mv -f "${PREFIX}/bin/.${VERSIONED_BIN}.tmp.$$" \
			"${PREFIX}/bin/${VERSIONED_BIN}" 2>&1 |
			tee -a "$INSTALL_LOG" >/dev/null; then
			sudo rm -f "${PREFIX}/bin/.${VERSIONED_BIN}.tmp.$$" 2>/dev/null
			sleep 1
			continue
		fi
		sync 2>/dev/null || true
		_dst_chk=$(md5sum "${PREFIX}/bin/${VERSIONED_BIN}" 2>/dev/null | cut -d' ' -f1)
		if [[ "$_src_chk" == "$_dst_chk" ]]; then
			_install_verified=true
			break
		fi
		sleep 1
	done
	if ! $_install_verified; then
		ERROR_MSG="Failed to install versioned binary to ${PREFIX}/bin/${VERSIONED_BIN}"
		fail "安装失败 (${VERSIONED_BIN})"
		return 1
	fi

	# Create symlink: ai-mirror-bin -> ai-mirror-bin.<version> (relative path, atomic)
	cd "${PREFIX}/bin"
	if ! sudo ln -sfn "${VERSIONED_BIN}" "${BIN_NAME}"; then
		ERROR_MSG="Failed to create symlink ${BIN_NAME} -> ${VERSIONED_BIN}"
		fail "安装失败 (symlink)"
		cd "${SCRIPT_DIR}"
		return 1
	fi
	cd "${SCRIPT_DIR}"

	# wrapper 最后落位（同目录临时文件 + 原子 rename）。
	_install_verified=false
	for _attempt in 1 2 3; do
		_src_chk=$(md5sum "${BUILD_DIR}/bin/${WRAPPER_NAME}" 2>/dev/null | cut -d' ' -f1)
		if ! sudo install -m 0755 -o root -g root \
			"${BUILD_DIR}/bin/${WRAPPER_NAME}" \
			"${PREFIX}/bin/.${WRAPPER_NAME}.tmp.$$" 2>&1 |
			tee -a "$INSTALL_LOG" >/dev/null; then
			sudo rm -f "${PREFIX}/bin/.${WRAPPER_NAME}.tmp.$$" 2>/dev/null
			sleep 1
			continue
		fi
		if ! sudo mv -f "${PREFIX}/bin/.${WRAPPER_NAME}.tmp.$$" \
			"${PREFIX}/bin/${WRAPPER_NAME}" 2>&1 |
			tee -a "$INSTALL_LOG" >/dev/null; then
			sudo rm -f "${PREFIX}/bin/.${WRAPPER_NAME}.tmp.$$" 2>/dev/null
			sleep 1
			continue
		fi
		sync 2>/dev/null || true
		_dst_chk=$(md5sum "${PREFIX}/bin/${WRAPPER_NAME}" 2>/dev/null | cut -d' ' -f1)
		if [[ "$_src_chk" == "$_dst_chk" ]]; then
			_install_verified=true
			break
		fi
		sleep 1
	done
	if ! $_install_verified; then
		ERROR_MSG="Failed to install wrapper to ${PREFIX}/bin/${WRAPPER_NAME}"
		fail "安装失败 (${WRAPPER_NAME})"
		return 1
	fi

	local installed_stamp installed_sha256
	installed_stamp=$(artifact_build_stamp 2>/dev/null || true)
	installed_sha256=$(sha256sum "${PREFIX}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1 || true)

	# 2026-12-14 用户指令：删除所有 watch 相关代码与后台进程。
	# 旧版本装过 am-mount-watch（timer / 常驻 / oneshot 三种形态）；升级时
	# 一次性清掉单元、drop-in、binary、logrotate 与日志，不留后台进程。
	remove_legacy_mount_watch

	_log_file "installed: host=${HOST_NAME} ${PREFIX}/bin/${WRAPPER_NAME}, ${PREFIX}/bin/${VERSIONED_BIN} -> ${BIN_NAME} build=${installed_stamp:-unknown} sha256=${installed_sha256:-unknown}"

	cleanup_old_versions "${PREFIX}/bin" "${BIN_NAME}" "${VERSION}"

	# Remove old am.sh from /etc/profile.d/ if present (legacy cleanup)
	if sudo test -f /etc/profile.d/am.sh; then
		sudo rm -f /etc/profile.d/am.sh
		_log_file "Removed legacy /etc/profile.d/am.sh"
	fi

	# Install bash completion
	local completion_src="${SCRIPT_DIR}/completions/am-completion.bash"
	if [[ -f "$completion_src" ]]; then
		sudo install -d /etc/bash_completion.d
		# [P004-2] BeeGFS 上 sudo install 可能静默失败 → 显式 rm+cp+chmod
		sudo rm -f /etc/bash_completion.d/am 2>/dev/null
		sudo cp "$completion_src" /etc/bash_completion.d/am 2>/dev/null
		sudo chmod 0644 /etc/bash_completion.d/am 2>/dev/null
		_log_file "bash completion -> /etc/bash_completion.d/am"
	else
		# [log-review] warn:降级自error——补全文件缺失不影响核心功能
		warn "bash 补全文件缺失，跳过"
	fi

	sudo install -d "${DATA_DIR}"
	sudo chmod 0755 "${DATA_DIR}"
	sudo install -d "${CONFIG_DIR}"

	# ---- sudoers 根治（方案 A，issue 2026-08-27）：用户级规则追加到组员自己的文件 ----
	# 问题根源：man sudoers —— "When multiple entries match for a user, they are
	# applied in order. Where there are multiple matches, the last match is used"。
	# 组规则 %ai-mirror（写在 /etc/sudoers.d/zzz-ai-mirror）与组员自己的
	# `xxx ALL=(ALL) ALL`（写在其 sudoers.d/maxx 等文件）同时匹配 am 命令时，
	# 取解析顺序（/etc/sudoers.d 按字典序）最后一条 → ALL（需密码）遮蔽 NOPASSWD。
	#
	# 方案 A 根治原理：把用户级 NOPASSWD 规则追加到**组员自己的** sudoers 文件
	# （/etc/sudoers.d/<user>）物理末尾。同一文件内靠后的规则必然最后命中，
	# 与文件名字典序完全解耦 —— 无论组员文件名是 maxx 还是 zzz-maxx，其文件内
	# 最后一条匹配 ai-mirror-bin 的规则就是我们的 NOPASSWD，免密必然生效。
	# 这是数学必然（文件内顺序），不是概率（字典序）。
	#
	# 组规则 zzz-ai-mirror 仍保留作兜底（覆盖主 /etc/sudoers 中 @includedir 之前的
	# ALL 规则场景），但真正的根治靠用户级追加。
	local sudoers_dir="/etc/sudoers.d"

	# 生成用户级 NOPASSWD 规则：对每个拥有自家 sudoers 文件（/etc/sudoers.d/<user>）
	# 的组员，安全幂等追加用户级规则到该文件末尾。
	# 【安全加固】(2026-08-27 二轮) 由独立脚本 scripts/ensure-user-sudoers.sh 实现：
	# 原子写入（临时文件→visudo 全量校验→mv 覆盖，原文件校验前不修改=失败天然回滚）、
	# symlink 拒写、用户名 POSIX 校验、幂等 MARKER、0440 root:root 恢复。
	sudoers_user_rules() {
		local _ensure_script="${SCRIPT_DIR}/scripts/ensure-user-sudoers.sh"
		if [[ ! -f "$_ensure_script" ]]; then
			error "缺少 sudoers 用户级规则脚本: ${_ensure_script}"
			ERROR_MSG="Missing ensure-user-sudoers.sh"
			return 1
		fi
		# shellcheck disable=SC1090
		source "$_ensure_script"
		# 与 install.sh 共用日志（SUDO_CMD/SUDOERS_DIR/PREFIX/BIN_NAME 默认已在脚本内，
		# 保持默认 /etc/sudoers.d /usr/local ai-mirror-bin ai-mirror 组）
		if ! ensure_all_users; then
			error "用户级 NOPASSWD 规则追加失败（见上方 ensure-user-sudoers 报错）"
			ERROR_MSG="Failed to ensure user-level sudoers rules"
			return 1
		fi
		return 0
	}

	local sudoers_file="${sudoers_dir}/zzz-ai-mirror"
	sudo install -d "${sudoers_dir}"

	# 【2026-08-31 事故修复】写 sudoers 的 heredoc 一律用【引用】heredoc
	# （<<'SUDOERS' 零展开）+ 规则行单独变量拼接 —— 根除"未引用 heredoc 中
	# \$(cmd)/反引号被 shell 执行并注入 sudoers"的污染（上版注释含
	# "$(sudo -n ai-mirror-bin list)"，安装时把 AI 用户列表写进文件 → 语法
	# 错误 → sudo 整文件跳过 → am 免密失效）。需展开的仅规则路径，由 _rule 携带。
	local _rule="%ai-mirror ALL=(root) NOPASSWD: ${PREFIX}/bin/${BIN_NAME}"
	local _content
	_content=$(
		cat <<'SUDOERS'
# ai-mirror sudo rules (group-level, fallback)
# 根治在用户级规则（追加到各组员自己的 sudoers 文件），此组规则覆盖
# 主 /etc/sudoers @includedir 之前的 ALL 场景作兜底。
# Allows members of the ai-mirror group to run ai-mirror-bin commands as root
#
# Security: Defense in depth
# - No wildcards in commands: exact binary path required
# - 裸命令铁律（issue ai-mirror-ALL-root-NOPASSWD-usr-local-bi）：
#   man sudoers "If no command line arguments are specified, the user may run
#   the command with any arguments they choose"。带子命令后缀只匹配"恰好该
#   参数串"（fnmatch 全参串），"sudo ai-mirror-bin cp SRC DST" 带实参不匹配
#   → 回退密码。故规则不带任何子命令/参数后缀。
# - 本注释区为引用 heredoc：可自由书写 $、反引号、$(cmd) 等字符，绝不被执行。
# - env_keep HOME（2026-08-31 issue am 缺陷 P1-1）：
#   am wrapper 以 sudo --preserve-env=HOME 自我提升；sudoers 默认 env_reset
#   且无 env_keep HOME 时，sudo 直接拒绝（"sorry, you are not allowed to set
#   the following environment variables: HOME"）→ am 写操作全挂。此处按
#   Defaults! 命令级语法仅对 ai-mirror-bin 放行 HOME（env_reset 全局不变，
#   最小授权）；ai-mirror-bin 侧 get_effective_home 已改用 SUDO_UID 解析
#   （双保险，见 src/utils/shell.cpp）。
# - Inner gate: ai-mirror-bin validates subcommand whitelist + path boundaries
#   (O_NOFOLLOW, fs::canonical, caller-home checks). Sudoers is the outer gate;
#   the binary is the inner validator.
SUDOERS
	)
	# 命令替换总是剥离尾部换行：用变量累加显式补 \n（$() 内 printf 无效——
	# 外层 $( ) 会再次剥离尾部换行，2026-08-31 实测规则行粘连进注释行）
	_content+=$'\n'"Defaults!${PREFIX}/bin/${BIN_NAME} env_keep += \"HOME\""$'\n'
	_content+=$'\n'"$_rule"$'\n'
	if ! printf '%s' "$_content" | sudo tee "$sudoers_file" >/dev/null; then
		fail "sudoers 规则写入失败: ${sudoers_file}"
		ERROR_MSG="Failed to write sudoers rule: ${sudoers_file}"
		return 1
	fi
	if ! sudo chmod 0440 "$sudoers_file"; then
		fail "sudoers 权限设置失败: ${sudoers_file}"
		ERROR_MSG="Failed to set permission on ${sudoers_file}"
		return 1
	fi
	if ! sudo chown root:root "$sudoers_file"; then
		fail "sudoers 属主设置失败: ${sudoers_file}"
		ERROR_MSG="Failed to set ownership on ${sudoers_file}"
		return 1
	fi

	# 清理遗留旧规则文件 /etc/sudoers.d/ai-mirror（旧文件名 a 开头，会被
	# 组员 ALL=(ALL) ALL 遮蔽；且早前版本可能含 "" 后缀死语法）。新规则
	# 已由 zzz-ai-mirror 承担，写入并校验成功后才删除，避免规则真空。
	if sudo test -f "/etc/sudoers.d/ai-mirror"; then
		_log_file "removing legacy /etc/sudoers.d/ai-mirror (superseded by zzz-ai-mirror)"
		sudo rm -f "/etc/sudoers.d/ai-mirror"
	fi

	# 清理旧位置死规则（2026-08-09 前错误写入 /etc/ai-mirror/sudoers.d/，
	# sudo 从不加载该位置；若存在则删除，避免遗留混淆）
	if sudo test -f "${CONFIG_DIR}/sudoers.d/ai-mirror"; then
		_log_file "removing legacy dead sudoers ${CONFIG_DIR}/sudoers.d/ai-mirror"
		sudo rm -f "${CONFIG_DIR}/sudoers.d/ai-mirror"
		sudo rmdir "${CONFIG_DIR}/sudoers.d" 2>/dev/null || true
	fi

	# 验证 sudoers 语法（visudo -cf）—— 语法错误会被 sudo【整文件跳过】→ am
	# 免密失效（2026-08-31 事故教训：污染文件此前被 warn 放过，用户机 am 持续
	# 要密码）。用非 -n 形式（利用本次安装已缓存的 sudo 凭据），区分两种情况：
	#   a) 输出含 "syntax error" → 文件损坏 → 安装中止（防带病部署）
	#   b) visudo 本身不可用（无 sudo/凭据过期）→ 降级 warn，由后续强校验兜底
	local _vout
	if _vout=$(sudo visudo -cf "${sudoers_file}" 2>&1); then
		_log_file "sudoers syntax OK: ${sudoers_file}"
	else
		if [[ "$_vout" == *"syntax error"* ]]; then
			error "sudoers 语法校验失败（${sudoers_file}），安装中止："
			error "$(printf '%s\n' "$_vout" | head -6)"
			ERROR_MSG="sudoers syntax error: ${sudoers_file}"
			return 1
		fi
		# [log-review] warn：visudo 不可用/无凭据，无法校验（不阻断，强校验兜底）
		warn "sudoers 语法校验跳过（visudo 不可用: $(printf '%s\n' "$_vout" | head -1)）"
	fi

	# ---- 方案 A 根治：用户级规则追加到各组员自己的 sudoers 文件 ----
	# 与 zzz- 组规则互补：组规则兜底主文件 ALL 场景，用户级规则在组员自己的
	# 文件内最后命中（同文件后行=最后匹配，man sudoers "last match is used"），
	# 彻底消除文件名字典序对 NOPASSWD 的遮蔽。
	sudoers_user_rules || return 1

	# ---- install 免密自举（2026-08-30，用户需求：仅 install 所需命令免密）----
	# 动机：post-merge 非交互自动部署 / 手工安装均需 root；若主用户无 sudo 全免密，
	# 每次 install 提示密码，非交互场景直接失败（neotrino 现状）。此处为**当前安装者**
	# （SUDO_USER，主用户，本机一般已有 ALL=(ALL) ALL 密码全权 —— 白名单仅免密、
	# 不扩张其能力）写 install/ensure 实际调用的 sudo 命令白名单（绝对路径 + 参数通配）。
	# 命令全集见 docs/install-sudo-permissions.md（A~G 类）。
	# **禁止改成 %ai-mirror 组级**：组内含 AI 用户（无 sudo 全权），授权会扩张其
	# 能力（可 root 执行 rm/tee/chmod 任意参数）——安全隔离铁律。
	if [[ -n "${SUDO_USER:-}" ]] && [[ "$SUDO_USER" =~ ^[a-z_][a-z0-9_-]*$ ]]; then
		local _inst_file="${sudoers_dir}/zzz-ai-mirror-install"
		# shellcheck disable=SC2154 # SUDO_USER 为 sudo 传入环境变量
		# 引用 heredoc + 规则行变量拼接（2026-08-31 事故修复，同 zzz-ai-mirror）
		local _inst_rule
		_inst_rule="${SUDO_USER} ALL=(root) NOPASSWD: /usr/bin/install *, /usr/bin/rm *, /bin/rm *, /usr/bin/cp *, /bin/cp *, /usr/bin/chmod *, /bin/chmod *, /usr/bin/chown *, /bin/chown *, /usr/bin/ln *, /bin/ln *, /usr/bin/tee *, /usr/bin/mkdir *, /bin/mkdir *, /usr/bin/mv *, /bin/mv *, /usr/bin/rmdir *, /bin/rmdir *, /usr/bin/grep *, /bin/grep *, /usr/bin/sed *, /bin/sed *, /usr/bin/ls *, /bin/ls *, /usr/bin/test *, /bin/test *, /usr/bin/mktemp *, /usr/sbin/visudo *, /usr/bin/systemctl *, /usr/bin/apt-get *, /usr/sbin/groupadd *"
		local _inst_rules
		_inst_rules=$(
			cat <<'SUDOERS'
# ai-mirror installer 免密（单用户：安装者本人；勿改 %ai-mirror 组级，防 AI 用户能力扩张）
# 命令 = install.sh + ensure-user-sudoers.sh 全部 sudo 调用；清单维护见 docs/install-sudo-permissions.md
SUDOERS
		)
		# 命令替换剥离尾部换行 → 变量累加显式补 \n（防规则行粘连进注释）
		_inst_rules+=$'\n'"$_inst_rule"$'\n'
		if printf '%s' "$_inst_rules" | sudo tee "$_inst_file" >/dev/null; then
			sudo chmod 0440 "$_inst_file" 2>/dev/null
			sudo chown root:root "$_inst_file" 2>/dev/null
			# 用非 -n visudo（利用本次安装已缓存凭据），语法错误才回滚删除
			local _vinst
			if _vinst=$(sudo visudo -cf "$_inst_file" 2>&1); then
				# 免密生效自检：/usr/bin/test 为白名单内命令，sudo -n 免密且文件存在 = 规则已被加载
				if sudo -n /usr/bin/test -f "$_inst_file" 2>/dev/null; then
					ok "install 免密白名单已生效（${SUDO_USER} 后续运行 install.sh 免密）"
				else
					# [log-review] warn：规则写入但 sudo -n 自检失败——可能被字典序更晚规则遮蔽，不影响 am 主功能
					warn "install 免密白名单写入但自检失败（${_inst_file}），后续安装可能仍提示密码"
				fi
			else
				if [[ "$_vinst" == *"syntax error"* ]]; then
					# [log-review] warn：语法校验失败即回滚删除（防半态文件），不影响 am 主功能
					warn "install 免密白名单语法校验失败，已回滚删除: $_inst_file"
					sudo rm -f "$_inst_file"
				else
					# [log-review] warn：visudo 不可用/无凭据（密码 sudo 场景），文件保留，免密由手动配置或后续确认
					warn "install 免密白名单写入但 visudo 校验暂不可用（${_vinst}），文件保留"
				fi
			fi
		else
			# [log-review] warn：写入失败不作废主安装（am 规则已在前落盘）
			warn "install 免密白名单写入失败: ${_inst_file}"
		fi
	fi

	# 验证规则被 sudo 实际加载为 NOPASSWD（针对 SUDO_USER / 当前用户 / ai-mirror 组全部成员）
	# Background（issue 2026-08-27）：sudo 对同一命令
	# 的多条匹配取"最后一条"，且 /etc/sudoers.d 按字典序解析。若组员机器上存在
	# `xxx ALL=(ALL) ALL`（如 /etc/sudoers.d/maxx、yang），且其文件字典序晚于
	# 本规则文件，NOPASSWD 会被遮蔽 → 免密失效（非 TTY 下报 "a terminal is
	# required to read the password"）。已通过方案 A（用户级规则追加到组员自己
	# 文件末尾，同文件内后行=最后命中）根治 + zzz- 组规则兜底；此处做安装末尾
	# 兜底强校验：对目标用户必须出现 "NOPASSWD: ... ai-mirror-bin"，否则部署失败
	# （issue 要求"规则对当前组员不生效则部署失败"）。
	# 校验目标：优先 SUDO_USER（sudo 传入的真实调用者）；root 直接运行
	# （post-merge hook / 定时任务场景）时遍历 ai-mirror 组全部成员逐一校验，
	# 任一成员规则被遮蔽都判定部署失败。
	# rg 降级：平台默认 rg，缺失时降级 grep（现代 CLI 优先，降级注释）。
	local check_users=()
	if [[ -n "${SUDO_USER:-}" ]]; then
		check_users=("$SUDO_USER")
	else
		local _gm _gmt _gmu _gmm _gma
		while IFS=: read -r _gmt _gm _gmu _gmm; do
			[[ -n "${_gmm:-}" ]] || continue
			IFS=',' read -r -a _gma <<<"$_gmm"
			check_users+=("${_gma[@]}")
		done < <(getent group ai-mirror 2>/dev/null || true)
		[[ ${#check_users[@]} -gt 0 ]] || check_users+=("$(id -un)")
	fi

	# ---- 方案 A 强校验（2026-08-30 终极裁决版，issue 2026-08-30-maxx-neotrino-dev）----
	# 语义：`sudo -l`（无论是否带命令参数）都只是"列出候选规则"，不模拟
	# man sudoers last-match 裁决 —— `xxx ALL=(ALL) ALL` 遮蔽时输出仍含
	# NOPASSWD 行（neotrino `am rm user-test-a` 提示 [sudo] password 即此链路：
	# 旧粗校验通过 ≠ 实际执行免密）。故校验分两层：
	#   1) 存在性：读规则文件核对 **裸命令** 行（2026-08-30 起规则为
	#      `... NOPASSWD: <bin>` 无子命令后缀 —— 带后缀只匹配"恰好该参数串"，
	#      带实参调用回退密码，见 issue ai-mirror-ALL-root-NOPASSWD-usr-local-bi）
	#   2) 终极裁决：实际执行 `sudo -n -u root <bin> health`（白名单内、非交互；
	#      health 只检查挂载，root 下按 mountinfo 回写 .am_status.mounts（内容
	#      不变不写），不修改任何权限），sudo -n 强制非交互 —— 免密生效 exit 0；被遮蔽/无规则报
	#      password 类错误 exit 非 0。这是 sudo 真实按 last-match 裁决的第一手验证。
	# 输出文本含 NOPASSWD 目标片段（rg 优先，缺失降级 grep）
	_has_np_txt() {
		if command -v rg &>/dev/null; then
			echo "$1" | rg -q "NOPASSWD:.*${2}"
		else
			echo "$1" | grep -Eq "NOPASSWD:.*${2}"
		fi
	}
	# 输出含密码类拒绝提示（rg 优先，缺失降级 grep）
	_has_pass_err() {
		if command -v rg &>/dev/null; then
			echo "$1" | rg -qi "password|terminal is required"
		else
			echo "$1" | grep -qi "password|terminal is required"
		fi
	}
	# 该用户免密链路验证（存在性 + 终极裁决）
	_verify_user_subs() {
		local _vu="$1"
		# 1) 存在性：合并组规则 + 该用户级规则文件，核对裸命令行存在。
		#    直接读规则文件（sudo cat）—— 不用 `sudo -l -U <user> <bin> <sub>`
		#    输出做字符串匹配：sudo -l 对 symlink 命令会 realpath 展开（输出
		#    ai-mirror-bin.0.1 而非 ai-mirror-bin），导致误判 "no NOPASSWD tag"
		#    （2026-08-30 实测 gpu-server-98-4 部署失败即此根因）。
		local _rules _ufile
		_rules=$(sudo cat "${sudoers_dir}/zzz-ai-mirror" 2>/dev/null || true)
		_ufile="${sudoers_dir}/${_vu}"
		if sudo test -f "$_ufile" 2>/dev/null; then
			_rules+=$'\n'"$(sudo cat "$_ufile" 2>/dev/null || true)"
		fi
		if [[ -z "$_rules" ]]; then
			_log_file "sudoers verify(存在性) fail: user=$_vu (规则文件不可读/不存在)"
			return 1
		fi
		if ! _has_np_txt "$_rules" "${PREFIX}/bin/${BIN_NAME}$"; then
			_log_file "sudoers verify(存在性) fail: user=$_vu (rules 缺裸命令行 NOPASSWD)"
			return 1
		fi
		# 2) 终极裁决：实际执行只读 health（sudo -n 非交互，last-match 真实裁决）
		local _po _pr
		if [[ $EUID -eq 0 ]] && command -v runuser &>/dev/null && [[ "$(id -un)" != "$_vu" ]]; then
			# root 部署上下文（post-merge）→ runuser 切到目标用户探测
			_po=$(runuser -u "$_vu" -- sudo -n -u root "${PREFIX}/bin/${BIN_NAME}" health 2>&1)
			_pr=$?
		else
			# 交互安装场景（SUDO_USER 即目标用户）→ 以当前调用者身份探测
			_po=$(sudo -n -u root "${PREFIX}/bin/${BIN_NAME}" health 2>&1)
			_pr=$?
		fi
		if [[ $_pr -ne 0 ]]; then
			if _has_pass_err "$_po"; then
				_log_file "sudoers verify(裁决) fail: user=$_vu (password required → NOPASSWD 未生效): $_po"
				return 1
			fi
			# 非密码类失败：免密裁决已通过但 health 自身报错（环境问题）→ 降级告警不阻断
			warn "sudoers 裁决通过但 health 探测返回非零（$_vu）：$_po"
		fi
		return 0
	}
	if [[ ${#check_users[@]} -eq 0 ]]; then
		# [log-review] warn：无法确定校验目标（组为空且无 SUDO_USER），跳过生效校验属预期
		warn "无法确定校验目标（ai-mirror 组暂无成员且无 SUDO_USER），跳过 NOPASSWD 生效强校验"
	else
		local _fu _fail_users=() _can_query=false
		for _fu in "${check_users[@]}"; do
			if sudo -n -l -U "$_fu" >/dev/null 2>&1; then
				_can_query=true
				_verify_user_subs "$_fu" || _fail_users+=("$_fu")
			fi
		done
		if ! $_can_query; then
			# [log-review] warn：当前调用者无免密 sudo（需密码）或无查询权限，
			# 无法自动校验（可容忍——规则已写入，密码模式下 sudo -n 天然失败）：
			# 安装正常继续，部署完成后用 am 实际命令确认免密（验收点）
			warn "当前调用者 sudo 需密码或无查询权限，已跳过 am 免密自动校验（属预期降级）"
			warn "部署完成后请验证: am health 应免密执行"
		elif [[ ${#_fail_users[@]} -gt 0 ]]; then
			error "sudoers NOPASSWD 未对以下组员实际免密生效（${_fail_users[*]}），可用 scripts/ensure-user-sudoers.sh 修复"
			return 1
		else
			ok "sudoers NOPASSWD 规则已双层验证（存在性 + 实际裁决）生效（${check_users[*]} 可免密执行 am）"
		fi
	fi

	if ! getent group ai-mirror &>/dev/null; then
		sudo groupadd --system ai-mirror 2>/dev/null || true
	fi

	configure_boot_auto_fix_all || return 1

	ok "安装 v${VERSION}"
}

# 校验单个已安装产物；不一致时按 BeeGFS 兼容方式重装一次，仍不一致返回 1。
verify_or_reinstall_artifact() {
	local name="$1"
	local src="$2"
	local dst="$3"
	local src_chk dst_chk
	src_chk=$(sha256sum "$src" 2>/dev/null | cut -d' ' -f1 || true)
	dst_chk=$(sha256sum "$dst" 2>/dev/null | cut -d' ' -f1 || true)
	if [[ -z "$src_chk" ]]; then
		_log_file "phase_summary: ${name} source checksum unavailable: ${src}"
		return 1
	fi
	if [[ "$src_chk" != "$dst_chk" ]]; then
		_log_file "phase_summary: ${name} checksum mismatch (src=${src_chk} dst=${dst_chk:-missing}), reinstalling..."
		# [P004-2] BeeGFS 上 sudo cp 可能静默失败 → 显式 rm+cp+chmod+sync
		sudo rm -f "$dst" 2>/dev/null
		sudo cp "$src" "$dst" 2>/dev/null
		sudo chmod 0755 "$dst" 2>/dev/null
		sync 2>/dev/null || true
		dst_chk=$(sha256sum "$dst" 2>/dev/null | cut -d' ' -f1 || true)
	fi
	if [[ "$src_chk" != "$dst_chk" ]]; then
		_log_file "phase_summary: ${name} checksum verify FAIL (src=${src_chk} dst=${dst_chk:-missing})"
		return 1
	fi
	_log_file "phase_summary: ${name} checksum verify PASS sha256=${src_chk}"
	return 0
}

# ---- Phase: Summary ----
phase_summary() {
	CURRENT_PHASE="summary"
	local VERSION
	VERSION=$(get_version)

	local head_short build_stamp build_sha256
	head_short=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)
	build_stamp=$(artifact_build_stamp 2>/dev/null || true)
	build_sha256=$(sha256sum "${BUILD_DIR}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1 || true)
	_log_file "verify_start host=${HOST_NAME} version=${VERSION} head=${head_short} build=${build_stamp:-unknown} expected_sha256=${build_sha256:-unknown}"

	# 构建产物必须存在且对应当前 HEAD；禁止把旧构建当作本次部署成功。
	if [[ -z "$build_stamp" || -z "$build_sha256" ]]; then
		ERROR_MSG="Missing build artifact: ${BUILD_DIR}/bin/${BIN_NAME}"
		fail "验证失败 (缺少构建产物 ${BIN_NAME})"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=missing_artifact version=${VERSION} head=${head_short}"
		return 1
	fi
	if [[ "$head_short" != "unknown" && "$build_stamp" != "$head_short" ]]; then
		ERROR_MSG="Build artifact stale: build=${build_stamp}, HEAD=${head_short}"
		fail "验证失败 (构建产物 stamp=${build_stamp} 落后于 HEAD=${head_short})"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=build_stamp_stale version=${VERSION} head=${head_short} build=${build_stamp}"
		return 1
	fi

	# Final binary integrity check: verify ALL installed binaries match
	# their build sources.  'sudo install' may appear to succeed without
	# actually updating the file due to caching or concurrent overwrites.
	_log_file "phase_summary: verifying installed binaries..."
	local _versioned_bin="${BIN_NAME}.${VERSION}"
	if ! verify_or_reinstall_artifact "${WRAPPER_NAME}" "${BUILD_DIR}/bin/${WRAPPER_NAME}" "${PREFIX}/bin/${WRAPPER_NAME}"; then
		ERROR_MSG="Installed wrapper checksum mismatch: ${PREFIX}/bin/${WRAPPER_NAME}"
		fail "验证失败 (${WRAPPER_NAME} 安装后校验不一致)"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=wrapper_checksum version=${VERSION} head=${head_short} build=${build_stamp}"
		return 1
	fi
	if ! verify_or_reinstall_artifact "${_versioned_bin}" "${BUILD_DIR}/bin/${BIN_NAME}" "${PREFIX}/bin/${_versioned_bin}"; then
		ERROR_MSG="Installed binary checksum mismatch: ${PREFIX}/bin/${_versioned_bin}"
		fail "验证失败 (${_versioned_bin} 安装后校验不一致)"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=binary_checksum version=${VERSION} head=${head_short} build=${build_stamp}"
		return 1
	fi

	local link_target
	link_target=$(readlink "${PREFIX}/bin/${BIN_NAME}" 2>/dev/null || true)
	if [[ "$link_target" != "$_versioned_bin" ]]; then
		ERROR_MSG="Unexpected symlink target: ${PREFIX}/bin/${BIN_NAME} -> ${link_target:-missing}, expected ${_versioned_bin}"
		fail "验证失败 (${BIN_NAME} 软链指向异常: ${link_target:-missing})"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=symlink_target version=${VERSION} head=${head_short} build=${build_stamp} target=${link_target:-missing}"
		return 1
	fi

	# [P004-3] 部署后 smoke test：已安装产物必须与刚构建的产物字节一致。
	# 2026-12-18 用户指令删除 `am --version` 后，冒烟判据由「版本行比对」改为
	# sha256 比对——两者等价：安装后字节一致 + build_stamp==HEAD 保证产物对应当前
	# commit。
	if [[ ! -x "${PREFIX}/bin/${BIN_NAME}" ]]; then
		ERROR_MSG="Installed binary not executable: ${PREFIX}/bin/${BIN_NAME}"
		fail "验证失败 (${PREFIX}/bin/${BIN_NAME} 不可执行)"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=binary_missing version=${VERSION} head=${head_short} build=${build_stamp}"
		return 1
	fi
	local _installed_sha256
	_installed_sha256=$(sha256sum "${PREFIX}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1 || true)
	if [[ -z "$_installed_sha256" || "$_installed_sha256" != "$build_sha256" ]]; then
		ERROR_MSG="Smoke test failed: installed sha256 '${_installed_sha256:-empty}' != build sha256 '${build_sha256}'"
		fail "smoke test 失败 (已安装 sha256 '${_installed_sha256:-empty}' 与构建产物 '${build_sha256}' 不一致)"
		_log_file "smoke test FAIL: host=${HOST_NAME} installed_sha256=${_installed_sha256:-empty} build_sha256=${build_sha256}"
		_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=smoke_mismatch version=${VERSION} head=${head_short} build=${build_stamp}"
		return 1
	fi

	ok "smoke test: ${BIN_NAME} sha256 与构建产物一致"
	_log_file "smoke test PASS: host=${HOST_NAME} sha256=${_installed_sha256} build=${build_stamp}"

	if systemd_available; then
		local _boot_enabled _boot_type _boot_before
		_boot_enabled=$(systemctl is-enabled "${BOOT_AUTO_FIX_UNIT}" 2>/dev/null || true)
		_boot_type=$(systemctl show "${BOOT_AUTO_FIX_UNIT}" -p Type --value 2>/dev/null || true)
		_boot_before=$(systemctl show "${BOOT_AUTO_FIX_UNIT}" -p Before --value 2>/dev/null || true)
		if [[ "$_boot_enabled" != "enabled" || "$_boot_type" != "oneshot" || " $_boot_before " != *" cron.service "* ]]; then
			ERROR_MSG="${BOOT_AUTO_FIX_UNIT} verify failed: enabled=${_boot_enabled:-unknown}, type=${_boot_type:-unknown}, before=${_boot_before:-unknown}"
			fail "验证失败 (${BOOT_AUTO_FIX_UNIT} 未启用/类型异常/未排在 cron 前)"
			_log_file "deploy_result host=${HOST_NAME} status=FAIL reason=boot_auto_fix_unit version=${VERSION} head=${head_short} build=${build_stamp} enabled=${_boot_enabled:-unknown} type=${_boot_type:-unknown} before=${_boot_before:-unknown}"
			return 1
		fi
		_log_file "boot auto-fix-all verify PASS: unit=${BOOT_AUTO_FIX_UNIT} enabled=enabled type=oneshot before=cron.service"
	fi

	ok "安装完成 v${VERSION}: ${PREFIX}/bin/${WRAPPER_NAME}  (source ~/.bashrc 生效)"
	_log_file "deploy_result host=${HOST_NAME} status=PASS version=${VERSION} head=${head_short} build=${build_stamp} sha256=${build_sha256} smoke=PASS"
	_log_file "Full log: ${INSTALL_LOG}"
}

# ---- Binary build stamp ----
# 从构建树生成的 include/ai_mirror/version.hpp 抓 build stamp（configure 时写入的
# git short hash）。用户 2026-12-18 指令删除 `am --version` 后，不再从二进制读取；
# 头文件即编译输入，且「已安装产物 == 构建产物」由 sha256 独立校验。
binary_build_stamp() {
	local header="${SCRIPT_DIR}/include/ai_mirror/version.hpp"
	sed -n 's/^#define AI_MIRROR_BUILD "\([^"]*\)".*/\1/p' "$header" 2>/dev/null | head -1
}

# 构建产物自带戳：phase_build 每次成功构建后写入 <bin>.build，随构建目录走。
# 缺失时回退头文件（仅兼容升级前遗留的构建目录）。
artifact_build_stamp() {
	local f="${BUILD_DIR}/bin/${BIN_NAME}.build"
	local s
	s=$(head -1 "$f" 2>/dev/null || true)
	[[ -n "$s" ]] || s=$(binary_build_stamp 2>/dev/null || true)
	printf '%s' "$s"
}

# 仅部署：复用共享 worktree 的 build-release 产物，不重新编译。
# 用于共享 release 目录的其余节点逐节点部署（issue 6c0d1f62）。
phase_deploy_only() {
	CURRENT_PHASE="deploy_only"
	local -a artifacts=("${WRAPPER_NAME}" "${BIN_NAME}")
	local artifact
	for artifact in "${artifacts[@]}"; do
		if [[ ! -f "${BUILD_DIR}/bin/${artifact}" ]]; then
			ERROR_MSG="Missing build artifact: ${BUILD_DIR}/bin/${artifact}"
			fail "部署失败 (缺少构建产物 ${artifact})，请先在同一共享 worktree 执行 bash install.sh --build"
			return 1
		fi
	done

	# 防部署陈旧产物：构建 stamp 必须等于当前 HEAD
	local head_short build_short
	head_short=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)
	build_short=$(artifact_build_stamp)
	if [[ -n "$build_short" && "$build_short" != "$head_short" ]]; then
		ERROR_MSG="Build artifacts stale: build=${build_short}, HEAD=${head_short}"
		fail "构建产物落后于 HEAD (build=${build_short}, head=${head_short})，请先执行 bash install.sh --build"
		return 1
	fi

	info "仅部署模式：复用 ${BUILD_DIR}/bin/ 构建产物（不重新编译）"
	phase_install || return $?
	phase_summary || return $?
}

# ---- Phase: Clean ----
phase_clean() {
	CURRENT_PHASE="clean"
	log "Removing installed files..."

	# Remove wrapper
	if sudo test -f "${PREFIX}/bin/${WRAPPER_NAME}"; then
		if ! sudo rm -f "${PREFIX}/bin/${WRAPPER_NAME}"; then
			ERROR_MSG="Failed to remove ${PREFIX}/bin/${WRAPPER_NAME}"
			return 1
		fi
		log "  Removed ${PREFIX}/bin/${WRAPPER_NAME}"
	fi

	# Remove symlink
	if sudo test -L "${PREFIX}/bin/${BIN_NAME}"; then
		if ! sudo rm -f "${PREFIX}/bin/${BIN_NAME}"; then
			ERROR_MSG="Failed to remove symlink ${PREFIX}/bin/${BIN_NAME}"
			return 1
		fi
		log "  Removed symlink ${PREFIX}/bin/${BIN_NAME}"
	fi

	# Remove all versioned binaries
	local versioned_bins
	versioned_bins=$(sudo ls "${PREFIX}/bin/${BIN_NAME}."* 2>/dev/null | grep -E "${BIN_NAME}\.[0-9]+\.[0-9]+$" || true)
	if [[ -n "$versioned_bins" ]]; then
		for f in $versioned_bins; do
			if ! sudo rm -f "$f"; then
				ERROR_MSG="Failed to remove versioned binary: $f"
				return 1
			fi
			log "  Removed $(basename "$f")"
		done
	fi

	# Remove legacy am.sh if present
	if sudo test -f /etc/profile.d/am.sh; then
		sudo rm -f /etc/profile.d/am.sh
		log "  Removed legacy /etc/profile.d/am.sh"
	fi

	if sudo test -f /etc/bash_completion.d/am; then
		if ! sudo rm -f /etc/bash_completion.d/am; then
			ERROR_MSG="Failed to remove /etc/bash_completion.d/am"
			return 1
		fi
		log "  Removed /etc/bash_completion.d/am"
	fi

	# Remove sudoers rules from ALL locations:
	# - /etc/sudoers.d/zzz-ai-mirror (current, since 2026-08-27 — 组规则兜底)
	# - /etc/sudoers.d/ai-mirror (2026-08-09 ~ 2026-08-27, 旧文件名易被 ALL 遮蔽)
	# - legacy ${CONFIG_DIR}/sudoers.d/ai-mirror (pre-2026-08-09 dead rule)
	# - 用户级规则（方案 A 2026-08-27 追加到各组员自己文件的 MARKER 块，精确删除）
	local sudoers_file
	for sudoers_file in "/etc/sudoers.d/zzz-ai-mirror" "/etc/sudoers.d/zzz-ai-mirror-install" "/etc/sudoers.d/ai-mirror" "${CONFIG_DIR}/sudoers.d/ai-mirror"; do
		if sudo test -f "$sudoers_file"; then
			if ! sudo rm -f "$sudoers_file"; then
				ERROR_MSG="Failed to remove sudoers rule: $sudoers_file"
				return 1
			fi
			log "  Removed sudoers rule: $sudoers_file"
		fi
	done

	# 用户级规则（方案 A）：删除每组员自己文件中的 MARKER 块（BEGIN~END 之间的
	# 注释与全部 NOPASSWD 行），保留文件原有内容（组员的 ALL 等规则不受影响）
	# MARKER 从 ensure-user-sudoers.sh 读取（单一事实来源，防字符串漂移）
	local _ul_marker="ai-mirror user-level NOPASSWD"
	local _ensure_script="${SCRIPT_DIR}/scripts/ensure-user-sudoers.sh"
	if [[ -f "$_ensure_script" ]]; then
		# shellcheck disable=SC1090
		_ul_marker=$(source "$_ensure_script" 2>/dev/null && echo "$MARKER") || _ul_marker="ai-mirror user-level NOPASSWD"
	fi
	local _cu _cx _cid _cmem _carr _csuf
	while IFS=: read -r _cu _cx _cid _cmem; do
		[[ -n "${_cmem:-}" ]] || continue
		IFS=',' read -r -a _carr <<<"$_cmem"
		for _cu in "${_carr[@]}"; do
			_csuf="/etc/sudoers.d/${_cu}"
			if sudo test -f "$_csuf" 2>/dev/null && sudo grep -q "MARKER_${_ul_marker}" "$_csuf" 2>/dev/null; then
				sudo chmod 0644 "$_csuf" 2>/dev/null
				if sudo sed -i "/MARKER_${_ul_marker} (BEGIN)/,/MARKER_${_ul_marker} (END)/d" "$_csuf" 2>/dev/null; then
					sudo chmod 0440 "$_csuf"
					sudo chown root:root "$_csuf"
					log "  Removed user-level ai-mirror NOPASSWD block from: $_csuf"
				else
					ERROR_MSG="Failed to remove user-level sudoers block: $_csuf"
					return 1
				fi
			fi
		done
	done < <(getent group ai-mirror 2>/dev/null || true)

	if sudo test -d "${CONFIG_DIR}"; then
		if ! sudo rm -rf "${CONFIG_DIR}"; then
			ERROR_MSG="Failed to remove config dir ${CONFIG_DIR}/"
			return 1
		fi
		log "  Removed config dir ${CONFIG_DIR}/"
	fi

	if sudo test -d "${DATA_DIR}"; then
		if ! sudo rmdir "${DATA_DIR}" 2>/dev/null; then
			# [log-review] warn:降级自error——data dir 非空可能是运行中产生的数据，跳过删除不影响卸载
			warn "Data dir ${DATA_DIR}/ 非空，跳过删除"
		else
			_log_file "Removed data dir ${DATA_DIR}/"
		fi
	fi

	remove_boot_auto_fix_all
	remove_legacy_mount_watch

	log "Uninstall complete"
}

# ---- Main ----
main() {
	local action="${1:-install}"

	case "$action" in
	--build)
		phase_setup || return $?
		phase_system_deps || return $?
		phase_build || return $?
		phase_verify || return $?
		ok "构建完成: ${BUILD_DIR}/bin/"
		;;
	--clean)
		CURRENT_PHASE="clean"
		phase_setup || return $?
		phase_clean || return $?
		;;
	install | --install)
		phase_setup || return $?
		phase_system_deps || return $?
		phase_build || return $?
		phase_verify || return $?
		phase_install || return $?
		phase_summary || return $?
		;;
	--deploy-only)
		phase_setup || return $?
		phase_deploy_only || return $?
		;;
	--help | -h)
		echo "Usage: bash $0 [--build|--deploy-only|--clean|--help]"
		echo ""
		echo "  (default)       Build and install (sudo used only when needed)"
		echo "  --build         Build and verify only, no sudo needed"
		echo "  --deploy-only   Install from existing ${BUILD_DIR}/bin (no rebuild, sudo needed)"
		echo "  --clean         Remove all installed files (sudo needed)"
		echo "  --help          Show this help"
		;;
	*)
		CURRENT_PHASE="main"
		ERROR_MSG="Unknown action: $action"
		error "Unknown action: $action"
		echo "Usage: bash $0 [--build|--deploy-only|--clean|--help]"
		return 1
		;;
	esac
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
	main "$@"
fi

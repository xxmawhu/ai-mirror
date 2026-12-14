#!/usr/bin/env bash
#
# ai-mirror installer
# Builds from source and installs ai-mirror CLI.
#
# Usage:
#   bash install.sh            # full install (build + deploy, sudo used only when needed)
#   bash install.sh --build    # build only, no sudo needed
#   bash install.sh --deploy-only  # install shared build-release artifacts, no rebuild
#   bash install.sh --self-check   # read-only node deployment status (no sudo)
#   bash install.sh --clean    # remove installed files (sudo needed)
#
# 部署范围 = 节点级：install.sh 只写执行它的节点（/usr/local/bin、
# /etc/systemd/system、/etc/logrotate.d）。共享 release worktree 下 git pull 只在
# 实际拉取的节点触发 post-merge，其余节点需按节点部署（scripts/deploy-all-nodes.sh）。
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
INSTALL_LOG="${LOG_DIR}/install.log"

PREFIX="${AI_MIRROR_PREFIX:-/usr/local}"
CONFIG_DIR="${AI_MIRROR_CONFIG_DIR:-/etc/ai-mirror}"
DATA_DIR="${AI_MIRROR_DATA_DIR:-/var/lib/ai-mirror}"
BIN_NAME="ai-mirror-bin"
WRAPPER_NAME="am"
MOUNT_WATCH_NAME="am-mount-watch"

# ---- Error Tracking ----
CURRENT_PHASE="init"
ERROR_MSG=""
# --self-check 是只读检查：FAIL 表示节点产物落后（检查结论），不是安装故障，
# 不应生成 install-fail 报告。
SUPPRESS_FAIL_REPORT=0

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
	# 只读自检的 FAIL 是产物落后结论，不落安装失败报告（见 SUPPRESS_FAIL_REPORT）
	[[ "${SUPPRESS_FAIL_REPORT:-0}" -eq 1 ]] && return "$exit_code"

	local report_ts
	report_ts=$(date '+%Y%m%d-%H%M%S')
	local report_file="${LOG_DIR}/install-fail-${report_ts}.md"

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
- **Error Message**: ${ERROR_MSG:-unknown (check install.log for details)}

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
$(tail -50 "${INSTALL_LOG}" 2>/dev/null || echo 'install.log not available')
\`\`\`

## Actions

1. Review the error message and failed phase above
2. Check install.log for full details: \`${INSTALL_LOG}\`
3. Fix the issue and re-run: \`bash install.sh\`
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
	_log_file "Install started at $(date)"
	_log_file "PREFIX=${PREFIX} CONFIG_DIR=${CONFIG_DIR} DATA_DIR=${DATA_DIR}"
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
	_log_file "need_configure=$need_configure"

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

	# 共享构建戳（issue 1268fc31）：build 取构建产物的真实 stamp（configure 时
	# 写入 version.hpp 的 git short hash），各节点 am-mount-watch 据此判定 drift。
	local _build_stamp
	_build_stamp=$(deploy_scope_build_stamp "${BUILD_DIR}/bin/${BIN_NAME}")
	if [[ -n "$_build_stamp" ]]; then
		if ! write_stamp_atomic "${BUILD_DIR}/.build-stamp" \
			"build=${_build_stamp}" \
			"head=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)" \
			"built_at=$(date -u +'%Y-%m-%dT%H:%M:%SZ')"; then
			# [log-review] warn：构建戳写入失败只影响多节点收敛触发，不影响本节点产物
			warn "写入共享构建戳失败: ${BUILD_DIR}/.build-stamp"
		fi
	fi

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
	for _attempt in 1 2 3; do
		_src_chk=$(md5sum "${BUILD_DIR}/bin/${WRAPPER_NAME}" 2>/dev/null | cut -d' ' -f1)
		sudo rm -f "${PREFIX}/bin/${WRAPPER_NAME}" 2>/dev/null
		sleep 1
		sudo cp "${BUILD_DIR}/bin/${WRAPPER_NAME}" "${PREFIX}/bin/${WRAPPER_NAME}" 2>/dev/null
		sudo chmod 0755 "${PREFIX}/bin/${WRAPPER_NAME}" 2>/dev/null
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

	local VERSIONED_BIN="${BIN_NAME}.${VERSION}"
	_install_verified=false
	for _attempt in 1 2 3; do
		_src_chk=$(md5sum "${BUILD_DIR}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1)
		sudo rm -f "${PREFIX}/bin/${VERSIONED_BIN}" 2>/dev/null
		sleep 1
		sudo cp "${BUILD_DIR}/bin/${BIN_NAME}" "${PREFIX}/bin/${VERSIONED_BIN}" 2>/dev/null
		sudo chmod 0755 "${PREFIX}/bin/${VERSIONED_BIN}" 2>/dev/null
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

	# Install am-mount-watch (standalone mount health checker for systemd)
	if [[ -f "${BUILD_DIR}/bin/${MOUNT_WATCH_NAME}" ]]; then
		_log_file "install ${MOUNT_WATCH_NAME}: installing from ${BUILD_DIR}/bin/..."
		local SRC_CHECK
		SRC_CHECK=$(md5sum "${BUILD_DIR}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null | cut -d' ' -f1)
		_log_file "install ${MOUNT_WATCH_NAME}: src_checksum=${SRC_CHECK}"

		# Use explicit rm+cp+chmod instead of 'sudo install' to avoid
		# silent failures observed in post-merge hook context where
		# sudo install reports success but target binary unchanged.
		local INSTALL_OK=false
		for attempt in 1 2 3; do
			# Remove target first to bust any FS cache or hardlink
			sudo rm -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null
			sleep 1
			# Copy fresh from source
			sudo cp "${BUILD_DIR}/bin/${MOUNT_WATCH_NAME}" "${PREFIX}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null
			sudo chmod 0755 "${PREFIX}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null
			sync 2>/dev/null || true

			local DST_CHECK
			DST_CHECK=$(md5sum "${PREFIX}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null | cut -d' ' -f1)
			if [[ "$SRC_CHECK" == "$DST_CHECK" ]]; then
				INSTALL_OK=true
				_log_file "install ${MOUNT_WATCH_NAME}: attempt ${attempt} OK (checksum match)"
				break
			else
				_log_file "install ${MOUNT_WATCH_NAME}: attempt ${attempt} checksum mismatch (src=${SRC_CHECK} dst=${DST_CHECK})"
			fi
			sleep 1
		done

		if ! $INSTALL_OK; then
			ERROR_MSG="Failed to install ${MOUNT_WATCH_NAME}"
			fail "安装失败 (${MOUNT_WATCH_NAME})"
			return 1
		fi
		_log_file "installed: ${PREFIX}/bin/${MOUNT_WATCH_NAME}"

		# ---- 内联 systemd 配置（完整维护逻辑，不委托外部脚本） ----
		if command -v systemctl &>/dev/null; then
			log "配置 am-mount-watch systemd 服务（内联）..."
			_log_file "Setting up am-mount-watch systemd service (inline)"

			# 创建日志目录（world-readable）
			sudo mkdir -p /var/log/ai-mirror
			sudo chmod 0755 /var/log/ai-mirror

			# 共享只读视图根（issue 3c0ef406）：只读配置项在此各落 1 条
			# 全局 ro bind，AI home 内是指向它的符号链接，挂载总量不随实体
			# 数增长。root:root 0755；mount_watch 缺目录也会自建，这里保证
			# 首次部署即有且权限归一。
			sudo mkdir -p "${DATA_DIR}/share"
			sudo chown root:root "${DATA_DIR}/share"
			sudo chmod 0755 "${DATA_DIR}/share"

			# 存量超大日志一次性截断（阈值 1GB，防重复触发）。轮转由
			# /etc/logrotate.d/am-mount-watch 负责，此处只处理历史累积文件。
			local mw_log="/var/log/ai-mirror/mount-watch.log"
			if sudo test -f "$mw_log"; then
				local mw_log_size
				mw_log_size=$(sudo stat -c %s "$mw_log" 2>/dev/null || echo 0)
				if [[ "$mw_log_size" =~ ^[0-9]+$ ]] && ((mw_log_size > 1073741824)); then
					sudo truncate -s 0 "$mw_log"
					log "已截断超大 mount-watch 日志（${mw_log_size} 字节）"
					_log_file "truncated ${mw_log} (${mw_log_size} bytes)"
				fi
			fi

			# 1) 迁移：旧版本（<= 2026-12-11）是 timer + oneshot 两个 unit，
			#    中间版本是 Type=simple 常驻进程。旧 timer 必须删除，否则
			#    与本单元（开机 oneshot）形成重复巡检。
			local tmr_file="/etc/systemd/system/am-mount-watch.timer"
			if sudo test -f "$tmr_file"; then
				sudo systemctl stop am-mount-watch.timer 2>/dev/null || true
				sudo systemctl disable am-mount-watch.timer 2>/dev/null || true
				sudo rm -f "$tmr_file"
				# drop-in 目录（如 99-period-15min.conf）随 timer 一起删除，
				# 否则残留配置会在任何重新启用 timer 时复活旧调度。
				sudo rm -rf "${tmr_file}.d"
				_log_file "systemd: legacy am-mount-watch.timer (+drop-ins) stopped and removed"
			fi

			# 2) 创建 service 单元文件（Type=oneshot：开机执行一次巡检后退出）
			local svc_file="/etc/systemd/system/am-mount-watch.service"
			sudo tee "$svc_file" >/dev/null <<UNIT_EOF
[Unit]
Description=am-mount-watch — AI mirror mount health check (single shot at boot)
Documentation=https://github.com/maxx/ai-mirror
After=local-fs.target network-online.target
Wants=network-online.target

[Service]
Type=oneshot
# 2026-12-14 用户指令：删除常驻巡检进程，只在开机检测一次挂载。
# 每次开机执行一次全量巡检后进程退出：不常驻、不自调度、不设 Restart
# （oneshot 配 Restart 会对已结束的单元无限重跑）。--all 关闭分片，单次
# 运行必须覆盖全部 AI 用户，否则未命中的用户永远不被检查。
ExecStart=${PREFIX}/bin/${MOUNT_WATCH_NAME} --all
RemainAfterExit=no
# 宿主过载门禁（load1 > 2xCPU 或内存压力）命中时本轮只记 warning 并退让，
# 不重试：下一次机会是下次开机（或安装时重跑）。
# 单轮预算 120s（进程内看门狗），系统层给 300s 兜底。
TimeoutStartSec=300
# 维护作业降载（2026-12-11 用户指令：先降载与限额，再修复）：
# 以最低优先级运行，不与实盘/研究进程抢 CPU 与 IO。
Nice=10
IOSchedulingClass=idle
User=root
Group=root
StandardOutput=append:/var/log/ai-mirror/mount-watch.log
StandardError=append:/var/log/ai-mirror/mount-watch.log
SyslogIdentifier=am-mount-watch

# mount_watch: minimal privileges.  It runs as root and needs:
# - Full filesystem access (reads .am_status on BeeGFS FUSE mounts)
# - CAP_SYS_ADMIN (calls mount/umount to remount stale bind mounts)
# - Socket access (stat() on FUSE requires communication with FUSE daemon)
# No hardening options that would block BeeGFS FUSE access.

[Install]
WantedBy=multi-user.target
UNIT_EOF
			local svc_rc=$?
			# [log-review] warn:降级自error——systemd service 单元写入失败是预期内异常（sudo tee 可能在非 systemd 系统或容器内失败），不影响主程序安装
			[[ $svc_rc -ne 0 ]] && {
				warn "创建 am-mount-watch.service 失败"
				ERROR_MSG="systemd service unit creation failed"
			}

			# 2b) 日志轮转：append 模式下 systemd 持有写 fd，用 copytruncate
			# 原地截断，无需重启服务即可轮转。
			local lr_file="/etc/logrotate.d/am-mount-watch"
			local lr_rc=0
			sudo tee "$lr_file" >/dev/null <<LOGROTATE_EOF || lr_rc=$?
/var/log/ai-mirror/mount-watch.log {
    daily
    rotate 7
    maxsize 200M
    missingok
    notifempty
    compress
    delaycompress
    copytruncate
    su root root
}
LOGROTATE_EOF
			# [log-review] warn:降级自error——logrotate 配置写入失败不影响巡检功能，仅失去自动轮转
			if [[ $lr_rc -ne 0 ]]; then
				warn "创建 logrotate 配置失败"
			else
				_log_file "installed: ${lr_file}"
			fi

			# 3) 重载 daemon + 启用并执行一次巡检（安装即 immediate check）
			if [[ $svc_rc -eq 0 ]]; then
				# [P004-1] 显式检查 daemon-reload 失败，不再用 || true 掩蔽
				if sudo systemctl daemon-reload 2>/dev/null; then
					_log_file "systemd: daemon-reload OK"
				else
					# [防御] daemon-reload 可能因非交互 sudo 失败（post-merge hook 场景）
					# systemd 使用旧配置但 service 文件已更新，需重跑 install.sh 或手动
					# --restart-systemd 触发 daemon-reload 生效
					_log_file "systemd: daemon-reload failed (retry via install.sh or --restart-systemd)"
				fi
				sudo systemctl enable am-mount-watch.service 2>/dev/null || true
				# oneshot：restart 会同步跑完一次全量巡检后返回（旧 Type=simple
				# 常驻进程同时被停掉）；此后只在开机时由 WantedBy 触发一次。
				if sudo systemctl restart am-mount-watch.service 2>/dev/null; then
					_log_file "systemd: oneshot service enabled and ran once"
					ok "am-mount-watch 已安装为开机单次巡检（oneshot，安装后已执行一次）"
				else
					# [log-review] warn:降级自error——单次巡检失败可能是宿主过载退让或挂载异常，不影响主程序功能
					warn "am-mount-watch 单次巡检执行失败，请检查: systemctl status am-mount-watch.service"
					_log_file "systemd: oneshot service run FAILED"
				fi
			else
				# [log-review] warn:降级自error——systemd 单元文件写入失败后单元可能不完整，但不影响 ai-mirror 主程序功能
				warn "am-mount-watch systemd 单元文件创建异常，请检查 systemd 状态"
			fi
		else
			# [log-review] warn:降级自error——systemctl 不可用（容器/非 systemd 系统），跳过 systemd 配置不影响主程序安装
			warn "systemctl 不可用，跳过 systemd 配置"
		fi
	fi

	_log_file "installed: ${PREFIX}/bin/${WRAPPER_NAME}, ${PREFIX}/bin/${VERSIONED_BIN} -> ${BIN_NAME}"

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
# - env_keep HOME（2026-08-31 issue am/am-mount-watch 缺陷 P1-1）：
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
	# 命令全集见 docs/install-sudo-permissions.md（A~H 类）。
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
					warn "install 免密白名单写入但自检失败（${_inst_file}），后续安装可能仍提示密码（用 scripts/diag-sudoers.sh 复核）"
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
	#   2) 终极裁决：实际执行 `sudo -n -u root <bin> health`（health 只读无副作用、
	#      白名单内），sudo -n 强制非交互 —— 免密生效 exit 0；被遮蔽/无规则报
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
			warn "部署完成后请验证: am health 应免密执行；完整复核: sudo bash scripts/diag-sudoers.sh maxx"
		elif [[ ${#_fail_users[@]} -gt 0 ]]; then
			error "sudoers NOPASSWD 未对以下组员实际免密生效（${_fail_users[*]}），可用 scripts/diag-sudoers.sh 定位、scripts/ensure-user-sudoers.sh 修复"
			return 1
		else
			ok "sudoers NOPASSWD 规则已双层验证（存在性 + 实际裁决）生效（${check_users[*]} 可免密执行 am）"
		fi
	fi

	if ! getent group ai-mirror &>/dev/null; then
		sudo groupadd --system ai-mirror 2>/dev/null || true
	fi

	# 本机部署戳（issue 1268fc31）：记录本节点实际安装的 build 与共享目录，
	# 供 am-mount-watch 与共享构建戳比对；原子写避免读到半截内容。
	# 同一份内容再写一份到共享 release 仓的 .git/ 下：/var/lib 是本机目录，
	# 从任一节点无法看到其他节点是否已收敛；.git/ 属共享簿记位置（不进发布
	# 工作树），三节点各自的 deploy.<host> 可被任意节点直接读取采样。
	local _host _installed_stamp
	_host=$(hostname -s 2>/dev/null || hostname 2>/dev/null || echo unknown)
	_installed_stamp=$(deploy_scope_build_stamp "${PREFIX}/bin/${BIN_NAME}")
	if [[ -n "$_installed_stamp" ]]; then
		local _stamp_lines=(
			"build=${_installed_stamp}"
			"release_dir=${SCRIPT_DIR}"
			"build_dir=${BUILD_DIR}"
			"installed_at=$(date -u +'%Y-%m-%dT%H:%M:%SZ')"
		)
		local _stamp_target
		for _stamp_target in \
			"${DATA_DIR}/deployed.${_host}" \
			"${SCRIPT_DIR}/.git/deploy.${_host}"; do
			if ! write_stamp_atomic "$_stamp_target" "${_stamp_lines[@]}"; then
				# [log-review] warn：部署戳失败只影响多节点收敛判定，不影响本节点运行
				warn "写入部署戳失败: ${_stamp_target}"
			fi
		done
	fi

	ok "安装 v${VERSION}"
}

# ---- Phase: Summary ----
phase_summary() {
	local VERSION
	VERSION=$(get_version)

	# Final binary integrity check: verify ALL installed binaries match
	# their build sources.  'sudo install' may appear to succeed without
	# actually updating the file due to caching or concurrent overwrites.
	_log_file "phase_summary: verifying installed binaries..."
	local _binaries=("${WRAPPER_NAME}" "${MOUNT_WATCH_NAME}")
	local _b
	for _b in "${_binaries[@]}"; do
		if [[ -f "${BUILD_DIR}/bin/${_b}" ]]; then
			local _src_chk
			_src_chk=$(md5sum "${BUILD_DIR}/bin/${_b}" 2>/dev/null | cut -d' ' -f1)
			local _dst_chk
			_dst_chk=$(md5sum "${PREFIX}/bin/${_b}" 2>/dev/null | cut -d' ' -f1)
			if [[ "$_src_chk" != "$_dst_chk" ]]; then
				_log_file "phase_summary: ${_b} checksum mismatch (src=${_src_chk} dst=${_dst_chk}), reinstalling..."
				# [P004-2] BeeGFS 上 sudo install 可能静默失败 → 显式 rm+cp+chmod+sync
				sudo rm -f "${PREFIX}/bin/${_b}" 2>/dev/null
				sudo cp "${BUILD_DIR}/bin/${_b}" "${PREFIX}/bin/${_b}" 2>/dev/null
				sudo chmod 0755 "${PREFIX}/bin/${_b}" 2>/dev/null
				sync 2>/dev/null || true
				_dst_chk=$(md5sum "${PREFIX}/bin/${_b}" 2>/dev/null | cut -d' ' -f1)
				if [[ "$_src_chk" == "$_dst_chk" ]]; then
					_log_file "phase_summary: ${_b} reinstall OK (checksum match)"
				else
					warn "${_b} 安装后校验不一致 (src=${_src_chk} dst=${_dst_chk})"
				fi
			fi
		fi
	done
	# Also verify the versioned ai-mirror-bin (symlink target)
	local _versioned_bin="${BIN_NAME}.${VERSION}"
	if [[ -f "${BUILD_DIR}/bin/${BIN_NAME}" && -f "${PREFIX}/bin/${_versioned_bin}" ]]; then
		local _src_chk _dst_chk
		_src_chk=$(md5sum "${BUILD_DIR}/bin/${BIN_NAME}" 2>/dev/null | cut -d' ' -f1)
		_dst_chk=$(md5sum "${PREFIX}/bin/${_versioned_bin}" 2>/dev/null | cut -d' ' -f1)
		if [[ "$_src_chk" != "$_dst_chk" ]]; then
			_log_file "phase_summary: ${_versioned_bin} checksum mismatch, reinstalling..."
			# [P004-2] BeeGFS 上 sudo install 可能静默失败 → 显式 rm+cp+chmod+sync
			sudo rm -f "${PREFIX}/bin/${_versioned_bin}" 2>/dev/null
			sudo cp "${BUILD_DIR}/bin/${BIN_NAME}" "${PREFIX}/bin/${_versioned_bin}" 2>/dev/null
			sudo chmod 0755 "${PREFIX}/bin/${_versioned_bin}" 2>/dev/null
			sync 2>/dev/null || true
		fi
	fi

	ok "安装完成 v${VERSION}: ${PREFIX}/bin/${WRAPPER_NAME}  (source ~/.bashrc 生效)"

	# [P004-3] 部署后 smoke test：验证版本号与基本命令可用
	# 直接调用真实 binary（绕开 wrapper 的 sudo 提升），用 --version 返回码验证部署产物。
	if [[ -x "${PREFIX}/bin/${BIN_NAME}" ]]; then
		local _smoke_out
		_smoke_out=$("${PREFIX}/bin/${BIN_NAME}" --version 2>&1 | head -1) || true
		if [[ -n "$_smoke_out" && "$_smoke_out" == *"$VERSION"* ]]; then
			ok "smoke test: ${BIN_NAME} 版本匹配 (${_smoke_out})"
			_log_file "smoke test PASS: ${_smoke_out}"
		else
			# [log-review] warn:降级自error——版本输出异常属部署产物异常，但可不阻塞安装流程，供人工复核
			warn "smoke test: ${BIN_NAME} --version 未能匹配期望 ${VERSION} (got: '${_smoke_out:-无输出}')"
			_log_file "smoke test FAIL: expected *${VERSION}*, got '${_smoke_out:-empty}'"
		fi
	else
		# [log-review] warn:降级自error——二进制缺失属安装异常但可重装恢复，不影响已安装其他组件
		warn "smoke test: ${PREFIX}/bin/${BIN_NAME} 不存在"
		_log_file "smoke test FAIL: ${BIN_NAME} not found"
	fi

	# am-mount-watch 是开机 oneshot：正常态是「已启用 + 上次运行成功」，不是常驻 active
	if command -v systemctl &>/dev/null && [[ -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}" ]]; then
		local mw_type mw_enabled mw_result
		mw_type=$(systemctl show -p Type --value am-mount-watch.service 2>/dev/null || true)
		mw_enabled=$(systemctl is-enabled am-mount-watch.service 2>/dev/null || true)
		mw_result=$(systemctl show -p Result --value am-mount-watch.service 2>/dev/null || true)
		if [[ "$mw_type" == "oneshot" && "$mw_enabled" == "enabled" ]] && [[ -z "$mw_result" || "$mw_result" == "success" ]]; then
			ok "systemd: am-mount-watch 开机单次巡检已启用（oneshot，上次结果 ${mw_result:-pending}）"
		else
			# [log-review] warn:降级自error——单元状态异常可能因系统无 systemd 或安装阶段配置失败，不影响主程序功能
			warn "systemd: am-mount-watch 单元状态异常（type=${mw_type:-unknown} enabled=${mw_enabled:-unknown} result=${mw_result:-unknown}）"
		fi
		if systemctl is-active --quiet "am-mount-watch.timer" 2>/dev/null; then
			# [log-review] warn:降级自error——旧 timer 残留会造成重复巡检，需人工清理，不阻塞安装结论
			warn "systemd: 旧 am-mount-watch.timer 仍在运行（与开机巡检重复），请清理该单元"
		fi
		_log_file "systemd status: type=${mw_type:-unknown} enabled=${mw_enabled:-unknown} result=${mw_result:-unknown}"
	fi

	_log_file "Full log: ${INSTALL_LOG}"

	# 部署范围自检（节点级）：安装结束即打印本节点产物证据，避免
	# 「一台成功即宣告全员完成」（issue 6c0d1f62）。
	# 自检 FAIL 是产物落后结论，不改变安装成功结论，故不向上传递失败。
	deploy_scope_check | tee -a "${INSTALL_LOG}" || true
}

# ---- Deployment scope (node-level) ----
# 背景（issue 6c0d1f62）：三节点共享同一 beegfs release worktree，git pull 只在
# 真正执行拉取的节点触发 post-merge；install.sh 只写执行节点的 /usr/local/bin、
# /etc/systemd/system、/etc/logrotate.d。其余节点 worktree 已 up-to-date，不会 pull，
# 产物永不更新。故部署范围 = 节点级：必须逐节点安装并逐节点自检。
DEPLOY_SCOPE_MAX_LOG_BYTES=1073741824

# 从二进制 --version 抓 build stamp（configure 时写入的 git short hash）
deploy_scope_build_stamp() {
	local bin="$1"
	"$bin" --version 2>/dev/null | sed -n 's/.*build: \([0-9A-Za-z._-]*\).*/\1/p' | head -1
}

# 原子写构建戳/部署戳（issue 1268fc31）：tmp 与目标同目录同文件系统，mv 原子
# 替换；目录不可写时按需 sudo（发布目录与 /var/lib/ai-mirror 均属 root）。
write_stamp_atomic() {
	local target="$1"
	shift
	local dir
	dir=$(dirname "$target")
	if [[ -w "$dir" ]]; then
		mkdir -p "$dir" || return 1
		local tmp
		tmp=$(mktemp "${dir}/.stamp.XXXXXX") || return 1
		if ! printf '%s\n' "$@" >"$tmp"; then
			rm -f "$tmp"
			return 1
		fi
		if ! chmod 0644 "$tmp" || ! mv -f "$tmp" "$target"; then
			rm -f "$tmp"
			return 1
		fi
	else
		sudo mkdir -p "$dir" || return 1
		local tmp
		tmp=$(sudo mktemp "${dir}/.stamp.XXXXXX") || return 1
		if ! printf '%s\n' "$@" | sudo tee "$tmp" >/dev/null; then
			sudo rm -f "$tmp"
			return 1
		fi
		if ! sudo chmod 0644 "$tmp" || ! sudo mv -f "$tmp" "$target"; then
			sudo rm -f "$tmp"
			return 1
		fi
	fi
}

deploy_scope_human_size() {
	local bytes="${1:-0}"
	[[ "$bytes" =~ ^[0-9]+$ ]] || bytes=0
	if ((bytes >= 1073741824)); then
		awk -v b="$bytes" 'BEGIN{printf "%.1fG", b/1073741824}'
	elif ((bytes >= 1048576)); then
		awk -v b="$bytes" 'BEGIN{printf "%.1fM", b/1048576}'
	else
		echo "${bytes}B"
	fi
}

# 只读采集本节点部署状态：打印 [deploy-scope] 行并设置 DEPLOY_SCOPE_RESULT
deploy_scope_check() {
	local node expect_build installed_build drift service_type service_enabled service_result logrotate_state
	local log_bytes binary_mtime installed_dir
	local -a reasons=()

	node=$(hostname 2>/dev/null || echo unknown)
	expect_build=$(git -C "${SCRIPT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)
	installed_dir="${PREFIX}/bin"
	installed_build=$(deploy_scope_build_stamp "${installed_dir}/${BIN_NAME}")
	binary_mtime=$(stat -c '%y' "${installed_dir}/${MOUNT_WATCH_NAME}" 2>/dev/null | cut -d. -f1)
	[[ -n "$binary_mtime" ]] || binary_mtime=missing

	# 与共享构建产物逐字节比对（build-release 在同一 beegfs worktree 内三节点共享）
	drift=unknown
	if [[ -f "${BUILD_DIR}/bin/${MOUNT_WATCH_NAME}" && -f "${installed_dir}/${MOUNT_WATCH_NAME}" ]]; then
		local src_md5 dst_md5
		src_md5=$(md5sum "${BUILD_DIR}/bin/${MOUNT_WATCH_NAME}" 2>/dev/null | cut -d' ' -f1)
		dst_md5=$(md5sum "${installed_dir}/${MOUNT_WATCH_NAME}" 2>/dev/null | cut -d' ' -f1)
		if [[ -n "$src_md5" && "$src_md5" == "$dst_md5" ]]; then
			drift=no
		else
			drift=yes
		fi
	fi

	service_type=$(systemctl show am-mount-watch.service -p Type --value 2>/dev/null || true)
	[[ -n "$service_type" ]] || service_type=unknown
	# 开机 oneshot：正常态是「已启用且上次运行成功」，不是常驻 active。
	service_enabled=$(systemctl is-enabled am-mount-watch.service 2>/dev/null || true)
	[[ -n "$service_enabled" ]] || service_enabled=unknown
	service_result=$(systemctl show am-mount-watch.service -p Result --value 2>/dev/null || true)
	[[ -n "$service_result" ]] || service_result=unknown

	logrotate_state=missing
	[[ -f /etc/logrotate.d/am-mount-watch ]] && logrotate_state=present

	log_bytes=$(stat -c %s /var/log/ai-mirror/mount-watch.log 2>/dev/null || echo 0)
	[[ "$log_bytes" =~ ^[0-9]+$ ]] || log_bytes=0

	[[ -f "${installed_dir}/${MOUNT_WATCH_NAME}" ]] || reasons+=(binary_missing)
	[[ "$drift" == "yes" ]] && reasons+=(binary_drift)
	[[ "$installed_build" == "$expect_build" ]] || reasons+=(build_stamp_mismatch)
	[[ "$service_type" == "oneshot" ]] || reasons+=(service_unit_stale)
	[[ "$service_enabled" == "enabled" ]] || reasons+=(service_not_enabled)
	[[ -z "$service_result" || "$service_result" == "success" ]] || reasons+=(service_last_run_failed)
	[[ "$logrotate_state" == "present" ]] || reasons+=(logrotate_missing)
	((log_bytes <= DEPLOY_SCOPE_MAX_LOG_BYTES)) || reasons+=(log_too_large)

	DEPLOY_SCOPE_RESULT=PASS
	((${#reasons[@]} > 0)) && DEPLOY_SCOPE_RESULT=FAIL

	echo "[deploy-scope] node=${node}"
	echo "[deploy-scope] expect_build=${expect_build} installed_build=${installed_build:-unknown} binary_drift=${drift}"
	echo "[deploy-scope] binary=${installed_dir}/${MOUNT_WATCH_NAME} mtime=${binary_mtime}"
	echo "[deploy-scope] type=${service_type} enabled=${service_enabled} last_result=${service_result} logrotate=${logrotate_state} mount_watch_log=$(deploy_scope_human_size "$log_bytes")"
	if [[ "$DEPLOY_SCOPE_RESULT" == "PASS" ]]; then
		echo "[deploy-scope] result=PASS reasons=none"
		return 0
	fi
	local joined
	joined=$(
		IFS=,
		echo "${reasons[*]}"
	)
	echo "[deploy-scope] result=FAIL reasons=${joined}"
	return 1
}

# 只读自检：无需 sudo。FAIL 退出码 1（不生成安装失败报告）
phase_self_check() {
	CURRENT_PHASE="self_check"
	SUPPRESS_FAIL_REPORT=1
	mkdir -p "${LOG_DIR}" 2>/dev/null || true
	deploy_scope_check | tee -a "${LOG_DIR}/deploy-check.$(date +%Y%m%d).log"
	local rc=${PIPESTATUS[0]}
	[[ $rc -eq 0 ]]
}

# 仅部署：复用共享 worktree 的 build-release 产物，不重新编译。
# 用于共享 release 目录的其余节点逐节点部署（issue 6c0d1f62）。
phase_deploy_only() {
	CURRENT_PHASE="deploy_only"
	local -a artifacts=("${WRAPPER_NAME}" "${BIN_NAME}" "${MOUNT_WATCH_NAME}")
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
	build_short=$(deploy_scope_build_stamp "${BUILD_DIR}/bin/${BIN_NAME}")
	if [[ -n "$build_short" && "$build_short" != "$head_short" ]]; then
		ERROR_MSG="Build artifacts stale: build=${build_short}, HEAD=${head_short}"
		fail "构建产物落后于 HEAD (build=${build_short}, head=${head_short})，请先执行 bash install.sh --build"
		return 1
	fi

	info "仅部署模式：复用 ${BUILD_DIR}/bin/ 构建产物（不重新编译）"
	phase_install || return $?
	phase_summary || return $?
}

# ---- Phase: Restart systemd ----
phase_restart_systemd() {
	CURRENT_PHASE="restart_systemd"

	if ! command -v systemctl &>/dev/null; then
		# [log-review] warn:降级自error——systemctl 不可用（容器/非 systemd 系统），无法重启 systemd 服务但主程序功能不受影响
		warn "systemctl 不可用，无法重启 systemd 服务"
		return 1
	fi

	if ! sudo test -f /etc/systemd/system/am-mount-watch.service 2>/dev/null; then
		# [log-review] warn:降级自error——service 文件不存在说明未安装，重启功能不可用但不影响主程序
		warn "am-mount-watch.service 未安装，请先执行 install.sh"
		return 1
	fi

	log "执行一次 am-mount-watch 巡检（oneshot）..."
	# [P004-1] 显式检查 daemon-reload 失败，不再用 || true 掩蔽
	if sudo systemctl daemon-reload 2>/dev/null; then
		_log_file "systemd: daemon-reload OK"
	else
		# [log-review] warn:降级自error——daemon-reload 失败不阻断执行流程（service 文件已存在），主程序功能不受影响
		warn "systemd: daemon-reload 失败（将尝试继续，service 文件可能未生效）"
		_log_file "systemd: daemon-reload FAILED"
	fi

	# 旧版本 timer 可能残留（升级路径）：先停掉，避免与本单元重复巡检。
	if sudo test -f /etc/systemd/system/am-mount-watch.timer || sudo test -d /etc/systemd/system/am-mount-watch.timer.d; then
		sudo systemctl stop am-mount-watch.timer 2>/dev/null || true
		sudo systemctl disable am-mount-watch.timer 2>/dev/null || true
		sudo rm -f /etc/systemd/system/am-mount-watch.timer
		sudo rm -rf /etc/systemd/system/am-mount-watch.timer.d
		sudo systemctl daemon-reload 2>/dev/null || true
		_log_file "systemd: legacy timer (+drop-ins) removed"
	fi

	if sudo systemctl restart am-mount-watch.service 2>/dev/null; then
		ok "am-mount-watch 单次巡检已执行（oneshot，不常驻）"
		_log_file "systemd: oneshot service ran once"
	else
		# [log-review] warn:降级自error——单次巡检失败可能是宿主过载退让，不影响主程序
		warn "am-mount-watch 执行失败，请检查: systemctl status am-mount-watch.service"
	fi

	local mw_result
	mw_result=$(systemctl show -p Result --value am-mount-watch.service 2>/dev/null || true)
	if [[ -z "$mw_result" || "$mw_result" == "success" ]]; then
		ok "am-mount-watch.service 上次运行结果 success（oneshot）"
	else
		# [log-review] warn:降级自error——运行结果非 success 需人工研判，不影响主程序
		warn "am-mount-watch.service 上次运行结果 ${mw_result}，请检查: systemctl status am-mount-watch.service"
	fi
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

	# Clean up systemd service if am-mount-watch was installed
	# (完整维护逻辑：停止→禁用→删除单元文件→重载daemon→删除binary，内联不委托外部脚本)
	if command -v systemctl &>/dev/null && (sudo test -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}" || sudo test -f /etc/systemd/system/am-mount-watch.service 2>/dev/null || sudo test -f /etc/systemd/system/am-mount-watch.timer 2>/dev/null); then
		log "停止并移除 am-mount-watch systemd 服务（内联）..."
		_log_file "Removing am-mount-watch systemd service (inline)"
		sudo systemctl stop am-mount-watch.timer 2>/dev/null || true
		sudo systemctl disable am-mount-watch.timer 2>/dev/null || true
		sudo systemctl stop am-mount-watch.service 2>/dev/null || true
		sudo systemctl disable am-mount-watch.service 2>/dev/null || true
		sudo rm -f /etc/systemd/system/am-mount-watch.service
		sudo rm -f /etc/systemd/system/am-mount-watch.timer
		sudo rm -rf /etc/systemd/system/am-mount-watch.timer.d
		sudo rm -rf /etc/systemd/system/am-mount-watch.service.d
		sudo rm -f /etc/logrotate.d/am-mount-watch
		# [P004-1] 显式检查 daemon-reload 失败，不再用 || true 掩蔽
		if sudo systemctl daemon-reload 2>/dev/null; then
			_log_file "systemd: daemon-reload OK (after cleanup)"
		else
			_log_file "systemd: daemon-reload FAILED (after cleanup)"
		fi
		_log_file "systemd: oneshot service stopped, disabled, removed (legacy timer too)"
		sudo rm -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}"
		log "  Removed am-mount-watch binary + systemd 服务"
		ok "am-mount-watch systemd 服务已清理"
	elif [[ -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}" ]]; then
		# systemctl 不可用，仅删除 binary
		sudo rm -f "${PREFIX}/bin/${MOUNT_WATCH_NAME}"
		log "  Removed am-mount-watch binary（systemctl 不可用，跳过 systemd）"
	fi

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
	--restart-systemd)
		CURRENT_PHASE="restart_systemd"
		phase_setup || return $?
		phase_restart_systemd || return $?
		;;
	--deploy-only)
		phase_setup || return $?
		phase_deploy_only || return $?
		;;
	--self-check)
		phase_self_check || return $?
		;;
	--help | -h)
		echo "Usage: bash $0 [--build|--deploy-only|--self-check|--clean|--restart-systemd|--help]"
		echo ""
		echo "  (default)       Build and install (sudo used only when needed)"
		echo "  --build         Build and verify only, no sudo needed"
		echo "  --deploy-only   Install from existing ${BUILD_DIR}/bin (no rebuild, sudo needed)"
		echo "  --self-check    Read-only node deployment check (no sudo, FAIL exit=1)"
		echo "  --clean         Remove all installed files (sudo needed)"
		echo "  --restart-systemd  执行一次 am-mount-watch 巡检（oneshot，不常驻）"
		echo "  --help          Show this help"
		;;
	*)
		CURRENT_PHASE="main"
		ERROR_MSG="Unknown action: $action"
		error "Unknown action: $action"
		echo "Usage: bash $0 [--build|--deploy-only|--self-check|--clean|--help]"
		return 1
		;;
	esac
}

main "$@"

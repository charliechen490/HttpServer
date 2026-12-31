#!/usr/bin/env bash
# Read-only bare-metal Linux preflight check for HttpServer benchmarks.
#
# STRICTLY READ-ONLY: This script NEVER runs `sysctl -w`, `ulimit -n`, or writes
# any files on the host. It only inspects host parameters, toolchain versions,
# and the target binary's build metadata / symbol table.
#
# Exit codes:
#   0  All required checks passed (may include WARN unless --strict is given)
#   1  --strict was set and one or more WARN checks were triggered
#   2  One or more hard FAIL checks failed (e.g. sanitizer binary, missing tools)
#   3  Invalid CLI arguments

set -euo pipefail

BINARY="./build/release/examples/httpserver_demo"
SKIP_BINARY=0
STRICT=0

usage() {
    cat <<'EOF'
Usage: benchmarks/preflight.sh [OPTIONS]

Read-only Linux host and binary preflight checker for reproducible benchmarks.
Never modifies host sysctls, ulimits, or files.

Options:
  --binary PATH      Path to Release httpserver_demo binary
                     (default: ./build/release/examples/httpserver_demo)
  --binary=PATH      Same as --binary PATH
  --skip-binary      Skip local binary validation (for remote --target-url mode)
  --strict           Treat WARN results as non-zero exit (code 1)
  --help, -h         Show this help message and exit
EOF
}

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --binary)
            if [[ "$#" -lt 2 ]]; then
                echo "Error: missing value for --binary" >&2
                exit 3
            fi
            BINARY="$2"
            shift 2
            ;;
        --binary=*)
            BINARY="${1#*=}"
            shift
            ;;
        --skip-binary)
            SKIP_BINARY=1
            shift
            ;;
        --strict)
            STRICT=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "Error: unknown argument '$1'" >&2
            usage >&2
            exit 3
            ;;
    esac
done

PASS_COUNT=0
WARN_COUNT=0
FAIL_COUNT=0

report_pass() {
    PASS_COUNT=$((PASS_COUNT + 1))
    printf '[PASS] %s\n' "$1"
}

report_warn() {
    WARN_COUNT=$((WARN_COUNT + 1))
    printf '[WARN] %s\n' "$1"
    if [[ -n "${2:-}" ]]; then
        printf '       Remediation: %s\n' "$2"
    fi
}

report_fail() {
    FAIL_COUNT=$((FAIL_COUNT + 1))
    printf '[FAIL] %s\n' "$1"
    if [[ -n "${2:-}" ]]; then
        printf '       Remediation: %s\n' "$2"
    fi
}

read_proc_value() {
    local path="$1"
    if [[ -r "${path}" ]]; then
        tr '\t' ' ' < "${path}" | awk '{$1=$1; print}'
    fi
}

detect_container_or_vm() {
    local reasons=()
    if [[ -f /.dockerenv ]]; then
        reasons+=("/.dockerenv present")
    fi
    if [[ -f /run/.containerenv ]]; then
        reasons+=("/run/.containerenv present")
    fi
    if [[ -r /proc/1/cgroup ]] && grep -Eq '(docker|containerd|kubepods|lxc|podman)' /proc/1/cgroup 2>/dev/null; then
        reasons+=("container cgroup detected")
    fi
    local krel
    krel="$(uname -r 2>/dev/null || true)"
    if [[ "${krel}" =~ (linuxkit|microsoft|WSL|wsl) ]]; then
        reasons+=("virtualized kernel (${krel})")
    fi
    if command -v systemd-detect-virt >/dev/null 2>&1; then
        local virt
        virt="$(systemd-detect-virt 2>/dev/null || true)"
        if [[ -n "${virt}" && "${virt}" != "none" ]]; then
            reasons+=("systemd-detect-virt=${virt}")
        fi
    fi

    if [[ "${#reasons[@]}" -gt 0 ]]; then
        local joined="${reasons[0]}"
        local i
        for (( i = 1; i < ${#reasons[@]}; ++i )); do
            joined+="; ${reasons[i]}"
        done
        echo "${joined}"
        return 0
    fi
    return 1
}

echo "=== HttpServer Read-Only Benchmark Preflight ==="
echo "Note: Strictly read-only; no sysctls, ulimits, or files are modified."
echo

# 1. OS, Kernel, CPU, Memory
echo "--- Host Specification ---"
OS_NAME="$(uname -s 2>/dev/null || echo unknown)"
echo "Kernel: $(uname -a 2>/dev/null || echo unknown)"

if [[ "${OS_NAME}" != "Linux" ]]; then
    report_fail "Operating system is '${OS_NAME}', expected Linux." \
        "Run on a bare-metal Linux host (or via ./scripts/dev-container.sh for smoke checks only)."
else
    report_pass "Operating system is Linux."
fi

if VIRT_REASON="$(detect_container_or_vm)"; then
    report_warn "Container/VM environment detected (${VIRT_REASON}). Results are NOT official performance baselines." \
        "Run formal benchmarks on bare-metal Linux."
else
    report_pass "No container or VM marker detected."
fi
# Stable machine-readable field consumed by run-benchmarks.sh.
printf '[META] virtualization_reason=%s\n' "${VIRT_REASON}"

if command -v nproc >/dev/null 2>&1; then
    CPU_CORES="$(nproc)"
else
    CPU_CORES="unknown"
fi
CPU_MODEL="unknown"
if [[ -r /proc/cpuinfo ]]; then
    CPU_MODEL="$(awk -F: '/^(model name|Hardware|Processor|Model)/ {sub(/^[ \t]+/, "", $2); print $2; exit}' /proc/cpuinfo || true)"
    if [[ -z "${CPU_MODEL}" ]]; then
        CPU_MODEL="$(uname -m 2>/dev/null || echo unknown)"
    fi
fi
MEM_TOTAL="unknown"
if [[ -r /proc/meminfo ]]; then
    MEM_TOTAL="$(awk '/^MemTotal:/ {printf "%s %s", $2, $3; exit}' /proc/meminfo || true)"
fi
echo "CPU cores: ${CPU_CORES} | CPU model: ${CPU_MODEL} | MemTotal: ${MEM_TOTAL}"
echo

# 2. File Descriptors & Limits
echo "--- File Descriptor Limits ---"
NOFILE="$(ulimit -n 2>/dev/null || echo unknown)"
if [[ "${NOFILE}" == "unlimited" ]]; then
    report_pass "ulimit -n is unlimited (>= 65536)."
elif [[ "${NOFILE}" =~ ^[0-9]+$ ]]; then
    if (( NOFILE >= 65536 )); then
        report_pass "ulimit -n = ${NOFILE} (>= 65536)."
    else
        report_warn "ulimit -n = ${NOFILE} (< 65536)." \
            "Run 'ulimit -n 65536' in the shell and persist in /etc/security/limits.conf."
    fi
else
    report_warn "Could not read numeric ulimit -n (got '${NOFILE}')." \
        "Verify shell open-file limit >= 65536."
fi

FILE_MAX="$(read_proc_value /proc/sys/fs/file-max || true)"
if [[ "${FILE_MAX}" =~ ^[0-9]+$ ]]; then
    if (( FILE_MAX >= 2097152 )); then
        report_pass "fs.file-max = ${FILE_MAX} (>= 2097152)."
    elif (( FILE_MAX >= 65536 )); then
        report_warn "fs.file-max = ${FILE_MAX} (< 2097152 recommended for high concurrency)." \
            "sudo sysctl -w fs.file-max=2097152"
    else
        report_warn "fs.file-max = ${FILE_MAX} (< 65536)." \
            "sudo sysctl -w fs.file-max=2097152"
    fi
else
    report_warn "Cannot read /proc/sys/fs/file-max."
fi
echo

# 3. TCP & Perf Sysctls
echo "--- TCP & Profiling Sysctls ---"
SOMAXCONN="$(read_proc_value /proc/sys/net/core/somaxconn || true)"
if [[ "${SOMAXCONN}" =~ ^[0-9]+$ ]]; then
    if (( SOMAXCONN >= 4096 )); then
        report_pass "net.core.somaxconn = ${SOMAXCONN} (>= 4096)."
    else
        report_warn "net.core.somaxconn = ${SOMAXCONN} (< 4096)." \
            "sudo sysctl -w net.core.somaxconn=4096"
    fi
else
    report_warn "Cannot read /proc/sys/net/core/somaxconn."
fi

SYN_BACKLOG="$(read_proc_value /proc/sys/net/ipv4/tcp_max_syn_backlog || true)"
if [[ "${SYN_BACKLOG}" =~ ^[0-9]+$ ]]; then
    if (( SYN_BACKLOG >= 4096 )); then
        report_pass "net.ipv4.tcp_max_syn_backlog = ${SYN_BACKLOG} (>= 4096)."
    else
        report_warn "net.ipv4.tcp_max_syn_backlog = ${SYN_BACKLOG} (< 4096)." \
            "sudo sysctl -w net.ipv4.tcp_max_syn_backlog=4096"
    fi
else
    report_warn "Cannot read /proc/sys/net/ipv4/tcp_max_syn_backlog."
fi

PORT_RANGE="$(read_proc_value /proc/sys/net/ipv4/ip_local_port_range || true)"
if [[ "${PORT_RANGE}" =~ ^([0-9]+)[[:space:]]+([0-9]+)$ ]]; then
    PORT_LOW="${BASH_REMATCH[1]}"
    PORT_HIGH="${BASH_REMATCH[2]}"
    PORT_SPAN=$((PORT_HIGH - PORT_LOW + 1))
    if (( PORT_SPAN >= 50000 )); then
        report_pass "net.ipv4.ip_local_port_range = ${PORT_LOW} ${PORT_HIGH} (span=${PORT_SPAN})."
    else
        report_warn "net.ipv4.ip_local_port_range = ${PORT_LOW} ${PORT_HIGH} (span=${PORT_SPAN} < 50000; short-conn tests may exhaust ephemeral ports)." \
            "sudo sysctl -w net.ipv4.ip_local_port_range='10240 65535'"
    fi
else
    report_warn "Cannot read /proc/sys/net/ipv4/ip_local_port_range."
fi

TW_REUSE="$(read_proc_value /proc/sys/net/ipv4/tcp_tw_reuse || true)"
if [[ "${TW_REUSE}" =~ ^[0-9]+$ ]]; then
    if (( TW_REUSE == 1 || TW_REUSE == 2 )); then
        report_pass "net.ipv4.tcp_tw_reuse = ${TW_REUSE} (enabled; 2=loopback only, 1=global)."
    else
        report_warn "net.ipv4.tcp_tw_reuse = ${TW_REUSE} (disabled)." \
            "sudo sysctl -w net.ipv4.tcp_tw_reuse=1  # or 2 for loopback-only reuse"
    fi
else
    report_warn "Cannot read /proc/sys/net/ipv4/tcp_tw_reuse."
fi

PERF_PARANOID="$(read_proc_value /proc/sys/kernel/perf_event_paranoid || true)"
if [[ "${PERF_PARANOID}" =~ ^-?[0-9]+$ ]]; then
    if (( PERF_PARANOID <= 1 )); then
        report_pass "kernel.perf_event_paranoid = ${PERF_PARANOID} (<= 1, perf CPU profiling allowed)."
    else
        report_warn "kernel.perf_event_paranoid = ${PERF_PARANOID} (> 1, unprivileged perf may be restricted)." \
            "sudo sysctl -w kernel.perf_event_paranoid=1"
    fi
else
    report_warn "Cannot read /proc/sys/kernel/perf_event_paranoid."
fi
echo

# 4. Toolchain & Dependencies
echo "--- Toolchain & Dependencies ---"
if command -v openssl >/dev/null 2>&1; then
    OPENSSL_VER_STR="$(openssl version 2>/dev/null || echo unknown)"
    OPENSSL_MAJOR="$(echo "${OPENSSL_VER_STR}" | awk '{print $2}' | awk -F. '{print $1}')"
    if [[ "${OPENSSL_MAJOR}" =~ ^[0-9]+$ ]] && (( OPENSSL_MAJOR >= 3 )); then
        report_pass "OpenSSL >= 3.0 (${OPENSSL_VER_STR})."
    else
        report_fail "OpenSSL version < 3.0 or unparseable (${OPENSSL_VER_STR})." \
            "Install OpenSSL 3.0+ (e.g. apt-get install openssl libssl-dev)."
    fi
else
    report_fail "openssl command not found." \
        "Install OpenSSL 3.0+ (e.g. apt-get install openssl libssl-dev)."
fi

FOUND_COMPILER=0
for cc in clang++ g++; do
    if command -v "${cc}" >/dev/null 2>&1; then
        FOUND_COMPILER=1
        report_pass "Compiler ${cc}: $("${cc}" --version 2>/dev/null | head -n 1)."
    fi
done
if (( FOUND_COMPILER == 0 )); then
    report_warn "Neither clang++ nor g++ found in PATH." \
        "Install clang or g++ to build Release binaries."
fi

for tool in cmake ninja; do
    if command -v "${tool}" >/dev/null 2>&1; then
        report_pass "Tool ${tool}: $("${tool}" --version 2>/dev/null | head -n 1)."
    else
        report_warn "Build tool '${tool}' not found in PATH." \
            "Install ${tool} (e.g. apt-get install cmake ninja-build)."
    fi
done

for tool in wrk curl; do
    if command -v "${tool}" >/dev/null 2>&1; then
        report_pass "Required benchmark tool '${tool}' found: $(command -v "${tool}")."
    else
        report_fail "Required benchmark tool '${tool}' not found in PATH." \
            "Install ${tool} (e.g. apt-get install ${tool})."
    fi
done

if command -v taskset >/dev/null 2>&1; then
    report_pass "CPU affinity tool 'taskset' found: $(command -v taskset)."
else
    report_warn "Optional CPU pinning tool 'taskset' not found." \
        "Install util-linux for single-host CPU isolation."
fi

if command -v perf >/dev/null 2>&1; then
    report_pass "Profiling tool 'perf' found: $(perf --version 2>/dev/null | head -n 1)."
else
    report_warn "Optional profiling tool 'perf' not found (flamegraph capture unavailable)." \
        "Install linux-tools-generic / linux-tools-\$(uname -r) on bare-metal Linux."
fi
echo

# 5. Release Binary Anti-Footgun Check
echo "--- Binary Release Anti-Footgun Check ---"
echo "Target binary: ${BINARY}"

if (( SKIP_BINARY == 1 )); then
    report_pass "Binary check skipped (--skip-binary set for remote --target-url mode)."
elif [[ ! -f "${BINARY}" ]]; then
    report_fail "Target binary not found: ${BINARY}" \
        "Build Release binary: cmake --preset release && cmake --build --preset release"
elif [[ ! -x "${BINARY}" ]]; then
    report_fail "Target binary is not executable: ${BINARY}" \
        "chmod +x '${BINARY}' or rebuild with Release preset."
else
    VERSION_OUT="$("${BINARY}" --version 2>&1 || true)"
    echo "Binary --version: ${VERSION_OUT}"

    if [[ -z "${VERSION_OUT}" ]]; then
        report_fail "Binary --version returned empty output." \
            "Rebuild with Release preset: cmake --preset release && cmake --build --preset release"
    else
        # Validate build type metadata
        BUILD_TYPE="$(printf '%s\n' "${VERSION_OUT}" | sed -n 's/.*Build:[[:space:]]*\([^|[:space:]]*\).*/\1/p' | head -n 1)"
        if [[ "${BUILD_TYPE}" == "Release" ]]; then
            report_pass "Build metadata reports Build: Release."
        else
            report_fail "Build metadata reports Build: '${BUILD_TYPE:-unknown}' (expected Release; Debug/RelWithDebInfo/ASan/TSan rejected)." \
                "Rebuild with Release preset: cmake --preset release && cmake --build --preset release"
        fi

        # Validate Sanitizers metadata
        SAN_META="$(printf '%s\n' "${VERSION_OUT}" | sed -n 's/.*Sanitizers:[[:space:]]*\([^|[:space:]]*\).*/\1/p' | head -n 1)"
        if [[ "${SAN_META}" == "none" ]]; then
            report_pass "Build metadata reports Sanitizers: none."
        else
            report_fail "Build metadata reports Sanitizers: '${SAN_META:-missing}' (must be 'none' for benchmarks!)." \
                "Do NOT benchmark Sanitizer builds; run: cmake --preset release && cmake --build --preset release"
        fi
    fi

    # Inspect symbol table via nm and/or readelf
    SYM_PATTERN='(__asan_|__tsan_|__ubsan_|__lsan_)'
    INSPECTED=0
    SAN_MATCHES=""

    if command -v nm >/dev/null 2>&1; then
        INSPECTED=1
        MATCH_NM="$({ nm "${BINARY}" 2>/dev/null || true; nm -D "${BINARY}" 2>/dev/null || true; } | grep -E "${SYM_PATTERN}" | head -n 5 || true)"
        if [[ -n "${MATCH_NM}" ]]; then
            SAN_MATCHES="${MATCH_NM}"
        fi
    fi

    if [[ -z "${SAN_MATCHES}" ]] && command -v readelf >/dev/null 2>&1; then
        INSPECTED=1
        MATCH_RE="$({ readelf -sW "${BINARY}" 2>/dev/null || true; } | grep -E "${SYM_PATTERN}" | head -n 5 || true)"
        if [[ -n "${MATCH_RE}" ]]; then
            SAN_MATCHES="${MATCH_RE}"
        fi
    fi

    if (( INSPECTED == 0 )); then
        report_warn "Neither 'nm' nor 'readelf' is available to inspect symbols for sanitizer instrumentation." \
            "Install binutils (apt-get install binutils) for complete anti-footgun verification."
    elif [[ -n "${SAN_MATCHES}" ]]; then
        report_fail "Sanitizer symbols detected in binary (${BINARY}):"$'\n'"${SAN_MATCHES}" \
            "Rebuild without sanitizers: cmake --preset release && cmake --build --preset release"
    else
        report_pass "Symbol table clean: no __asan_/__tsan_/__ubsan_/__lsan_ symbols found."
    fi
fi

echo
echo "=== Preflight Summary: PASS=${PASS_COUNT} WARN=${WARN_COUNT} FAIL=${FAIL_COUNT} ==="

if (( FAIL_COUNT > 0 )); then
    exit 2
fi
if (( STRICT == 1 && WARN_COUNT > 0 )); then
    echo "Strict mode enabled: failing due to ${WARN_COUNT} warning(s)." >&2
    exit 1
fi
exit 0

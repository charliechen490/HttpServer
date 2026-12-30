#!/usr/bin/env bash
# Reproducible 6-scenario benchmark harness for HttpServer (bare-metal Linux).
#
# Runs:
#   1. Read-only preflight + Release binary anti-footgun check (hard fail on sanitizers)
#   2. Warmup (default 5s) -> Formal sampling (default 30s x 3 rounds)
#   3. Per-scenario archival into benchmarks/results/<timestamp>/ (gitignored):
#      - Exact server CLI & client command lines
#      - Raw wrk / script outputs
#      - /metrics before & after snapshots + computed delta
#      - CPU utilization (/proc/<pid>/stat delta) & multi-round VmRSS plateau samples
#      - Optional perf record -g data (--perf)
#
# Usage:
#   ./benchmarks/run-benchmarks.sh --help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
SCRIPTS_DIR="${SCRIPT_DIR}/scripts"

BINARY="./build/release/examples/httpserver_demo"
TARGET_URL=""
SCENARIO="all"
WARMUP_S=5
DURATION_S=30
ROUNDS=3
THREADS=4
CONNECTIONS=128
IO_THREADS=4
SC1_IO_THREADS="1,2,4"
WORKER_THREADS=4
SLOW_MS=5
SERVER_CPUS=""
CLIENT_CPUS=""
OUTPUT_DIR=""
TLS_CERT=""
TLS_KEY=""
ALLOW_WARNINGS=0
ENABLE_PERF=0

usage() {
    cat <<'EOF'
Usage: benchmarks/run-benchmarks.sh [OPTIONS]

Options:
  --binary=PATH            Path to Release httpserver_demo binary
                           (default: ./build/release/examples/httpserver_demo)
  --target-url=URL         Two-host mode: benchmark an already-running remote server URL
                           (e.g. http://10.0.0.2:8080 or https://10.0.0.2:8443)
  --scenario=SPEC          all | 1..6 | comma list like 1,3,5 (default: all)
  --warmup=S               Warmup duration in seconds before formal rounds (default: 5)
  --duration=S             Formal wrk duration per round in seconds (default: 30)
  --rounds=N               Number of formal rounds for steady-state RSS plateau (default: 3)
  --threads=N              wrk client threads (default: 4)
  --connections=N          wrk concurrent connections (default: 128)
  --io-threads=N           Server Sub Loop threads for scenarios 2/3/5/6 (default: 4)
  --sc1-io-threads=LIST    Comma list for Scenario 1 scaling sweep (default: 1,2,4)
  --worker-threads=N       Server worker pool threads for Scenario 4 worker mode (default: 4)
  --slow-ms=N              ms parameter for /api/slow in Scenario 4 (default: 5)
  --server-cpus=LIST       Optional taskset -c CPU list for local server
  --client-cpus=LIST       Optional taskset -c CPU list for wrk clients
  --output-dir=DIR         Output directory (default: benchmarks/results/<UTC timestamp>)
  --tls-cert=PATH          TLS certificate PEM for Scenario 2 (optional; auto-temp if omitted)
  --tls-key=PATH           TLS private key PEM for Scenario 2 (optional; auto-temp if omitted)
  --allow-warnings         Allow preflight WARN (e.g. Docker smoke tests); binary anti-footgun
                           failures still hard-abort
  --perf                   Record optional `perf record -g` profile on Scenario 1 if permitted
  --help, -h               Show this help message and exit
EOF
}

require_opt_val() {
    if [[ "$2" -lt 2 ]]; then
        echo "Error: missing value for $1" >&2
        usage >&2
        exit 2
    fi
}

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --binary=*) BINARY="${1#*=}"; shift ;;
        --binary) require_opt_val "$1" "$#"; BINARY="$2"; shift 2 ;;
        --target-url=*) TARGET_URL="${1#*=}"; shift ;;
        --target-url) require_opt_val "$1" "$#"; TARGET_URL="$2"; shift 2 ;;
        --scenario=*) SCENARIO="${1#*=}"; shift ;;
        --scenario) require_opt_val "$1" "$#"; SCENARIO="$2"; shift 2 ;;
        --warmup=*) WARMUP_S="${1#*=}"; shift ;;
        --warmup) require_opt_val "$1" "$#"; WARMUP_S="$2"; shift 2 ;;
        --duration=*) DURATION_S="${1#*=}"; shift ;;
        --duration) require_opt_val "$1" "$#"; DURATION_S="$2"; shift 2 ;;
        --rounds=*) ROUNDS="${1#*=}"; shift ;;
        --rounds) require_opt_val "$1" "$#"; ROUNDS="$2"; shift 2 ;;
        --threads=*) THREADS="${1#*=}"; shift ;;
        --threads) require_opt_val "$1" "$#"; THREADS="$2"; shift 2 ;;
        --connections=*) CONNECTIONS="${1#*=}"; shift ;;
        --connections) require_opt_val "$1" "$#"; CONNECTIONS="$2"; shift 2 ;;
        --io-threads=*) IO_THREADS="${1#*=}"; shift ;;
        --io-threads) require_opt_val "$1" "$#"; IO_THREADS="$2"; shift 2 ;;
        --sc1-io-threads=*) SC1_IO_THREADS="${1#*=}"; shift ;;
        --sc1-io-threads) require_opt_val "$1" "$#"; SC1_IO_THREADS="$2"; shift 2 ;;
        --worker-threads=*) WORKER_THREADS="${1#*=}"; shift ;;
        --worker-threads) require_opt_val "$1" "$#"; WORKER_THREADS="$2"; shift 2 ;;
        --slow-ms=*) SLOW_MS="${1#*=}"; shift ;;
        --slow-ms) require_opt_val "$1" "$#"; SLOW_MS="$2"; shift 2 ;;
        --server-cpus=*) SERVER_CPUS="${1#*=}"; shift ;;
        --server-cpus) require_opt_val "$1" "$#"; SERVER_CPUS="$2"; shift 2 ;;
        --client-cpus=*) CLIENT_CPUS="${1#*=}"; shift ;;
        --client-cpus) require_opt_val "$1" "$#"; CLIENT_CPUS="$2"; shift 2 ;;
        --output-dir=*) OUTPUT_DIR="${1#*=}"; shift ;;
        --output-dir) require_opt_val "$1" "$#"; OUTPUT_DIR="$2"; shift 2 ;;
        --tls-cert=*) TLS_CERT="${1#*=}"; shift ;;
        --tls-cert) require_opt_val "$1" "$#"; TLS_CERT="$2"; shift 2 ;;
        --tls-key=*) TLS_KEY="${1#*=}"; shift ;;
        --tls-key) require_opt_val "$1" "$#"; TLS_KEY="$2"; shift 2 ;;
        --allow-warnings) ALLOW_WARNINGS=1; shift ;;
        --perf) ENABLE_PERF=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) echo "Error: unknown argument '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -n "${TLS_CERT}" || -n "${TLS_KEY}" ]]; then
    if [[ -z "${TLS_CERT}" || -z "${TLS_KEY}" ]]; then
        echo "Error: --tls-cert and --tls-key must be specified together." >&2
        exit 2
    fi
fi

# Resolve relative binary path cleanly against CWD when its directory exists.
if [[ "${BINARY}" != /* ]]; then
    bin_dir="$(dirname "${BINARY}")"
    if [[ -d "${bin_dir}" ]]; then
        BINARY="$(cd "${bin_dir}" && pwd)/$(basename "${BINARY}")"
    fi
fi

# Normalize scenario selection
SELECTED_SCENARIOS=()
if [[ "${SCENARIO}" == "all" ]]; then
    SELECTED_SCENARIOS=(1 2 3 4 5 6)
else
    IFS=',' read -r -a raw_sc <<< "${SCENARIO}"
    for s in "${raw_sc[@]}"; do
        if [[ ! "${s}" =~ ^[1-6]$ ]]; then
            echo "Error: invalid scenario '${s}' (expected all or 1..6)." >&2
            exit 2
        fi
        SELECTED_SCENARIOS+=("${s}")
    done
fi

should_run_scenario() {
    local target="$1"
    for s in "${SELECTED_SCENARIOS[@]}"; do
        if [[ "${s}" == "${target}" ]]; then
            return 0
        fi
    done
    return 1
}

TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
if [[ -z "${OUTPUT_DIR}" ]]; then
    OUTPUT_DIR="${REPO_ROOT}/benchmarks/results/${TIMESTAMP}"
fi
mkdir -p "${OUTPUT_DIR}"

TEMP_CERT_DIR=""
ACTIVE_SERVER_PID=""
ACTIVE_PERF_PID=""

cleanup_all() {
    if [[ -n "${ACTIVE_PERF_PID}" ]] && kill -0 "${ACTIVE_PERF_PID}" 2>/dev/null; then
        kill -INT "${ACTIVE_PERF_PID}" 2>/dev/null || true
        wait "${ACTIVE_PERF_PID}" 2>/dev/null || true
    fi
    if [[ -n "${ACTIVE_SERVER_PID}" ]] && kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
        kill -TERM "${ACTIVE_SERVER_PID}" 2>/dev/null || true
        for _ in $(seq 1 40); do
            if ! kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        if kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
            kill -KILL "${ACTIVE_SERVER_PID}" 2>/dev/null || true
        fi
        wait "${ACTIVE_SERVER_PID}" 2>/dev/null || true
    fi
    if [[ -n "${TEMP_CERT_DIR}" && -d "${TEMP_CERT_DIR}" ]]; then
        rm -rf "${TEMP_CERT_DIR}"
    fi
}
trap cleanup_all EXIT

# Container / virtualization detection
IS_VIRTUALIZED=0
VIRT_NOTE=""
if [[ -f /.dockerenv || -f /run/.containerenv ]]; then
    IS_VIRTUALIZED=1
    VIRT_NOTE="Container environment marker detected"
elif [[ -r /proc/1/cgroup ]] && grep -Eq '(docker|containerd|kubepods|lxc|podman)' /proc/1/cgroup 2>/dev/null; then
    IS_VIRTUALIZED=1
    VIRT_NOTE="Container cgroup detected"
elif [[ "$(uname -r 2>/dev/null || true)" =~ (linuxkit|microsoft|WSL|wsl) ]]; then
    IS_VIRTUALIZED=1
    VIRT_NOTE="Virtualized kernel ($(uname -r))"
fi

# 1. Read-only preflight + Release anti-footgun gate
echo "=== Running Read-Only Preflight ==="
PREFLIGHT_ARGS=()
if [[ -n "${TARGET_URL}" ]]; then
    PREFLIGHT_ARGS+=(--skip-binary)
else
    PREFLIGHT_ARGS+=(--binary "${BINARY}")
fi
if (( ALLOW_WARNINGS == 0 )); then
    PREFLIGHT_ARGS+=(--strict)
fi

PREFLIGHT_RC=0
if ! "${SCRIPT_DIR}/preflight.sh" ${PREFLIGHT_ARGS[@]+"${PREFLIGHT_ARGS[@]}"} | tee "${OUTPUT_DIR}/preflight.txt"; then
    PREFLIGHT_RC="${PIPESTATUS[0]}"
fi

if (( PREFLIGHT_RC == 2 )); then
    echo "Error: Preflight hard failure (binary anti-footgun or missing required tools). Aborting." >&2
    exit 2
elif (( PREFLIGHT_RC != 0 )); then
    echo "Error: Preflight failed in strict mode (exit=${PREFLIGHT_RC}). Pass --allow-warnings only for non-baseline smoke checks." >&2
    exit "${PREFLIGHT_RC}"
fi

if (( IS_VIRTUALIZED == 1 )); then
    echo
    echo "**********************************************************************"
    echo "WARNING: ${VIRT_NOTE}."
    echo "         Container/VM numbers are NOT official performance baselines!"
    echo "         Run formal benchmarks on bare-metal Linux."
    echo "**********************************************************************"
    echo
fi

# Capture environment snapshot
CLK_TCK="$(getconf CLK_TCK 2>/dev/null || echo 100)"
{
    echo "TIMESTAMP_UTC=${TIMESTAMP}"
    echo "OUTPUT_DIR=${OUTPUT_DIR}"
    echo "TARGET_URL=${TARGET_URL:-<local>}"
    echo "BINARY=${BINARY}"
    echo "GIT_COMMIT=$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "GIT_DIRTY=$(git -C "${REPO_ROOT}" status --porcelain 2>/dev/null | wc -l | awk '{print ($1 > 0) ? "yes" : "no"}')"
    echo "BINARY_VERSION=$( [[ -x "${BINARY}" ]] && "${BINARY}" --version 2>/dev/null || echo "<remote/unavailable>" )"
    echo "KERNEL=$(uname -a 2>/dev/null || echo unknown)"
    echo "NPROC=$(nproc 2>/dev/null || echo unknown)"
    echo "CLK_TCK=${CLK_TCK}"
    echo "VIRTUALIZED=${IS_VIRTUALIZED}"
    echo "VIRT_NOTE=${VIRT_NOTE}"
    echo "ULIMIT_N=$(ulimit -n 2>/dev/null || echo unknown)"
    echo "OPENSSL=$(openssl version 2>/dev/null || echo unknown)"
    echo "WRK=$(wrk --version 2>&1 | head -n 1 || echo unknown)"
    echo "WARMUP_S=${WARMUP_S} DURATION_S=${DURATION_S} ROUNDS=${ROUNDS}"
    echo "THREADS=${THREADS} CONNECTIONS=${CONNECTIONS} IO_THREADS=${IO_THREADS} WORKER_THREADS=${WORKER_THREADS}"
    echo "SERVER_CPUS=${SERVER_CPUS:-<unpinned>} CLIENT_CPUS=${CLIENT_CPUS:-<unpinned>}"
    echo "MEM_TOTAL=$(awk '/^MemTotal:/ {print $2, $3; exit}' /proc/meminfo 2>/dev/null || echo unknown)"
    echo "--- SYSCTLS ---"
    for f in \
        /proc/sys/fs/file-max \
        /proc/sys/net/core/somaxconn \
        /proc/sys/net/ipv4/tcp_max_syn_backlog \
        /proc/sys/net/ipv4/ip_local_port_range \
        /proc/sys/net/ipv4/tcp_tw_reuse \
        /proc/sys/kernel/perf_event_paranoid; do
        printf '%s = %s\n' "${f}" "$(tr '\t' ' ' < "${f}" 2>/dev/null || echo unreadable)"
    done
} > "${OUTPUT_DIR}/env.txt"

# Helper functions
fetch_metrics() {
    local url="$1"
    local out_file="$2"
    if [[ "${url}" == https://* ]]; then
        curl -sk --max-time 5 "${url}/metrics" > "${out_file}" || : > "${out_file}"
    else
        curl -sS --max-time 5 "${url}/metrics" > "${out_file}" || : > "${out_file}"
    fi
}

compute_metrics_delta() {
    local before_file="$1"
    local after_file="$2"
    local out_file="$3"
    awk '
        /^#/ || NF < 2 { next }
        FNR == NR { before[$1] = $2; next }
        {
            k = $1
            v = $2
            if (k in before) {
                if (k ~ /_(active_connections|outstanding_worker_tasks|active_sessions|uptime_ms)$/) {
                    printf "%s before=%s after=%s\n", k, before[k], v
                } else {
                    printf "%s delta=%.0f (before=%s after=%s)\n", k, (v - before[k]), before[k], v
                }
            } else {
                printf "%s after=%s\n", k, v
            }
        }
    ' "${before_file}" "${after_file}" > "${out_file}"
}

read_cpu_ticks() {
    local pid="$1"
    if [[ -r "/proc/${pid}/stat" ]]; then
        # Field 2 (comm) may contain spaces/parens; parse everything after last ')'.
        awk '{
            idx = index($0, ")")
            if (idx == 0) { print 0; exit }
            rest = substr($0, idx + 2)
            # After state (field 3), utime is field 12 (orig 14), stime is field 13 (orig 15).
            n = split(rest, a, " ")
            print (a[12] + a[13])
        }' "/proc/${pid}/stat"
    else
        echo 0
    fi
}

read_vmrss_kb() {
    local pid="$1"
    if [[ -r "/proc/${pid}/status" ]]; then
        awk '/^VmRSS:/ {print $2; exit}' "/proc/${pid}/status"
    else
        echo "N/A"
    fi
}

start_local_server() {
    local log_file="$1"
    shift
    local -a cmd=()
    if [[ -n "${SERVER_CPUS}" ]] && command -v taskset >/dev/null 2>&1; then
        cmd+=(taskset -c "${SERVER_CPUS}")
    fi
    cmd+=("${BINARY}" "$@")

    LAST_SERVER_CMD="${cmd[*]}"
    : > "${log_file}"
    "${cmd[@]}" > "${log_file}.stdout" 2> "${log_file}" &
    ACTIVE_SERVER_PID=$!

    local bound_port=""
    local scheme="http"
    for _ in $(seq 1 120); do
        if ! kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
            echo "Error: httpserver_demo exited prematurely. Log:" >&2
            cat "${log_file}" >&2
            return 1
        fi
        if [[ -s "${log_file}" ]]; then
            local line
            line="$(grep -m1 'Listening on ' "${log_file}" || true)"
            if [[ -n "${line}" ]]; then
                if [[ "${line}" == *"https://"* ]]; then
                    scheme="https"
                fi
                bound_port="$(printf '%s\n' "${line}" | sed -n 's/.*Listening on https\{0,1\}:\/\/[^:]*:\([0-9][0-9]*\).*/\1/p' | head -n 1 || true)"
                if [[ -n "${bound_port}" ]]; then
                    break
                fi
            fi
        fi
        sleep 0.05
    done
    if [[ -z "${bound_port}" ]]; then
        echo "Error: timed out waiting for server listening port." >&2
        cat "${log_file}" >&2
        return 1
    fi
    LAST_SERVER_URL="${scheme}://127.0.0.1:${bound_port}"
}

stop_local_server() {
    if [[ -n "${ACTIVE_SERVER_PID}" ]]; then
        if kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
            kill -TERM "${ACTIVE_SERVER_PID}" 2>/dev/null || true
            for _ in $(seq 1 80); do
                if ! kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
                    break
                fi
                sleep 0.1
            done
            if kill -0 "${ACTIVE_SERVER_PID}" 2>/dev/null; then
                kill -KILL "${ACTIVE_SERVER_PID}" 2>/dev/null || true
            fi
        fi
        wait "${ACTIVE_SERVER_PID}" 2>/dev/null || true
        ACTIVE_SERVER_PID=""
    fi
}

maybe_start_perf() {
    local pid="$1"
    local out_data="$2"
    ACTIVE_PERF_PID=""
    if (( ENABLE_PERF == 0 )); then
        return 0
    fi
    if ! command -v perf >/dev/null 2>&1; then
        echo "Warning: --perf requested but 'perf' not installed; skipping profiling." >&2
        return 0
    fi
    if perf record -F 99 -g -o "${out_data}" -p "${pid}" > "${out_data}.log" 2>&1 & then
        ACTIVE_PERF_PID=$!
        sleep 0.2
        if ! kill -0 "${ACTIVE_PERF_PID}" 2>/dev/null; then
            echo "Warning: perf record failed (check perf_event_paranoid / CAP_PERFMON); continuing without perf." >&2
            ACTIVE_PERF_PID=""
        fi
    fi
}

maybe_stop_perf() {
    if [[ -n "${ACTIVE_PERF_PID}" ]] && kill -0 "${ACTIVE_PERF_PID}" 2>/dev/null; then
        kill -INT "${ACTIVE_PERF_PID}" 2>/dev/null || true
        wait "${ACTIVE_PERF_PID}" 2>/dev/null || true
        ACTIVE_PERF_PID=""
    fi
}

ensure_tls_certs() {
    if [[ -n "${TLS_CERT}" && -n "${TLS_KEY}" ]]; then
        return 0
    fi
    TEMP_CERT_DIR="$(mktemp -d)"
    "${REPO_ROOT}/scripts/gen-dev-cert.sh" "${TEMP_CERT_DIR}" >/dev/null
    TLS_CERT="${TEMP_CERT_DIR}/cert.pem"
    TLS_KEY="${TEMP_CERT_DIR}/key.pem"
}

SUMMARY_ROWS=()

extract_summary_line() {
    local file="$1"
    local key="$2"
    sed -n "s/^${key}=//p" "${file}" | tail -n 1 || true
}

run_wrk_series() {
    local case_dir="$1"
    local label="$2"
    local url="$3"
    local lua_script="$4"
    local wrk_threads="$5"
    local wrk_conns="$6"
    local server_pid="$7"
    local perf_on_round1="${8:-0}"

    mkdir -p "${case_dir}"
    local -a c_prefix=()
    if [[ -n "${CLIENT_CPUS}" ]] && command -v taskset >/dev/null 2>&1; then
        c_prefix=(taskset -c "${CLIENT_CPUS}")
    fi

    local warmup_cmd="${c_prefix[*]:+${c_prefix[*]} }wrk -t${wrk_threads} -c${wrk_conns} -d${WARMUP_S}s -s ${lua_script} ${url}"
    local formal_cmd="${c_prefix[*]:+${c_prefix[*]} }wrk -t${wrk_threads} -c${wrk_conns} -d${DURATION_S}s --latency -s ${lua_script} ${url}"

    {
        echo "LABEL=${label}"
        echo "SERVER_CMD=${LAST_SERVER_CMD:-<remote>}"
        echo "WARMUP_CMD=${warmup_cmd}"
        echo "FORMAL_CMD=${formal_cmd}"
    } > "${case_dir}/commands.txt"

    echo "  [${label}] warmup ${WARMUP_S}s ..."
    if (( WARMUP_S > 0 )); then
        BENCH_LABEL="${label}_warmup" ${c_prefix[@]+"${c_prefix[@]}"} wrk \
            -t"${wrk_threads}" -c"${wrk_conns}" -d"${WARMUP_S}s" \
            -s "${lua_script}" "${url}" > "${case_dir}/warmup.txt" 2>&1
    fi

    local rss_initial="N/A"
    if [[ -n "${server_pid}" ]]; then
        rss_initial="$(read_vmrss_kb "${server_pid}")"
    fi
    # Derive base URL (scheme://host:port) for /metrics
    local base_url
    base_url="$(printf '%s\n' "${url}" | sed -n 's|\(https\{0,1\}://[^/]*\).*|\1|p')"
    fetch_metrics "${base_url}" "${case_dir}/metrics_before.txt"

    local res_file="${case_dir}/resources.txt"
    echo "RSS_AFTER_WARMUP_KB=${rss_initial}" > "${res_file}"

    local last_qps="N/A" last_p50="N/A" last_p90="N/A" last_p99="N/A" last_p999="N/A" last_err="N/A" last_cpu="N/A"
    for r in $(seq 1 "${ROUNDS}"); do
        echo "  [${label}] round ${r}/${ROUNDS} (${DURATION_S}s) ..."
        local t0_ns t1_ns c0 c1
        t0_ns="$(date +%s%N)"
        if [[ -n "${server_pid}" ]]; then
            c0="$(read_cpu_ticks "${server_pid}")"
        else
            c0=0
        fi
        if (( perf_on_round1 == 1 && r == 1 )) && [[ -n "${server_pid}" ]]; then
            maybe_start_perf "${server_pid}" "${case_dir}/perf.data"
        fi

        BENCH_LABEL="${label}_r${r}" ${c_prefix[@]+"${c_prefix[@]}"} wrk \
            -t"${wrk_threads}" -c"${wrk_conns}" -d"${DURATION_S}s" --latency \
            -s "${lua_script}" "${url}" > "${case_dir}/raw_round_${r}.txt" 2>&1

        if (( perf_on_round1 == 1 && r == 1 )); then
            maybe_stop_perf
        fi
        t1_ns="$(date +%s%N)"
        if [[ -n "${server_pid}" ]]; then
            c1="$(read_cpu_ticks "${server_pid}")"
            local rss_r cpu_pct
            rss_r="$(read_vmrss_kb "${server_pid}")"
            cpu_pct="$(awk -v dc="$((c1 - c0))" -v dt="$((t1_ns - t0_ns))" -v hz="${CLK_TCK}" \
                'BEGIN { sec = dt / 1e9; if (sec > 0 && hz > 0) printf "%.1f", (dc / hz) / sec * 100.0; else print "0.0" }')"
            echo "ROUND_${r}_CPU_PCT=${cpu_pct} ROUND_${r}_VMRSS_KB=${rss_r}" >> "${res_file}"
            last_cpu="${cpu_pct}"
        else
            echo "ROUND_${r}_CPU_PCT=N/A(remote) ROUND_${r}_VMRSS_KB=N/A(remote)" >> "${res_file}"
            last_cpu="N/A"
        fi

        last_qps="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" QPS)"
        last_p50="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" LATENCY_P50_US)"
        last_p90="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" LATENCY_P90_US)"
        last_p99="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" LATENCY_P99_US)"
        last_p999="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" LATENCY_P999_US)"
        last_err="$(extract_summary_line "${case_dir}/raw_round_${r}.txt" NON_2XX_3XX_PCT)"
    done

    fetch_metrics "${base_url}" "${case_dir}/metrics_after.txt"
    compute_metrics_delta "${case_dir}/metrics_before.txt" "${case_dir}/metrics_after.txt" "${case_dir}/metrics_delta.txt"

    SUMMARY_ROWS+=("| ${label} | ${last_qps:-N/A} | ${last_p50:-N/A} | ${last_p90:-N/A} | ${last_p99:-N/A} | ${last_p999:-N/A} | ${last_err:-N/A}% | ${last_cpu}% |")
}

# ==============================================================================
# Scenario 1: Plaintext HTTP/1.1 Keep-Alive multi-thread scaling
# ==============================================================================
if should_run_scenario 1; then
    echo "=== Scenario 1: Plaintext HTTP/1.1 Keep-Alive ==="
    if [[ -n "${TARGET_URL}" ]]; then
        LAST_SERVER_CMD="<remote: ${TARGET_URL}>"
        run_wrk_series "${OUTPUT_DIR}/scenario_1_keepalive_remote" "s1_keepalive_remote" \
            "${TARGET_URL%/}/ping" "${SCRIPTS_DIR}/keepalive_ping.lua" \
            "${THREADS}" "${CONNECTIONS}" "" 0
    else
        IFS=',' read -r -a sc1_list <<< "${SC1_IO_THREADS}"
        for iot in "${sc1_list[@]}"; do
            cdir="${OUTPUT_DIR}/scenario_1_keepalive_io${iot}"
            mkdir -p "${cdir}"
            start_local_server "${cdir}/server.log" \
                --host=127.0.0.1 --port=0 --io-threads="${iot}" --worker-threads=0 \
                --access-log=off --log-level=warn
            perf_flag=0
            if [[ "${iot}" == "${sc1_list[${#sc1_list[@]}-1]}" ]]; then
                perf_flag=1
            fi
            run_wrk_series "${cdir}" "s1_keepalive_io${iot}" \
                "${LAST_SERVER_URL}/ping" "${SCRIPTS_DIR}/keepalive_ping.lua" \
                "${THREADS}" "${CONNECTIONS}" "${ACTIVE_SERVER_PID}" "${perf_flag}"
            stop_local_server
        done
    fi
fi

# ==============================================================================
# Scenario 2: HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 comparison
# ==============================================================================
if should_run_scenario 2; then
    echo "=== Scenario 2: HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 ==="
    if [[ -n "${TARGET_URL}" ]]; then
        LAST_SERVER_CMD="<remote: ${TARGET_URL}>"
        run_wrk_series "${OUTPUT_DIR}/scenario_2_https_remote" "s2_https_remote" \
            "${TARGET_URL%/}/ping" "${SCRIPTS_DIR}/keepalive_ping.lua" \
            "${THREADS}" "${CONNECTIONS}" "" 0
    else
        ensure_tls_certs
        for tls_ver in 1.2 1.3; do
            cdir="${OUTPUT_DIR}/scenario_2_https_tls${tls_ver}"
            mkdir -p "${cdir}"
            start_local_server "${cdir}/server.log" \
                --host=127.0.0.1 --port=0 --io-threads="${IO_THREADS}" --worker-threads=0 \
                --tls-cert="${TLS_CERT}" --tls-key="${TLS_KEY}" --tls-max-version="${tls_ver}" \
                --access-log=off --log-level=warn
            run_wrk_series "${cdir}" "s2_https_tls${tls_ver}" \
                "${LAST_SERVER_URL}/ping" "${SCRIPTS_DIR}/keepalive_ping.lua" \
                "${THREADS}" "${CONNECTIONS}" "${ACTIVE_SERVER_PID}" 0
            stop_local_server
        done
    fi
fi

# ==============================================================================
# Scenario 3: HTTP/1.1 Short-Connection (Connection: close)
# ==============================================================================
if should_run_scenario 3; then
    echo "=== Scenario 3: Short-Connection High Concurrency ==="
    if [[ -n "${TARGET_URL}" ]]; then
        LAST_SERVER_CMD="<remote: ${TARGET_URL}>"
        run_wrk_series "${OUTPUT_DIR}/scenario_3_short_conn_remote" "s3_short_conn_remote" \
            "${TARGET_URL%/}/ping" "${SCRIPTS_DIR}/short_conn.lua" \
            "${THREADS}" "${CONNECTIONS}" "" 0
    else
        cdir="${OUTPUT_DIR}/scenario_3_short_conn"
        mkdir -p "${cdir}"
        start_local_server "${cdir}/server.log" \
            --host=127.0.0.1 --port=0 --io-threads="${IO_THREADS}" --worker-threads=0 \
            --access-log=off --log-level=warn
        run_wrk_series "${cdir}" "s3_short_conn" \
            "${LAST_SERVER_URL}/ping" "${SCRIPTS_DIR}/short_conn.lua" \
            "${THREADS}" "${CONNECTIONS}" "${ACTIVE_SERVER_PID}" 0
        stop_local_server
    fi
fi

# ==============================================================================
# Scenario 4: IoLoop vs WorkerPool hybrid offload (sleep & cpu + /ping P99)
# ==============================================================================
if should_run_scenario 4; then
    echo "=== Scenario 4: IoLoop vs WorkerPool Hybrid Offload ==="
    run_s4_pair() {
        local cdir="$1"
        local label="$2"
        local base_url="$3"
        local slow_kind="$4"
        local server_pid="$5"

        mkdir -p "${cdir}"
        local -a c_prefix=()
        if [[ -n "${CLIENT_CPUS}" ]] && command -v taskset >/dev/null 2>&1; then
            c_prefix=(taskset -c "${CLIENT_CPUS}")
        fi
        local slow_threads=1
        local slow_conns=8
        local ping_threads=2
        local ping_conns=16

        {
            echo "LABEL=${label}"
            echo "SERVER_CMD=${LAST_SERVER_CMD:-<remote>}"
            echo "SLOW_CMD=${c_prefix[*]:+${c_prefix[*]} }BENCH_SLOW_MODE=slow BENCH_SLOW_MS=${SLOW_MS} BENCH_SLOW_KIND=${slow_kind} wrk -t${slow_threads} -c${slow_conns} -d${DURATION_S}s --latency -s ${SCRIPTS_DIR}/slow_mixed.lua ${base_url}"
            echo "PING_CMD=${c_prefix[*]:+${c_prefix[*]} }BENCH_SLOW_MODE=ping wrk -t${ping_threads} -c${ping_conns} -d${DURATION_S}s --latency -s ${SCRIPTS_DIR}/slow_mixed.lua ${base_url}"
        } > "${cdir}/commands.txt"

        if (( WARMUP_S > 0 )); then
            BENCH_SLOW_MODE=mixed BENCH_SLOW_MS="${SLOW_MS}" BENCH_SLOW_KIND="${slow_kind}" \
                ${c_prefix[@]+"${c_prefix[@]}"} wrk -t2 -c16 -d"${WARMUP_S}s" \
                -s "${SCRIPTS_DIR}/slow_mixed.lua" "${base_url}" > "${cdir}/warmup.txt" 2>&1
        fi

        fetch_metrics "${base_url}" "${cdir}/metrics_before.txt"
        echo "RSS_AFTER_WARMUP_KB=$( [[ -n "${server_pid}" ]] && read_vmrss_kb "${server_pid}" || echo N/A )" > "${cdir}/resources.txt"

        local t0_ns t1_ns c0=0 c1=0
        t0_ns="$(date +%s%N)"
        if [[ -n "${server_pid}" ]]; then
            c0="$(read_cpu_ticks "${server_pid}")"
        fi

        BENCH_LABEL="${label}_slow" BENCH_SLOW_MODE=slow BENCH_SLOW_MS="${SLOW_MS}" BENCH_SLOW_KIND="${slow_kind}" \
            ${c_prefix[@]+"${c_prefix[@]}"} wrk -t"${slow_threads}" -c"${slow_conns}" -d"${DURATION_S}s" --latency \
            -s "${SCRIPTS_DIR}/slow_mixed.lua" "${base_url}" > "${cdir}/raw_slow.txt" 2>&1 &
        local pid_slow=$!

        BENCH_LABEL="${label}_ping" BENCH_SLOW_MODE=ping BENCH_SLOW_MS="${SLOW_MS}" BENCH_SLOW_KIND="${slow_kind}" \
            ${c_prefix[@]+"${c_prefix[@]}"} wrk -t"${ping_threads}" -c"${ping_conns}" -d"${DURATION_S}s" --latency \
            -s "${SCRIPTS_DIR}/slow_mixed.lua" "${base_url}" > "${cdir}/raw_ping.txt" 2>&1 &
        local pid_ping=$!

        wait "${pid_slow}" "${pid_ping}"
        t1_ns="$(date +%s%N)"

        local cpu_pct="N/A"
        if [[ -n "${server_pid}" ]]; then
            c1="$(read_cpu_ticks "${server_pid}")"
            cpu_pct="$(awk -v dc="$((c1 - c0))" -v dt="$((t1_ns - t0_ns))" -v hz="${CLK_TCK}" \
                'BEGIN { sec = dt / 1e9; if (sec > 0 && hz > 0) printf "%.1f", (dc / hz) / sec * 100.0; else print "0.0" }')"
            echo "CPU_PCT=${cpu_pct} VMRSS_AFTER_KB=$(read_vmrss_kb "${server_pid}")" >> "${cdir}/resources.txt"
        fi

        fetch_metrics "${base_url}" "${cdir}/metrics_after.txt"
        compute_metrics_delta "${cdir}/metrics_before.txt" "${cdir}/metrics_after.txt" "${cdir}/metrics_delta.txt"

        SUMMARY_ROWS+=("| ${label}_slow | $(extract_summary_line "${cdir}/raw_slow.txt" QPS) | $(extract_summary_line "${cdir}/raw_slow.txt" LATENCY_P50_US) | $(extract_summary_line "${cdir}/raw_slow.txt" LATENCY_P90_US) | $(extract_summary_line "${cdir}/raw_slow.txt" LATENCY_P99_US) | $(extract_summary_line "${cdir}/raw_slow.txt" LATENCY_P999_US) | $(extract_summary_line "${cdir}/raw_slow.txt" NON_2XX_3XX_PCT)% | ${cpu_pct}% |")
        SUMMARY_ROWS+=("| ${label}_ping | $(extract_summary_line "${cdir}/raw_ping.txt" QPS) | $(extract_summary_line "${cdir}/raw_ping.txt" LATENCY_P50_US) | $(extract_summary_line "${cdir}/raw_ping.txt" LATENCY_P90_US) | $(extract_summary_line "${cdir}/raw_ping.txt" LATENCY_P99_US) | $(extract_summary_line "${cdir}/raw_ping.txt" LATENCY_P999_US) | $(extract_summary_line "${cdir}/raw_ping.txt" NON_2XX_3XX_PCT)% | ${cpu_pct}% |")
    }

    if [[ -n "${TARGET_URL}" ]]; then
        LAST_SERVER_CMD="<remote: ${TARGET_URL}>"
        for kind in sleep cpu; do
            run_s4_pair "${OUTPUT_DIR}/scenario_4_remote_${kind}" "s4_remote_${kind}" "${TARGET_URL%/}" "${kind}" ""
        done
    else
        for mode in io worker; do
            wt=0
            if [[ "${mode}" == "worker" ]]; then
                wt="${WORKER_THREADS}"
            fi
            for kind in sleep cpu; do
                cdir="${OUTPUT_DIR}/scenario_4_${mode}_${kind}"
                mkdir -p "${cdir}"
                # Single Sub Loop (--io-threads=1) ensures /ping and /api/slow contend on the
                # exact same event loop so IoLoop head-of-line blocking vs WorkerPool offload is clear.
                start_local_server "${cdir}/server.log" \
                    --host=127.0.0.1 --port=0 --io-threads=1 --worker-threads="${wt}" \
                    --slow-mode="${mode}" --access-log=off --log-level=warn
                run_s4_pair "${cdir}" "s4_${mode}_${kind}" "${LAST_SERVER_URL}" "${kind}" "${ACTIVE_SERVER_PID}"
                stop_local_server
            done
        done
    fi
fi

# ==============================================================================
# Scenario 5: High-concurrency Session read/write/rotate/logout mix
# ==============================================================================
if should_run_scenario 5; then
    echo "=== Scenario 5: High-Concurrency Session Mix ==="
    if [[ -n "${TARGET_URL}" ]]; then
        LAST_SERVER_CMD="<remote: ${TARGET_URL}>"
        run_wrk_series "${OUTPUT_DIR}/scenario_5_session_remote" "s5_session_remote" \
            "${TARGET_URL%/}" "${SCRIPTS_DIR}/session_mix.lua" \
            "${THREADS}" "${CONNECTIONS}" "" 0
    else
        cdir="${OUTPUT_DIR}/scenario_5_session_mix"
        mkdir -p "${cdir}"
        start_local_server "${cdir}/server.log" \
            --host=127.0.0.1 --port=0 --io-threads="${IO_THREADS}" --worker-threads=0 \
            --access-log=off --log-level=warn
        run_wrk_series "${cdir}" "s5_session_mix" \
            "${LAST_SERVER_URL}" "${SCRIPTS_DIR}/session_mix.lua" \
            "${THREADS}" "${CONNECTIONS}" "${ACTIVE_SERVER_PID}" 0
        stop_local_server
    fi
fi

# ==============================================================================
# Scenario 6: Slow-client backpressure + live SIGTERM graceful shutdown
# ==============================================================================
if should_run_scenario 6; then
    echo "=== Scenario 6: Slow-Client Backpressure & Live SIGTERM ==="
    cdir="${OUTPUT_DIR}/scenario_6_slow_client_sigterm"
    mkdir -p "${cdir}"
    if [[ -n "${TARGET_URL}" ]]; then
        echo "SKIPPED=remote --target-url mode does not manage remote server PID for SIGTERM" > "${cdir}/summary.txt"
        echo "  [s6] skipped in --target-url mode (requires local server PID for SIGTERM)."
    else
        s6_args=(
            --binary="${BINARY}"
            --host=127.0.0.1
            --port=0
            --io-threads="${IO_THREADS}"
            --worker-threads="${WORKER_THREADS}"
            --duration=$((DURATION_S < 4 ? DURATION_S : 4))
            --output-dir="${cdir}"
        )
        if [[ -n "${SERVER_CPUS}" ]]; then
            s6_args+=(--server-cpus="${SERVER_CPUS}")
        fi
        if [[ -n "${CLIENT_CPUS}" ]]; then
            s6_args+=(--client-cpus="${CLIENT_CPUS}")
        fi
        "${SCRIPTS_DIR}/slow_client_and_sigterm.sh" "${s6_args[@]}"
    fi
fi

# Generate summary.md
{
    echo "# Benchmark Summary (${TIMESTAMP})"
    echo
    if (( IS_VIRTUALIZED == 1 )); then
        echo "> **WARNING**: ${VIRT_NOTE}. These numbers are **NOT** official performance baselines!"
        echo
    fi
    echo "- Git commit: \`$(git -C "${REPO_ROOT}" rev-parse HEAD 2>/dev/null || echo unknown)\`"
    echo "- Binary: \`${BINARY}\`"
    echo "- Version: \`$( [[ -x "${BINARY}" ]] && "${BINARY}" --version 2>/dev/null || echo "<remote/unavailable>" )\`"
    echo "- Warmup: \`${WARMUP_S}s\`, Duration: \`${DURATION_S}s\`, Rounds: \`${ROUNDS}\`"
    echo "- wrk note: Results are collected with \`wrk\` (closed-loop coordinated omission caveat applies; see \`benchmarks/REPORT_TEMPLATE.md\`)."
    echo
    echo "| Case | QPS | P50 (us) | P90 (us) | P99 (us) | P999 (us) | Non-2xx/3xx % | CPU % |"
    echo "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
    for row in ${SUMMARY_ROWS[@]+"${SUMMARY_ROWS[@]}"}; do
        if [[ -n "${row}" ]]; then
            echo "${row}"
        fi
    done
    echo
    if [[ -f "${OUTPUT_DIR}/scenario_6_slow_client_sigterm/summary.txt" ]]; then
        echo "## Scenario 6 (Slow Client & SIGTERM)"
        echo '```text'
        cat "${OUTPUT_DIR}/scenario_6_slow_client_sigterm/summary.txt"
        echo '```'
    fi
} > "${OUTPUT_DIR}/summary.md"

echo
echo "=== Benchmark run complete ==="
echo "Results archived to: ${OUTPUT_DIR}"
echo "Summary: ${OUTPUT_DIR}/summary.md"

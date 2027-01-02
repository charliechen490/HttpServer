#!/usr/bin/env bash
# Same-machine before/after comparison harness for Issue 11 hotpath candidates.
#
# Builds Release binaries from isolated temporary git worktrees for the baseline
# and each candidate ref (without switching the caller's working tree), runs
# identical Scenario 1 Keep-Alive series via benchmarks/run-benchmarks.sh in
# either ABBA interleaved rounds (default, canceling thermal/scheduling drift)
# or sequential mode, optionally measures high-concurrency steady-state VmRSS,
# and generates a Markdown comparison report.
#
# Usage:
#   ./benchmarks/compare-hotpath.sh --help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

PRESET="release"
REFS_SPEC="baseline=main,buffer-reuse=perf/issue11-response-buffer-reuse,to-chars=perf/issue11-response-to-chars,router-cursor=perf/issue11-router-path-cursor"
IO_THREADS=1
THREADS=2
CONNECTIONS=32
TEST_PATH="/ping"
WARMUP_S=3
DURATION_S=15
ROUNDS=4
INTERLEAVE=1
COOLDOWN_S=3
RSS_CONNECTIONS=512
RSS_WARMUP_S=3
RSS_DURATION_S=10
RSS_ROUNDS=2
SERVER_CPUS=""
CLIENT_CPUS=""
OUTPUT_DIR=""
ALLOW_WARNINGS=0

usage() {
    cat <<'EOF'
Usage: benchmarks/compare-hotpath.sh [OPTIONS]

Build and benchmark Issue 11 baseline vs independent hotpath candidate refs on
the same machine with identical Release preset, client settings, and CPU pinning.

By default runs in ABBA interleaved mode (--interleave): odd rounds execute
A->B->C->D and even rounds execute D->C->B->A with a cooldown pause between
runs, canceling thermal throttling and time-order drift via same-round pairing.

Options:
  --preset=NAME            CMake build preset (default: release; e.g. gcc-release)
  --refs=SPEC              Comma-separated label=git_ref list. The first entry is
                           treated as the baseline.
                           (default: baseline=main,buffer-reuse=perf/issue11-response-buffer-reuse,
                                     to-chars=perf/issue11-response-to-chars,
                                     router-cursor=perf/issue11-router-path-cursor)
  --io-threads=N           Server Sub Loop threads (default: 1)
  --threads=N              wrk client threads (default: 2)
  --connections=N          wrk concurrent connections for throughput runs (default: 32)
  --path=PATH              Request path for wrk keepalive_ping.lua (default: /ping)
  --warmup=S               Warmup duration in seconds per sampling pass (default: 3)
  --duration=S             Formal wrk duration per round in seconds (default: 15)
  --rounds=N               Number of formal rounds per candidate; even number
                           recommended for symmetric ABBA interleaving (default: 4)
  --interleave             Enable symmetric ABBA interleaved rounds (default)
  --sequential             Run all rounds of each candidate back-to-back instead
  --cooldown=S             Sleep seconds between runs to reduce thermal drift (default: 3)
  --rss-connections=N      Extra high-concurrency connection count for steady-state
                           VmRSS comparison; set 0 to skip (default: 512)
  --rss-warmup=S           Warmup seconds for RSS run (default: 3)
  --rss-duration=S         Sampling seconds per round for RSS run (default: 10)
  --rss-rounds=N           Formal rounds for RSS run (default: 2)
  --server-cpus=LIST       Optional taskset -c CPU list for local server
  --client-cpus=LIST       Optional taskset -c CPU list for wrk clients
  --output-dir=DIR         Output directory
                           (default: benchmarks/results/issue11-compare-<UTC timestamp>)
  --allow-warnings         Pass --allow-warnings to run-benchmarks.sh (for VMs/containers;
                           omit on bare-metal Linux for strict preflight)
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

require_uint() {
    local name="$1"
    local val="$2"
    if [[ ! "${val}" =~ ^[0-9]+$ ]]; then
        echo "Error: ${name} must be a non-negative integer, got '${val}'" >&2
        exit 2
    fi
}

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --preset=*) PRESET="${1#*=}"; shift ;;
        --preset) require_opt_val "$1" "$#"; PRESET="$2"; shift 2 ;;
        --refs=*) REFS_SPEC="${1#*=}"; shift ;;
        --refs) require_opt_val "$1" "$#"; REFS_SPEC="$2"; shift 2 ;;
        --io-threads=*) IO_THREADS="${1#*=}"; shift ;;
        --io-threads) require_opt_val "$1" "$#"; IO_THREADS="$2"; shift 2 ;;
        --threads=*) THREADS="${1#*=}"; shift ;;
        --threads) require_opt_val "$1" "$#"; THREADS="$2"; shift 2 ;;
        --connections=*) CONNECTIONS="${1#*=}"; shift ;;
        --connections) require_opt_val "$1" "$#"; CONNECTIONS="$2"; shift 2 ;;
        --path=*) TEST_PATH="${1#*=}"; shift ;;
        --path) require_opt_val "$1" "$#"; TEST_PATH="$2"; shift 2 ;;
        --warmup=*) WARMUP_S="${1#*=}"; shift ;;
        --warmup) require_opt_val "$1" "$#"; WARMUP_S="$2"; shift 2 ;;
        --duration=*) DURATION_S="${1#*=}"; shift ;;
        --duration) require_opt_val "$1" "$#"; DURATION_S="$2"; shift 2 ;;
        --rounds=*) ROUNDS="${1#*=}"; shift ;;
        --rounds) require_opt_val "$1" "$#"; ROUNDS="$2"; shift 2 ;;
        --interleave) INTERLEAVE=1; shift ;;
        --sequential) INTERLEAVE=0; shift ;;
        --cooldown=*) COOLDOWN_S="${1#*=}"; shift ;;
        --cooldown) require_opt_val "$1" "$#"; COOLDOWN_S="$2"; shift 2 ;;
        --rss-connections=*) RSS_CONNECTIONS="${1#*=}"; shift ;;
        --rss-connections) require_opt_val "$1" "$#"; RSS_CONNECTIONS="$2"; shift 2 ;;
        --rss-warmup=*) RSS_WARMUP_S="${1#*=}"; shift ;;
        --rss-warmup) require_opt_val "$1" "$#"; RSS_WARMUP_S="$2"; shift 2 ;;
        --rss-duration=*) RSS_DURATION_S="${1#*=}"; shift ;;
        --rss-duration) require_opt_val "$1" "$#"; RSS_DURATION_S="$2"; shift 2 ;;
        --rss-rounds=*) RSS_ROUNDS="${1#*=}"; shift ;;
        --rss-rounds) require_opt_val "$1" "$#"; RSS_ROUNDS="$2"; shift 2 ;;
        --server-cpus=*) SERVER_CPUS="${1#*=}"; shift ;;
        --server-cpus) require_opt_val "$1" "$#"; SERVER_CPUS="$2"; shift 2 ;;
        --client-cpus=*) CLIENT_CPUS="${1#*=}"; shift ;;
        --client-cpus) require_opt_val "$1" "$#"; CLIENT_CPUS="$2"; shift 2 ;;
        --output-dir=*) OUTPUT_DIR="${1#*=}"; shift ;;
        --output-dir) require_opt_val "$1" "$#"; OUTPUT_DIR="$2"; shift 2 ;;
        --allow-warnings) ALLOW_WARNINGS=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) echo "Error: unknown argument '$1'" >&2; usage >&2; exit 2 ;;
    esac
done

require_uint "--io-threads" "${IO_THREADS}"
require_uint "--threads" "${THREADS}"
require_uint "--connections" "${CONNECTIONS}"
require_uint "--warmup" "${WARMUP_S}"
require_uint "--duration" "${DURATION_S}"
require_uint "--rounds" "${ROUNDS}"
require_uint "--cooldown" "${COOLDOWN_S}"
require_uint "--rss-connections" "${RSS_CONNECTIONS}"
require_uint "--rss-warmup" "${RSS_WARMUP_S}"
require_uint "--rss-duration" "${RSS_DURATION_S}"
require_uint "--rss-rounds" "${RSS_ROUNDS}"

if (( IO_THREADS < 1 || THREADS < 1 || CONNECTIONS < 1 || DURATION_S < 1 || ROUNDS < 1 )); then
    echo "Error: --io-threads, --threads, --connections, --duration, and --rounds must be >= 1." >&2
    exit 2
fi
if (( RSS_CONNECTIONS > 0 )) && (( RSS_DURATION_S < 1 || RSS_ROUNDS < 1 )); then
    echo "Error: --rss-duration and --rss-rounds must be >= 1 when --rss-connections > 0." >&2
    exit 2
fi
if [[ "${TEST_PATH}" != /* ]]; then
    echo "Error: --path must start with '/', got '${TEST_PATH}'" >&2
    exit 2
fi

for tool in git cmake python3 wrk; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "Error: required tool '${tool}' not found in PATH." >&2
        exit 2
    fi
done

LABELS=()
REFS=()
COMMITS=()
IFS=',' read -r -a RAW_ENTRIES <<< "${REFS_SPEC}"
for entry in "${RAW_ENTRIES[@]}"; do
    if [[ "${entry}" != *=* ]]; then
        echo "Error: invalid --refs entry '${entry}' (expected label=git_ref)." >&2
        exit 2
    fi
    label="${entry%%=*}"
    ref="${entry#*=}"
    if [[ ! "${label}" =~ ^[A-Za-z0-9._-]+$ ]]; then
        echo "Error: invalid label '${label}' in --refs." >&2
        exit 2
    fi
    if ! commit_sha="$(git -C "${REPO_ROOT}" rev-parse --verify "${ref}^{commit}" 2>&1)"; then
        echo "Error: git ref '${ref}' could not be resolved: ${commit_sha}" >&2
        exit 2
    fi
    LABELS+=("${label}")
    REFS+=("${ref}")
    COMMITS+=("${commit_sha}")
done

if (( ${#LABELS[@]} < 2 )); then
    echo "Error: --refs must contain at least 2 entries (baseline + at least one candidate)." >&2
    exit 2
fi

TIMESTAMP="$(date -u +%Y%m%dT%H%M%SZ)"
if [[ -z "${OUTPUT_DIR}" ]]; then
    OUTPUT_DIR="${REPO_ROOT}/benchmarks/results/issue11-compare-${TIMESTAMP}"
fi
mkdir -p "${OUTPUT_DIR}/bin" "${OUTPUT_DIR}/runs"

WORKTREE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/httpserver-issue11-XXXXXX")"
ACTIVE_WORKTREES=()

cleanup() {
    for wt in ${ACTIVE_WORKTREES[@]+"${ACTIVE_WORKTREES[@]}"}; do
        if [[ -d "${wt}" ]]; then
            git -C "${REPO_ROOT}" worktree remove --force "${wt}" >/dev/null 2>&1 || rm -rf "${wt}"
        fi
    done
    if [[ -d "${WORKTREE_ROOT}" ]]; then
        rm -rf "${WORKTREE_ROOT}"
    fi
    git -C "${REPO_ROOT}" worktree prune >/dev/null 2>&1 || true
}
trap cleanup EXIT

MANIFEST_FILE="${OUTPUT_DIR}/manifest.tsv"
printf 'label\tref\tcommit\n' > "${MANIFEST_FILE}"
for i in "${!LABELS[@]}"; do
    printf '%s\t%s\t%s\n' "${LABELS[$i]}" "${REFS[$i]}" "${COMMITS[$i]}" >> "${MANIFEST_FILE}"
done

MODE_NAME="sequential"
if (( INTERLEAVE == 1 )); then
    MODE_NAME="interleave-abba"
fi

{
    echo "TIMESTAMP_UTC=${TIMESTAMP}"
    echo "PRESET=${PRESET}"
    echo "MODE=${MODE_NAME}"
    echo "COOLDOWN_S=${COOLDOWN_S}"
    echo "IO_THREADS=${IO_THREADS}"
    echo "THREADS=${THREADS}"
    echo "CONNECTIONS=${CONNECTIONS}"
    echo "TEST_PATH=${TEST_PATH}"
    echo "WARMUP_S=${WARMUP_S}"
    echo "DURATION_S=${DURATION_S}"
    echo "ROUNDS=${ROUNDS}"
    echo "RSS_CONNECTIONS=${RSS_CONNECTIONS}"
    echo "RSS_WARMUP_S=${RSS_WARMUP_S}"
    echo "RSS_DURATION_S=${RSS_DURATION_S}"
    echo "RSS_ROUNDS=${RSS_ROUNDS}"
    echo "SERVER_CPUS=${SERVER_CPUS:-<default>}"
    echo "CLIENT_CPUS=${CLIENT_CPUS:-<default>}"
    echo "ALLOW_WARNINGS=${ALLOW_WARNINGS}"
    echo "KERNEL=$(uname -a 2>/dev/null || echo unknown)"
    echo "NPROC=$(nproc 2>/dev/null || echo unknown)"
    echo "ULIMIT_N=$(ulimit -n 2>/dev/null || echo unknown)"
} > "${OUTPUT_DIR}/compare_meta.env"

echo "=== [Phase 1/3] Building Release binaries in isolated worktrees ==="
for i in "${!LABELS[@]}"; do
    label="${LABELS[$i]}"
    ref="${REFS[$i]}"
    commit="${COMMITS[$i]}"
    wt_dir="${WORKTREE_ROOT}/${label}"
    build_log="${OUTPUT_DIR}/bin/build_${label}.log"

    echo "  Building '${label}' (${ref} @ ${commit:0:7}, preset=${PRESET}) ..."
    git -C "${REPO_ROOT}" worktree add --detach "${wt_dir}" "${commit}" > "${build_log}" 2>&1
    ACTIVE_WORKTREES+=("${wt_dir}")

    if ! (
        cd "${wt_dir}"
        CCACHE_BASEDIR="${wt_dir}" cmake --preset "${PRESET}"
        CCACHE_BASEDIR="${wt_dir}" cmake --build --preset "${PRESET}" --target httpserver_demo
    ) >> "${build_log}" 2>&1; then
        echo "Error: build failed for '${label}' (${ref}). Tail of ${build_log}:" >&2
        tail -n 40 "${build_log}" >&2
        exit 1
    fi

    built_bin="${wt_dir}/build/${PRESET}/examples/httpserver_demo"
    if [[ ! -x "${built_bin}" ]]; then
        echo "Error: expected binary not found at ${built_bin}" >&2
        exit 1
    fi
    cp "${built_bin}" "${OUTPUT_DIR}/bin/httpserver_demo.${label}"
    chmod +x "${OUTPUT_DIR}/bin/httpserver_demo.${label}"

    git -C "${REPO_ROOT}" worktree remove --force "${wt_dir}" >> "${build_log}" 2>&1 || rm -rf "${wt_dir}"
done
ACTIVE_WORKTREES=()
git -C "${REPO_ROOT}" worktree prune >/dev/null 2>&1 || true

COMMON_BENCH_ARGS=(
    "--scenario=1"
    "--sc1-io-threads=${IO_THREADS}"
    "--threads=${THREADS}"
)
if [[ -n "${SERVER_CPUS}" ]]; then
    COMMON_BENCH_ARGS+=("--server-cpus=${SERVER_CPUS}")
fi
if [[ -n "${CLIENT_CPUS}" ]]; then
    COMMON_BENCH_ARGS+=("--client-cpus=${CLIENT_CPUS}")
fi
if (( ALLOW_WARNINGS == 1 )); then
    COMMON_BENCH_ARGS+=("--allow-warnings")
fi

RUN_RSS=0
if (( RSS_CONNECTIONS > 0 )); then
    nofile_limit="$(ulimit -n 2>/dev/null || echo 0)"
    needed_fds=$(( RSS_CONNECTIONS * 3 + 128 ))
    if [[ "${nofile_limit}" == "unlimited" ]] || (( nofile_limit >= needed_fds )); then
        RUN_RSS=1
    else
        echo "WARN: ulimit -n (${nofile_limit}) < ${needed_fds}; skipping --rss-connections=${RSS_CONNECTIONS} pass." >&2
    fi
fi

cooldown_pause() {
    if (( COOLDOWN_S > 0 )); then
        echo "  [cooldown ${COOLDOWN_S}s ...]"
        sleep "${COOLDOWN_S}"
    fi
}

echo "=== [Phase 2/3] Running same-machine benchmark series (mode=${MODE_NAME}) ==="
if (( INTERLEAVE == 1 )); then
    num_labels="${#LABELS[@]}"
    for r in $(seq 1 "${ROUNDS}"); do
        order=()
        if (( r % 2 == 1 )); then
            for (( idx = 0; idx < num_labels; idx++ )); do
                order+=("${idx}")
            done
            dir_tag="forward"
        else
            for (( idx = num_labels - 1; idx >= 0; idx-- )); do
                order+=("${idx}")
            done
            dir_tag="reverse"
        fi
        echo "=== Interleaved Round ${r}/${ROUNDS} (${dir_tag}) ==="
        for idx in "${order[@]}"; do
            label="${LABELS[$idx]}"
            bin_path="${OUTPUT_DIR}/bin/httpserver_demo.${label}"
            tp_dir="${OUTPUT_DIR}/runs/${label}/throughput/round_${r}"

            echo "--- [Round ${r}/${ROUNDS} ${dir_tag}] ${label} (path=${TEST_PATH}, io=${IO_THREADS}, t=${THREADS}, c=${CONNECTIONS}, ${DURATION_S}s) ---"
            BENCH_PATH="${TEST_PATH}" "${SCRIPT_DIR}/run-benchmarks.sh" \
                "${COMMON_BENCH_ARGS[@]}" \
                "--binary=${bin_path}" \
                "--connections=${CONNECTIONS}" \
                "--warmup=${WARMUP_S}" \
                "--duration=${DURATION_S}" \
                "--rounds=1" \
                "--output-dir=${tp_dir}"
            cooldown_pause
        done
    done
else
    for i in "${!LABELS[@]}"; do
        label="${LABELS[$i]}"
        bin_path="${OUTPUT_DIR}/bin/httpserver_demo.${label}"
        tp_dir="${OUTPUT_DIR}/runs/${label}/throughput"

        echo "--- Throughput run: ${label} (path=${TEST_PATH}, io=${IO_THREADS}, t=${THREADS}, c=${CONNECTIONS}, ${DURATION_S}s x ${ROUNDS}) ---"
        BENCH_PATH="${TEST_PATH}" "${SCRIPT_DIR}/run-benchmarks.sh" \
            "${COMMON_BENCH_ARGS[@]}" \
            "--binary=${bin_path}" \
            "--connections=${CONNECTIONS}" \
            "--warmup=${WARMUP_S}" \
            "--duration=${DURATION_S}" \
            "--rounds=${ROUNDS}" \
            "--output-dir=${tp_dir}"
        cooldown_pause
    done
fi

if (( RUN_RSS == 1 )); then
    echo "=== Running high-concurrency VmRSS series (connections=${RSS_CONNECTIONS}) ==="
    for i in "${!LABELS[@]}"; do
        label="${LABELS[$i]}"
        bin_path="${OUTPUT_DIR}/bin/httpserver_demo.${label}"
        rss_dir="${OUTPUT_DIR}/runs/${label}/rss"
        echo "--- High-concurrency VmRSS run: ${label} (path=${TEST_PATH}, io=${IO_THREADS}, t=${THREADS}, c=${RSS_CONNECTIONS}, ${RSS_DURATION_S}s x ${RSS_ROUNDS}) ---"
        BENCH_PATH="${TEST_PATH}" "${SCRIPT_DIR}/run-benchmarks.sh" \
            "${COMMON_BENCH_ARGS[@]}" \
            "--binary=${bin_path}" \
            "--connections=${RSS_CONNECTIONS}" \
            "--warmup=${RSS_WARMUP_S}" \
            "--duration=${RSS_DURATION_S}" \
            "--rounds=${RSS_ROUNDS}" \
            "--output-dir=${rss_dir}"
        cooldown_pause
    done
fi

echo "=== [Phase 3/3] Generating Markdown comparison summary ==="
SUMMARY_FILE="${OUTPUT_DIR}/summary.md"
python3 - "${OUTPUT_DIR}" "${IO_THREADS}" "${ROUNDS}" "${INTERLEAVE}" "${RUN_RSS}" "${RSS_CONNECTIONS}" "${RSS_ROUNDS}" "${SUMMARY_FILE}" <<'PYEOF'
import math
import os
import re
import statistics
import sys

output_dir = sys.argv[1]
io_threads = int(sys.argv[2])
rounds = int(sys.argv[3])
interleave = int(sys.argv[4]) == 1
run_rss = int(sys.argv[5]) == 1
rss_conns = int(sys.argv[6])
rss_rounds = int(sys.argv[7])
summary_file = sys.argv[8]

def parse_kv(path):
    kv = {}
    if not os.path.exists(path):
        return kv
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if "=" in line and not line.startswith("#"):
                k, v = line.split("=", 1)
                kv[k] = v
    return kv

def parse_resources_file(res_path):
    rss_warmup = None
    rss_rounds_kb = []
    if os.path.exists(res_path):
        with open(res_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m_w = re.search(r"RSS_AFTER_WARMUP_KB=(\d+)", line)
                if m_w:
                    rss_warmup = int(m_w.group(1))
                m_r = re.search(r"ROUND_\d+_VMRSS_KB=(\d+)", line)
                if m_r:
                    rss_rounds_kb.append(int(m_r.group(1)))
    return rss_warmup, rss_rounds_kb

def summarize_samples(qps_list, p50_list, p99_list, p999_list, err_total, rss_warmup, rss_rounds_kb):
    med_qps = statistics.median(qps_list) if qps_list else math.nan
    spread_pct = (
        ((max(qps_list) - min(qps_list)) / med_qps * 100.0)
        if qps_list and med_qps > 0
        else math.nan
    )
    med_p50 = statistics.median(p50_list) if p50_list else math.nan
    med_p99 = statistics.median(p99_list) if p99_list else math.nan
    med_p999 = statistics.median(p999_list) if p999_list else math.nan
    peak_rss = max(rss_rounds_kb) if rss_rounds_kb else (rss_warmup if rss_warmup is not None else -1)
    last_rss = rss_rounds_kb[-1] if rss_rounds_kb else (rss_warmup if rss_warmup is not None else -1)
    return {
        "qps_list": qps_list,
        "med_qps": med_qps,
        "spread_pct": spread_pct,
        "med_p50": med_p50,
        "med_p99": med_p99,
        "med_p999": med_p999,
        "err_total": err_total,
        "rss_warmup": rss_warmup,
        "peak_rss": peak_rss,
        "last_rss": last_rss,
    }

def parse_sequential_series(case_dir, num_rounds):
    qps_list, p50_list, p99_list, p999_list = [], [], [], []
    err_total = 0
    for r in range(1, num_rounds + 1):
        kv = parse_kv(os.path.join(case_dir, f"raw_round_{r}.txt"))
        if "QPS" in kv:
            qps_list.append(float(kv["QPS"]))
        if "LATENCY_P50_US" in kv:
            p50_list.append(float(kv["LATENCY_P50_US"]))
        if "LATENCY_P99_US" in kv:
            p99_list.append(float(kv["LATENCY_P99_US"]))
        if "LATENCY_P999_US" in kv:
            p999_list.append(float(kv["LATENCY_P999_US"]))
        if "ERR_TOTAL" in kv:
            err_total += int(float(kv["ERR_TOTAL"]))
    rss_warmup, rss_rounds_kb = parse_resources_file(os.path.join(case_dir, "resources.txt"))
    return summarize_samples(qps_list, p50_list, p99_list, p999_list, err_total, rss_warmup, rss_rounds_kb)

def parse_interleaved_series(tp_root, io_n, num_rounds):
    qps_list, p50_list, p99_list, p999_list = [], [], [], []
    err_total = 0
    rss_warmup = None
    rss_rounds_kb = []
    for r in range(1, num_rounds + 1):
        case_dir = os.path.join(tp_root, f"round_{r}", f"scenario_1_keepalive_io{io_n}")
        kv = parse_kv(os.path.join(case_dir, "raw_round_1.txt"))
        if "QPS" in kv:
            qps_list.append(float(kv["QPS"]))
        if "LATENCY_P50_US" in kv:
            p50_list.append(float(kv["LATENCY_P50_US"]))
        if "LATENCY_P99_US" in kv:
            p99_list.append(float(kv["LATENCY_P99_US"]))
        if "LATENCY_P999_US" in kv:
            p999_list.append(float(kv["LATENCY_P999_US"]))
        if "ERR_TOTAL" in kv:
            err_total += int(float(kv["ERR_TOTAL"]))
        w_kb, r_kbs = parse_resources_file(os.path.join(case_dir, "resources.txt"))
        if rss_warmup is None and w_kb is not None:
            rss_warmup = w_kb
        rss_rounds_kb.extend(r_kbs)
    return summarize_samples(qps_list, p50_list, p99_list, p999_list, err_total, rss_warmup, rss_rounds_kb)

meta = parse_kv(os.path.join(output_dir, "compare_meta.env"))
entries = []
with open(os.path.join(output_dir, "manifest.tsv"), "r", encoding="utf-8") as f:
    next(f)
    for line in f:
        label, ref, commit = line.rstrip("\n").split("\t")
        entries.append((label, ref, commit))

base_label = entries[0][0]
if interleave:
    env0 = parse_kv(os.path.join(output_dir, "runs", base_label, "throughput", "round_1", "env.txt"))
else:
    env0 = parse_kv(os.path.join(output_dir, "runs", base_label, "throughput", "env.txt"))

tp_results = {}
for label, _, _ in entries:
    if interleave:
        tp_root = os.path.join(output_dir, "runs", label, "throughput")
        tp_results[label] = parse_interleaved_series(tp_root, io_threads, rounds)
    else:
        cdir = os.path.join(output_dir, "runs", label, "throughput", f"scenario_1_keepalive_io{io_threads}")
        tp_results[label] = parse_sequential_series(cdir, rounds)

base_tp = tp_results[base_label]
base_qps = base_tp["med_qps"]
base_spread = base_tp["spread_pct"] if not math.isnan(base_tp["spread_pct"]) else 0.0

lines = []
lines.append("# Issue 11 热路径同机对照压测汇总")
lines.append("")
lines.append("## 环境与参数")
lines.append("")
lines.append(f"- 时间（UTC）：`{meta.get('TIMESTAMP_UTC', 'unknown')}`")
lines.append(f"- Preset：`{meta.get('PRESET', 'unknown')}` | 模式：`{meta.get('MODE', 'unknown')}`（冷却 `{meta.get('COOLDOWN_S', '0')}s`）")
lines.append(f"- 内核：`{meta.get('KERNEL', 'unknown')}`")
lines.append(f"- 虚拟化标记：`VIRTUALIZED={env0.get('VIRTUALIZED', 'unknown')}` ({env0.get('VIRT_NOTE', 'none') or 'bare-metal'})")
lines.append(
    f"- 吞吐口径：`GET {meta.get('TEST_PATH', '/ping')}` | "
    f"`io-threads={meta.get('IO_THREADS')}` | `wrk -t{meta.get('THREADS')} -c{meta.get('CONNECTIONS')}` | "
    f"warmup `{meta.get('WARMUP_S')}s` + `{meta.get('DURATION_S')}s x {meta.get('ROUNDS')}`"
)
lines.append(f"- CPU 亲和性：`server={meta.get('SERVER_CPUS')}` / `client={meta.get('CLIENT_CPUS')}`")
lines.append("")
lines.append("## 1. 主吞吐与尾延迟对照")
lines.append("")

if interleave:
    lines.append("| 候选项 | Commit | 各轮 QPS | 中位数 QPS | 同轮配对 Δ% | 配对中位 Δ% | 胜率 | P50 (µs) | P99 (µs) | P999 (µs) | VmRSS 峰值 (KiB) | `ERR_TOTAL` | 判据 |")
    lines.append("| --- | --- | --- | ---: | --- | ---: | :---: | ---: | ---: | ---: | ---: | ---: | --- |")
    base_list = base_tp["qps_list"]
    for idx, (label, _, commit) in enumerate(entries):
        r = tp_results[label]
        qps_str = ", ".join(f"{x:,.2f}" for x in r["qps_list"]) if r["qps_list"] else "N/A"
        med_str = f"{r['med_qps']:,.2f}" if not math.isnan(r["med_qps"]) else "N/A"
        p50_str = f"{r['med_p50']:.1f}" if not math.isnan(r["med_p50"]) else "N/A"
        p99_str = f"{r['med_p99']:.1f}" if not math.isnan(r["med_p99"]) else "N/A"
        p999_str = f"{r['med_p999']:.1f}" if not math.isnan(r["med_p999"]) else "N/A"
        rss_str = str(r["peak_rss"]) if r["peak_rss"] >= 0 else "N/A"

        if idx == 0:
            paired_str = "—"
            med_paired_str = "0.00%"
            win_str = "—"
            verdict = f"基线（自身极差 {base_spread:.2f}%）"
        elif len(r["qps_list"]) == len(base_list) and len(base_list) > 0:
            paired = [
                (c - b) / b * 100.0 for c, b in zip(r["qps_list"], base_list) if b > 0
            ]
            paired_str = ", ".join(f"{d:+.2f}%" for d in paired)
            med_paired = statistics.median(paired)
            med_paired_str = f"{med_paired:+.2f}%"
            wins = sum(1 for d in paired if d > 0)
            win_str = f"{wins}/{len(paired)}"
            if r["err_total"] > 0:
                verdict = "有错误（不合入）"
            elif rounds < 2:
                verdict = "单轮采样（需 >=2 轮配对）"
            elif min(paired) > 0 and med_paired >= 1.0:
                verdict = "全轮正向且 >=1%（建议评估合入）"
            elif max(paired) < 0 and med_paired <= -1.0:
                verdict = "全轮低于基线（不合入）"
            elif med_paired > 0 and wins > len(paired) / 2:
                verdict = "弱正向/存在跨零波动（建议裸机复核）"
            else:
                verdict = "与基线无显著差异（波动内）"
        else:
            paired_str = "N/A"
            med_paired_str = "N/A"
            win_str = "N/A"
            verdict = "数据不完整"

        lines.append(
            f"| `{label}` | `{commit[:7]}` | {qps_str} | {med_str} | {paired_str} | {med_paired_str} | "
            f"{win_str} | {p50_str} | {p99_str} | {p999_str} | {rss_str} | {r['err_total']} | {verdict} |"
        )
else:
    lines.append("| 候选项 | Commit | 各轮 QPS | 中位数 QPS | 极差% | Δ vs 基线 | P50 (µs) | P99 (µs) | P999 (µs) | VmRSS 峰值 (KiB) | `ERR_TOTAL` | 判据 |")
    lines.append("| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |")
    for idx, (label, _, commit) in enumerate(entries):
        r = tp_results[label]
        qps_str = ", ".join(f"{x:,.2f}" for x in r["qps_list"]) if r["qps_list"] else "N/A"
        med_str = f"{r['med_qps']:,.2f}" if not math.isnan(r["med_qps"]) else "N/A"
        spr_str = f"{r['spread_pct']:.2f}%" if not math.isnan(r["spread_pct"]) else "N/A"
        p50_str = f"{r['med_p50']:.1f}" if not math.isnan(r["med_p50"]) else "N/A"
        p99_str = f"{r['med_p99']:.1f}" if not math.isnan(r["med_p99"]) else "N/A"
        p999_str = f"{r['med_p999']:.1f}" if not math.isnan(r["med_p999"]) else "N/A"
        rss_str = str(r["peak_rss"]) if r["peak_rss"] >= 0 else "N/A"
        if idx == 0:
            delta_str = "0.00%"
            verdict = "基线"
        elif not math.isnan(base_qps) and base_qps > 0 and not math.isnan(r["med_qps"]):
            delta = (r["med_qps"] - base_qps) / base_qps * 100.0
            delta_str = f"{delta:+.2f}%"
            if r["err_total"] > 0:
                verdict = "有错误（不合入）"
            elif rounds < 2:
                verdict = "单轮采样（需 >=3 轮判波动）"
            elif delta > base_spread:
                verdict = f"超过基线波动({base_spread:.2f}%)，建议评估合入"
            elif delta < -base_spread:
                verdict = "低于基线波动（不合入）"
            else:
                verdict = f"在基线波动(±{base_spread:.2f}%)内"
        else:
            delta_str = "N/A"
            verdict = "数据不完整"
        lines.append(
            f"| `{label}` | `{commit[:7]}` | {qps_str} | {med_str} | {spr_str} | {delta_str} | "
            f"{p50_str} | {p99_str} | {p999_str} | {rss_str} | {r['err_total']} | {verdict} |"
        )

if run_rss:
    rss_results = {}
    for label, _, _ in entries:
        cdir = os.path.join(output_dir, "runs", label, "rss", f"scenario_1_keepalive_io{io_threads}")
        rss_results[label] = parse_sequential_series(cdir, rss_rounds)
    base_last_rss = rss_results[base_label]["last_rss"]

    lines.append("")
    lines.append(f"## 2. 高并发驻留内存对照（`connections={rss_conns}`）")
    lines.append("")
    lines.append("| 候选项 | 预热后 RSS (KiB) | 末轮稳态 RSS (KiB) | Δ RSS vs 基线 (KiB) | 折合每连接 (KiB/conn) | 中位数 QPS | `ERR_TOTAL` |")
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
    for idx, (label, _, _) in enumerate(entries):
        r = rss_results[label]
        w_str = str(r["rss_warmup"]) if r["rss_warmup"] is not None else "N/A"
        l_str = str(r["last_rss"]) if r["last_rss"] >= 0 else "N/A"
        q_str = f"{r['med_qps']:,.2f}" if not math.isnan(r["med_qps"]) else "N/A"
        if idx == 0:
            dr_str = "0"
            per_conn_str = "0.00"
        elif base_last_rss >= 0 and r["last_rss"] >= 0:
            dr = r["last_rss"] - base_last_rss
            dr_str = f"{dr:+d}"
            per_conn_str = f"{(dr / float(rss_conns)):+.2f}"
        else:
            dr_str = "N/A"
            per_conn_str = "N/A"
        lines.append(
            f"| `{label}` | {w_str} | {l_str} | {dr_str} | {per_conn_str} | {q_str} | {r['err_total']} |"
        )

report = "\n".join(lines) + "\n"
with open(summary_file, "w", encoding="utf-8") as f:
    f.write(report)
print(report)
PYEOF

echo "Full comparison artifacts saved under: ${OUTPUT_DIR}"
echo "Markdown summary saved at: ${SUMMARY_FILE}"

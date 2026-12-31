#!/usr/bin/env bash
# Fast end-to-end smoke verification for benchmark and ops scripts.
# Runs on Linux (inside ./scripts/dev-container.sh or bare-metal Linux).
# Verifies CLI error handling and a 1s/1-round run of scenarios 1, 2, 5, 6.

set -euo pipefail

BINARY="./build/release/examples/httpserver_demo"
BINARY_EXPLICIT=0
BUILD_IF_MISSING=0
CALLER_PWD="$(pwd)"

usage() {
    cat <<'EOF'
Usage: scripts/smoke-benchmarks.sh [--binary=PATH] [--build] [--help]

Fast smoke regression for benchmarks/ and scripts/gen-dev-cert.sh:
  1. Verifies CLI arity guards and preflight --binary / --skip-binary exit codes
  2. Generates a temporary ECDSA P-256 dev cert
  3. Runs benchmarks/run-benchmarks.sh on scenarios 1,2,5,6 (1s warmup/duration, 1 round)
  4. Asserts summary.md and scenario artifacts are created, then cleans up temp files

Options:
  --binary=PATH   Path to Release httpserver_demo binary
                  (default: ./build/release/examples/httpserver_demo)
  --build         Configure and build Release httpserver_demo if --binary is missing
  --help, -h      Show this help message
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
        --binary=*) BINARY="${1#*=}"; BINARY_EXPLICIT=1; shift ;;
        --binary) require_opt_val "$1" "$#"; BINARY="$2"; BINARY_EXPLICIT=1; shift 2 ;;
        --build) BUILD_IF_MISSING=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *)
            echo "Error: unknown argument '$1'" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "Error: smoke-benchmarks.sh must run on Linux." >&2
    echo "Run: ./scripts/dev-container.sh ./scripts/smoke-benchmarks.sh --build" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
if [[ "${BINARY_EXPLICIT}" -eq 1 && "${BINARY}" != /* ]]; then
    BINARY="${CALLER_PWD}/${BINARY}"
fi
cd "${REPO_ROOT}"

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/httpserver-bench-smoke.XXXXXX")"
cleanup() {
    rm -rf "${TMP_ROOT}"
}
trap cleanup EXIT

expect_exit() {
    local expected="$1"
    local label="$2"
    shift 2
    local rc=0
    local out=""
    out="$("$@" 2>&1)" || rc=$?
    if [[ "${rc}" -ne "${expected}" ]]; then
        echo "FAIL: ${label} (expected exit ${expected}, got ${rc})" >&2
        if [[ -n "${out}" ]]; then
            echo "--- captured output ---" >&2
            printf '%s\n' "${out}" >&2
            echo "-----------------------" >&2
        fi
        exit 1
    fi
    echo "PASS: ${label} (exit=${rc})"
}

echo "=== [1/4] CLI negative & preflight flag checks ==="
expect_exit 2 "run-benchmarks.sh --binary missing value" \
    ./benchmarks/run-benchmarks.sh --binary
expect_exit 2 "slow_client_and_sigterm.sh --port missing value" \
    ./benchmarks/scripts/slow_client_and_sigterm.sh --port
expect_exit 2 "preflight.sh fails on missing binary" \
    ./benchmarks/preflight.sh --binary "${TMP_ROOT}/does_not_exist"
expect_exit 0 "preflight.sh --skip-binary skips missing binary" \
    ./benchmarks/preflight.sh --skip-binary --binary "${TMP_ROOT}/does_not_exist"

echo "=== [2/4] Locate or build Release binary ==="
if [[ ! -x "${BINARY}" ]]; then
    if [[ "${BUILD_IF_MISSING}" -eq 1 && "${BINARY_EXPLICIT}" -eq 0 ]]; then
        cmake --preset release
        cmake --build --preset release --target httpserver_demo
    elif [[ "${BUILD_IF_MISSING}" -eq 1 ]]; then
        echo "Error: custom --binary='${BINARY}' not found; --build only builds the default Release target." >&2
        exit 1
    else
        echo "Error: executable not found at '${BINARY}'. Pass --build or build Release first." >&2
        exit 1
    fi
fi

echo "=== [3/4] Generate temporary dev cert & run fast scenarios (1,2,5,6) ==="
CERT_DIR="${TMP_ROOT}/certs"
OUT_DIR="${TMP_ROOT}/results"
./scripts/gen-dev-cert.sh "${CERT_DIR}" --days=1 >/dev/null

./benchmarks/run-benchmarks.sh \
    --binary="${BINARY}" \
    --scenario=1,2,5,6 \
    --warmup=1 \
    --duration=1 \
    --rounds=1 \
    --threads=1 \
    --connections=4 \
    --io-threads=1 \
    --sc1-io-threads=1 \
    --worker-threads=1 \
    --allow-warnings \
    --tls-cert="${CERT_DIR}/cert.pem" \
    --tls-key="${CERT_DIR}/key.pem" \
    --output-dir="${OUT_DIR}"

echo "=== [4/4] Verify generated benchmark artifacts ==="
for required in \
    "${OUT_DIR}/summary.md" \
    "${OUT_DIR}/preflight.txt" \
    "${OUT_DIR}/scenario_1_keepalive_io1/metrics_delta.txt" \
    "${OUT_DIR}/scenario_2_https_tls1.2/metrics_delta.txt" \
    "${OUT_DIR}/scenario_2_https_tls1.3/metrics_delta.txt" \
    "${OUT_DIR}/scenario_5_session_mix/metrics_delta.txt" \
    "${OUT_DIR}/scenario_6_slow_client_sigterm/summary.txt"; do
    if [[ ! -s "${required}" ]]; then
        echo "FAIL: expected non-empty artifact '${required}'" >&2
        exit 1
    fi
done

if ! grep -q "closed-loop" "${OUT_DIR}/summary.md"; then
    echo "FAIL: summary.md missing closed-loop coordinated omission note" >&2
    exit 1
fi

echo "=== Benchmark smoke verification PASSED ==="

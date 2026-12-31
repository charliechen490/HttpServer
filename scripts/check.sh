#!/usr/bin/env bash
# Fast deterministic repository hygiene and shell guardrail check.
# Runs on macOS or Linux; pass --require-shellcheck in Linux containers / CI.

set -euo pipefail

REQUIRE_SHELLCHECK=0

usage() {
    cat <<'EOF'
Usage: scripts/check.sh [--require-shellcheck] [--help]

Enforces mechanical repository invariants:
  1. Kama-HTTPServer/ read-only reference directory is untouched
  2. Public headers (include/httpserver/**) do not leak OS, OpenSSL, or nlohmann headers
  3. Core library (src/**) avoids nlohmann/json, .detach(), and sendfile()
  4. CMakeLists.txt files use explicit source lists (no file(GLOB ...))
  5. Shell scripts pass bash -n and shellcheck

Options:
  --require-shellcheck   Fail if shellcheck is not installed (default: warn)
  --help, -h             Show this help message
EOF
}

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --require-shellcheck)
            REQUIRE_SHELLCHECK=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "Error: unknown argument '$1'" >&2
            usage >&2
            exit 2
            ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

FAILURES=0

fail() {
    echo "FAIL: $1" >&2
    FAILURES=$((FAILURES + 1))
}

pass() {
    echo "PASS: $1"
}

echo "=== [1/5] Reference repo read-only check ==="
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    kama_dirty="$(git status --porcelain -- Kama-HTTPServer/)"
    if [[ -n "${kama_dirty}" ]]; then
        echo "${kama_dirty}" >&2
        fail "Kama-HTTPServer/ must remain strictly read-only"
    else
        pass "Kama-HTTPServer/ is clean"
    fi
else
    echo "SKIP: not inside a git worktree"
fi

echo "=== [2/5] Public header hygiene (include/httpserver/**) ==="
header_pattern='^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"](sys/|openssl/|unistd\.h|fcntl\.h|poll\.h|signal\.h|pthread\.h|linux/|nlohmann/)'
header_hits="$(grep -rnE "${header_pattern}" include/httpserver || true)"
if [[ -n "${header_hits}" ]]; then
    echo "${header_hits}" >&2
    fail "forbidden OS/OpenSSL/nlohmann include in public headers"
else
    pass "public headers are clean"
fi

echo "=== [3/5] Core isolation & banned APIs (src/**) ==="
src_pattern='nlohmann|\.detach\(|(^|[^[:alnum:]_])sendfile[[:space:]]*\('
src_hits="$(grep -rnE "${src_pattern}" src || true)"
if [[ -n "${src_hits}" ]]; then
    echo "${src_hits}" >&2
    fail "forbidden nlohmann / .detach() / sendfile() usage in src/"
else
    pass "src/ isolation and banned-API check clean"
fi

echo "=== [4/5] Explicit CMake source lists (no file(GLOB)) ==="
cmake_hits=""
for cmake_file in CMakeLists.txt tests/CMakeLists.txt examples/CMakeLists.txt; do
    if [[ -f "${cmake_file}" ]]; then
        hits="$(awk -v f="${cmake_file}" '
            /^[[:space:]]*#/ { next }
            tolower($0) ~ /file[[:space:]]*\([[:space:]]*glob/ { printf "%s:%d:%s\n", f, NR, $0 }
        ' "${cmake_file}")"
        if [[ -n "${hits}" ]]; then
            cmake_hits="${cmake_hits}${hits}"$'\n'
        fi
    fi
done
if [[ -n "${cmake_hits}" ]]; then
    printf '%s' "${cmake_hits}" >&2
    fail "file(GLOB ...) is forbidden in CMakeLists.txt"
else
    pass "CMake source lists are explicit"
fi

echo "=== [5/5] Shell script syntax & shellcheck ==="
SHELL_SCRIPTS=()
while IFS= read -r script_path; do
    SHELL_SCRIPTS+=("${script_path}")
done < <(find scripts benchmarks -type f -name '*.sh' | LC_ALL=C sort)

if [[ "${#SHELL_SCRIPTS[@]}" -eq 0 ]]; then
    fail "no shell scripts found under scripts/ or benchmarks/"
else
    syntax_failed=0
    for s in "${SHELL_SCRIPTS[@]}"; do
        if ! bash -n "${s}"; then
            syntax_failed=1
        fi
    done
    if [[ "${syntax_failed}" -ne 0 ]]; then
        fail "bash -n syntax check failed"
    else
        pass "bash -n passed (${#SHELL_SCRIPTS[@]} scripts)"
    fi

    if command -v shellcheck >/dev/null 2>&1; then
        if shellcheck -S warning "${SHELL_SCRIPTS[@]}"; then
            pass "shellcheck passed (${#SHELL_SCRIPTS[@]} scripts)"
        else
            fail "shellcheck reported warnings/errors"
        fi
    elif [[ "${REQUIRE_SHELLCHECK}" -eq 1 ]]; then
        fail "shellcheck is required (--require-shellcheck) but not found in PATH"
    else
        echo "WARN: shellcheck not installed on host; run inside ./scripts/dev-container.sh ./scripts/check.sh --require-shellcheck"
    fi
fi

if [[ "${FAILURES}" -ne 0 ]]; then
    echo "=== Repo check FAILED (${FAILURES} check(s) failed) ===" >&2
    exit 1
fi

echo "=== Repo check PASSED ==="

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
  6. User documentation passes all 5 automated checks (examples, coverage, cross-links, links, redirects)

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

echo "=== [1/6] Reference repo read-only check ==="
kama_failed=0
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    kama_tracked="$(git ls-files -- Kama-HTTPServer/)"
    kama_status="$(git status --porcelain -- Kama-HTTPServer/)"
    if [[ -n "${kama_tracked}" || -n "${kama_status}" ]]; then
        [[ -n "${kama_tracked}" ]] && printf '%s\n' "${kama_tracked}" >&2
        [[ -n "${kama_status}" ]] && printf '%s\n' "${kama_status}" >&2
        fail "Kama-HTTPServer/ must never be tracked or modified in parent repo"
        kama_failed=1
    fi
fi
if [[ -e "Kama-HTTPServer/.git" ]]; then
    kama_nested="$(git -C Kama-HTTPServer status --porcelain)"
    if [[ -n "${kama_nested}" ]]; then
        printf '%s\n' "${kama_nested}" >&2
        fail "Kama-HTTPServer/ nested repository has local modifications"
        kama_failed=1
    fi
fi
if [[ "${kama_failed}" -eq 0 ]]; then
    pass "Kama-HTTPServer/ is clean"
fi

echo "=== [2/6] Public header hygiene (include/httpserver/**) ==="
header_pattern='^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"](sys/|openssl/|netinet/|arpa/|linux/|nlohmann/|unistd\.h|fcntl\.h|poll\.h|signal\.h|pthread\.h|netdb\.h|dirent\.h|sched\.h|dlfcn\.h|syscall\.h)'
header_rc=0
header_hits="$(grep -rnE "${header_pattern}" include/httpserver)" || header_rc=$?
if [[ "${header_rc}" -gt 1 ]]; then
    fail "public header hygiene grep failed (exit ${header_rc})"
elif [[ -n "${header_hits}" ]]; then
    echo "${header_hits}" >&2
    fail "forbidden OS/OpenSSL/nlohmann include in public headers"
else
    pass "public headers are clean"
fi

echo "=== [3/6] Core isolation & banned APIs (src/**) ==="
src_pattern='nlohmann|(\.|->)[[:space:]]*detach[[:space:]]*\(|(^|[^[:alnum:]_])sendfile[[:space:]]*\('
src_rc=0
src_hits="$(grep -rnE "${src_pattern}" src)" || src_rc=$?
if [[ "${src_rc}" -gt 1 ]]; then
    fail "core isolation grep failed (exit ${src_rc})"
elif [[ -n "${src_hits}" ]]; then
    echo "${src_hits}" >&2
    fail "forbidden nlohmann / .detach() / sendfile() usage in src/"
else
    pass "src/ isolation and banned-API check clean"
fi

echo "=== [4/6] Explicit CMake source lists (no file(GLOB)) ==="
CMAKE_FILES=()
while IFS= read -r cmake_path; do
    CMAKE_FILES+=("${cmake_path}")
done < <(
    find . \
        \( -path './.git' -o -path './build' -o -path './Kama-HTTPServer' -o -path './.scratch' -o -path './.dev-certs' \) -prune \
        -o -type f \( -name 'CMakeLists.txt' -o -name '*.cmake' \) -print \
    | sed 's|^\./||' | LC_ALL=C sort
)

if [[ "${#CMAKE_FILES[@]}" -eq 0 ]]; then
    fail "no CMakeLists.txt or *.cmake files found"
else
    cmake_hits=""
    for cmake_file in "${CMAKE_FILES[@]}"; do
        hits="$(awk -v f="${cmake_file}" '
            /^[[:space:]]*#/ { next }
            tolower($0) ~ /file[[:space:]]*\([[:space:]]*glob/ { printf "%s:%d:%s\n", f, NR, $0 }
        ' "${cmake_file}")"
        if [[ -n "${hits}" ]]; then
            cmake_hits="${cmake_hits}${hits}"$'\n'
        fi
    done
    if [[ -n "${cmake_hits}" ]]; then
        printf '%s' "${cmake_hits}" >&2
        fail "file(GLOB ...) is forbidden in CMake files"
    else
        pass "CMake source lists are explicit (${#CMAKE_FILES[@]} files)"
    fi
fi

echo "=== [5/6] Shell script syntax & shellcheck ==="
SHELL_SCRIPTS=()
while IFS= read -r script_path; do
    SHELL_SCRIPTS+=("${script_path}")
done < <(find scripts benchmarks -type f \( -name '*.sh' -o -path 'scripts/githooks/*' \) | LC_ALL=C sort)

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

echo "=== [6/6] User documentation verification (scripts/check-docs.py) ==="
if command -v python3 >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
    if python3 scripts/check-docs.py; then
        pass "documentation checks passed"
    else
        fail "documentation checks failed (scripts/check-docs.py)"
    fi
else
    fail "python3 and clang++ are required for scripts/check-docs.py"
fi

if [[ "${FAILURES}" -ne 0 ]]; then
    echo "=== Repo check FAILED (${FAILURES} check(s) failed) ===" >&2
    exit 1
fi

echo "=== Repo check PASSED ==="

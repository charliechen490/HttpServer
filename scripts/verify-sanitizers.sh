#!/usr/bin/env bash
# Serial ASan+UBSan+LSan and TSan verification gate.
# Must be run inside Linux (or via ./scripts/dev-container.sh ./scripts/verify-sanitizers.sh).

set -euo pipefail

usage() {
    cat <<'EOF'
Usage: scripts/verify-sanitizers.sh [--repeat=N] [--help]

Serially configures, builds (-Werror), and runs CTest for:
  1. asan-ubsan (with ASAN_OPTIONS detect_leaks=1 and UBSAN_OPTIONS print_stacktrace=1)
  2. tsan       (with TSAN_OPTIONS halt_on_error=1 and probed setarch -R wrapper)

Options:
  --repeat=N   Number of isolated-process repetitions for integration tests (default: 5)
  --help       Show this help message
EOF
}

REPEAT=5
while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --repeat=*)
            REPEAT="${1#*=}"
            if [[ ! "${REPEAT}" =~ ^[1-9][0-9]*$ ]]; then
                echo "Error: --repeat expects a positive integer, got '${REPEAT}'." >&2
                exit 2
            fi
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            echo "Error: unknown argument '$1'." >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [[ "$(uname -s)" != "Linux" ]]; then
    echo "Error: verify-sanitizers.sh must run on Linux." >&2
    echo "Run: ./scripts/dev-container.sh ./scripts/verify-sanitizers.sh" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

# Never add abort_on_error=1 to ASAN_OPTIONS (SIGABRT skips LSan exit leak reporting).
# Zero project-code suppressions.
ASAN_OPTS="detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1:halt_on_error=1"
UBSAN_OPTS="print_stacktrace=1:halt_on_error=1"
TSAN_OPTS="halt_on_error=1:second_deadlock_stack=1"

echo "=== [1/2] ASan + UBSan + LSan (asan-ubsan) ==="
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan

ASAN_OPTIONS="${ASAN_OPTS}" UBSAN_OPTIONS="${UBSAN_OPTS}" \
    ctest --preset asan-ubsan --progress --output-on-failure

ASAN_OPTIONS="${ASAN_OPTS}" UBSAN_OPTIONS="${UBSAN_OPTS}" \
    ctest --preset asan-ubsan -L integration --repeat until-fail:"${REPEAT}" --progress --output-on-failure

echo "=== [2/2] ThreadSanitizer (tsan) ==="
cmake --preset tsan
cmake --build --preset tsan

ARCH="$(uname -m)"
TSAN_RUNNER=()
if command -v setarch >/dev/null 2>&1 && setarch "${ARCH}" -R true 2>/dev/null; then
    echo "Using personality wrapper: setarch ${ARCH} -R"
    TSAN_RUNNER=(setarch "${ARCH}" -R)
else
    echo "Warning: 'setarch ${ARCH} -R' is unavailable or restricted in this environment; running TSan directly." >&2
fi

TSAN_OPTIONS="${TSAN_OPTS}" \
    ${TSAN_RUNNER[@]+"${TSAN_RUNNER[@]}"} ctest --preset tsan --progress --output-on-failure

TSAN_OPTIONS="${TSAN_OPTS}" \
    ${TSAN_RUNNER[@]+"${TSAN_RUNNER[@]}"} ctest --preset tsan -L integration --repeat until-fail:"${REPEAT}" --progress --output-on-failure

echo "=== Sanitizer verification PASSED (repeat=${REPEAT}) ==="

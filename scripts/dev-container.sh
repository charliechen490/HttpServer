#!/usr/bin/env bash
# Standardized Linux dev container launcher for daily development, GoogleTest,
# and ASan/UBSan/TSan verification.
#
# NOTE: Never treat wrk throughput or latency numbers measured inside a macOS
# Docker VM as official performance baselines; run formal benchmarks on bare-metal Linux.

set -euo pipefail

export DOCKER_CLI_HINTS=false

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
IMAGE_NAME="${HTTPSERVER_DEV_IMAGE:-httpserver-dev:ubuntu24.04}"
DOCKERFILE="${REPO_ROOT}/docker/Dockerfile"

if ! docker info >/dev/null 2>&1; then
    echo "Error: Docker daemon is not reachable. Please start Docker Desktop and retry." >&2
    exit 1
fi

build_image() {
    echo "Building dev container image: ${IMAGE_NAME}"
    docker build -t "${IMAGE_NAME}" -f "${DOCKERFILE}" "${REPO_ROOT}"
}

FORCE_BUILD=0
if [[ "${1:-}" == "--build" ]]; then
    FORCE_BUILD=1
    shift
fi

if [[ "${FORCE_BUILD}" -eq 1 ]]; then
    build_image
    if [[ "$#" -eq 0 ]]; then
        exit 0
    fi
elif ! docker image inspect "${IMAGE_NAME}" >/dev/null 2>&1; then
    build_image
fi

DOCKER_TTY_ARGS=(-i)
if [[ -t 0 && -t 1 ]]; then
    DOCKER_TTY_ARGS=(-it)
fi

if [[ "$#" -eq 0 ]]; then
    CMD=(/bin/bash)
else
    CMD=("$@")
fi

CCACHE_ARGS=()
if [[ "${HTTPSERVER_NO_CCACHE:-0}" != "1" ]]; then
    CCACHE_VOLUME="${HTTPSERVER_CCACHE_VOLUME:-httpserver-ccache}"
    CCACHE_ARGS=(
        -v "${CCACHE_VOLUME}:/root/.cache/ccache"
        -e "CCACHE_DIR=/root/.cache/ccache"
    )
else
    CCACHE_ARGS=(-e "CCACHE_DISABLE=1")
fi

exec docker run --rm \
    "${DOCKER_TTY_ARGS[@]}" \
    --cap-add=SYS_PTRACE \
    --security-opt seccomp=unconfined \
    --ulimit nofile=65536:65536 \
    -v "${REPO_ROOT}:/workspace" \
    "${CCACHE_ARGS[@]+"${CCACHE_ARGS[@]}"}" \
    -w /workspace \
    "${IMAGE_NAME}" \
    "${CMD[@]}"

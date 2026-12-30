#!/usr/bin/env bash
# Standardized Linux dev container launcher for daily development, GoogleTest,
# and ASan/UBSan/TSan verification.
#
# NOTE: Never treat wrk throughput or latency numbers measured inside a macOS
# Docker VM as official performance baselines; run formal benchmarks on bare-metal Linux.

set -euo pipefail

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

DOCKER_TTY_ARGS=()
if [[ "$#" -eq 0 ]]; then
    if [[ -t 0 && -t 1 ]]; then
        DOCKER_TTY_ARGS=(-it)
    else
        DOCKER_TTY_ARGS=(-i)
    fi
    CMD=(/bin/bash)
else
    if [[ -t 0 && -t 1 ]]; then
        DOCKER_TTY_ARGS=(-it)
    else
        DOCKER_TTY_ARGS=(-i)
    fi
    CMD=("$@")
fi

exec docker run --rm \
    "${DOCKER_TTY_ARGS[@]}" \
    --cap-add=SYS_PTRACE \
    --security-opt seccomp=unconfined \
    --ulimit nofile=65536:65536 \
    -v "${REPO_ROOT}:/workspace" \
    -w /workspace \
    "${IMAGE_NAME}" \
    "${CMD[@]}"

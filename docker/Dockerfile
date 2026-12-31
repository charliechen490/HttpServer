FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        git \
        clang \
        lld \
        llvm \
        libclang-rt-dev \
        g++ \
        cmake \
        ninja-build \
        pkg-config \
        libssl-dev \
        openssl \
        nlohmann-json3-dev \
        gdb \
        curl \
        wrk \
    && rm -rf /var/lib/apt/lists/*

RUN apt-get update && apt-get install -y --no-install-recommends \
        ccache \
        python3 \
        shellcheck \
    && rm -rf /var/lib/apt/lists/*

# Pre-cache locked GoogleTest source so container configures offline while still
# compiling GoogleTest from source under the active build preset / sanitizer flags.
ARG GTEST_TAG=v1.15.2
RUN mkdir -p /opt/third_party \
    && git clone --depth 1 --branch "${GTEST_TAG}" https://github.com/google/googletest.git /opt/third_party/googletest \
    && rm -rf /opt/third_party/googletest/.git

# Build-time toolchain verification: ensure unsuffixed clang++ and llvm-symbolizer
# are directly available in PATH along with every required dev/debug/bench tool.
RUN set -eux; \
    command -v clang++; clang++ --version; \
    command -v llvm-symbolizer; llvm-symbolizer --version; \
    command -v ld.lld; ld.lld --version; \
    command -v g++; g++ --version; \
    command -v cmake; cmake --version; \
    command -v ninja; ninja --version; \
    command -v pkg-config; pkg-config --version; \
    command -v openssl; openssl version; \
    command -v gdb; gdb --version | head -n 1; \
    command -v curl; curl --version | head -n 1; \
    command -v wrk; \
    command -v ccache; ccache --version | head -n 1; \
    command -v python3; python3 --version; \
    command -v shellcheck; shellcheck --version | head -n 2; \
    test -f /opt/third_party/googletest/CMakeLists.txt; \
    printf 'int main(){return 0;}\n' | clang++ -x c++ - -fuse-ld=lld -fsanitize=address,undefined -o /tmp/probe_asan && rm -f /tmp/probe_asan; \
    printf 'int main(){return 0;}\n' | clang++ -x c++ - -fuse-ld=lld -fsanitize=thread -o /tmp/probe_tsan && rm -f /tmp/probe_tsan

ENV FETCHCONTENT_SOURCE_DIR_GOOGLETEST=/opt/third_party/googletest

WORKDIR /workspace
CMD ["/bin/bash"]

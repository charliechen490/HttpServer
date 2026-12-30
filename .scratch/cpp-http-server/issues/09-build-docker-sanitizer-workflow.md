# CMake 构建组织、Linux 开发 Docker 环境与 Sanitizer 自动化护栏

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 03, 04, 05, 06, 07, 08
Blocking-Links: [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md), [用户态 Buffer 设计与明文 TCP / TLS 统一传输层抽象](./04-buffer-and-unified-transport-layer.md), [HTTP/1.1 增量解析状态机、报文零拷贝边界与协议安全防御](./05-http11-parser-and-message-model.md), [只读无锁路由树与无异常洋葱中间件链设计](./06-router-and-middleware-execution-model.md), [高并发线程安全 Session 管理与安全 Cookie 机制](./07-thread-safe-session-management.md), [高并发日志架构与运行期可观测性设计](./08-logging-and-runtime-observability.md)

## Question

全部核心模块（Reactor、Buffer/Transport/TLS、HTTP/1.1 解析、Router/Middleware、Session、AsyncLogger/Metrics）接口与并发契约已全部敲定，现结合 `docs/reference/kama-pitfalls.md` 第 7 节敲定工程化构建与 Linux 实验工作流：

1. **目录布局与 CMake Target 分层**：仓库根目录 `include/`、`src/`、`tests/`、`examples/`、`benchmarks/` 的子目录结构与命名空间如何规划？CMake target（核心静态库、单测二进制、示例服务）如何拆分并采用显式源文件列表（杜绝 `file(GLOB_RECURSE)` 与硬编码 Linux 头文件路径），以及 GoogleTest 与示例层可选 `nlohmann/json` 的引入策略是什么？
2. **本地 Linux 开发 `Dockerfile` 与 Sanitizer 构建矩阵**：仓库配套 `Dockerfile` 的基础发行版、编译器（GCC / Clang）、工具链（CMake、Ninja、OpenSSL 3、`gdb`、压测工具）及容器启动约定（`--cap-add=SYS_PTRACE --security-opt seccomp=unconfined --ulimit nofile=65536:65536`）如何标准化？如何通过 `CMakePresets.json` / CMake 选项与脚本统一管理 `Debug`、`Release`、`ASan+UBSan`、`TSan` 四套构建变体？
3. **真实 Linux 服务器部署与环境核查约定**：租用真实 Linux 服务器执行最终高并发极限压测前，需要固化哪些轻量部署与环境预检脚本（如 `ulimit -n`、`somaxconn`、OpenSSL 3 版本与 Release 编译参数一致性核查）？

## Answer

经首轮深度收敛与实操细节核查，工程化构建、Linux 开发 Docker 环境与 Sanitizer 自动化护栏契约如下（本票据不新增 `GLOSSARY.md` 条目与 ADR）：

1. **目录布局、命名空间与单核心库 CMake 组织**：
   - **分层目录与头文件隔离**：根目录划分为 `include/httpserver/`（对外头文件，下设 `net/`、`transport/`、`http/`、`router/`、`middleware/`、`session/`、`log/`）、`src/`（镜像子目录；Linux 专属的 `EpollPoller` / `SocketOps` 及 OpenSSL 细节私有头留在 `src/` 内部，对外头零泄露）、`tests/`（`unit/` + `integration/`）、`examples/`、`benchmarks/`、`docker/`、`scripts/`。
   - **命名空间**：统一使用扁平顶层命名空间 `httpserver`，内部实现细节归入 `httpserver::detail`。
   - **Target 与编译基线**：全局强制 `CMAKE_CXX_STANDARD 17`、`CMAKE_CXX_STANDARD_REQUIRED ON`、`CMAKE_CXX_EXTENSIONS OFF`、`CMAKE_EXPORT_COMPILE_COMMANDS ON`；产出单一核心静态库 `httpserver_core`（alias `httpserver::core`），按模块变量显式列出源文件（严禁 `file(GLOB_RECURSE)` 与硬编码 `/usr/include/...`）；以 `PRIVATE` 链接 `OpenSSL::SSL`、`OpenSSL::Crypto`、`Threads::Threads`（借助静态库 `$<LINK_ONLY:...>` 传递链接同时阻止 OpenSSL/系统头文件泄露到下游对外接口）；测试与示例通过 `HTTPSERVER_BUILD_TESTS` / `HTTPSERVER_BUILD_EXAMPLES` 开关隔离。

2. **第三方依赖引入策略与 `SYSTEM` 警告隔离**：
   - **OpenSSL 3**：通过系统包（`libssl-dev`）+ `find_package(OpenSSL 3.0 REQUIRED)` 引入。
   - **GoogleTest**：始终从源码随当前构建预设同编（保障自动继承 `ASan+UBSan` / `TSan` 插桩，不链接未插桩的预编译 `libgtest.a`）；CMake 中 `FetchContent` 锁定固定版本 tag，配置前设置 `set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)`；`Dockerfile` 预拉源码缓存至 `/opt/third_party/googletest` 并通过 `FETCHCONTENT_SOURCE_DIR_GOOGLETEST` 实现容器内离线秒级配置，裸 Linux 无缓存时自动回退在线拉取。
   - **`nlohmann/json`**：严格限定在 `examples/` 目标（核心库 `httpserver_core` 零依赖），优先 `find_package(nlohmann_json)`（容器预装 `nlohmann-json3-dev`），缺失时由 `FetchContent` 锁定版本兜底。
   - **第三方警告隔离**：GoogleTest、OpenSSL 与 `nlohmann/json` 头文件统一按 `SYSTEM` 引入，避免第三方宏/头文件触发 `-Wconversion` 或 `-Werror`。

3. **本地 Linux 开发 `Dockerfile` 与容器运行规范**：
   - **基础镜像与工具链**：`docker/Dockerfile` 基于 `ubuntu:24.04`（Apple Silicon 宿主机直接原生 `linux/arm64` 运行，与主流 Linux 云服务器对齐）；安装 `clang`、`lld`、`llvm` 元包（Ubuntu 24.04 默认指向 LLVM/Clang 18）并在镜像构建期验证无后缀 `clang++` 与 `llvm-symbolizer` 均在 `PATH` 中直接可用（确保 Sanitizer 堆栈解析到源码行号）；同时安装 `g++`（GCC 13 备用校验）、`cmake`、`ninja-build`、`pkg-config`、`libssl-dev`、`nlohmann-json3-dev`、`gdb`、`openssl` CLI、`curl`、`wrk`。
   - **标准化启动与边界声明**：提供 `scripts/dev-container.sh` 统一注入 `--cap-add=SYS_PTRACE --security-opt seccomp=unconfined --ulimit nofile=65536:65536`，挂载仓库至 `/workspace` 并将构建产物隔离至 `build/<preset>`；容器严格限定用于日常开发、功能验证与 Sanitizer 测试，**绝不将 macOS Docker 内的 `wrk` 吞吐/延迟数据作为正式压测基线**。

4. **`CMakePresets.json` 构建矩阵与 Sanitizer 自动化护栏**：
   - **预设矩阵（Ninja + Clang，另预留 `gcc-release`）**：
     - `debug`：`-O0 -g3`，`HTTPSERVER_WARNINGS_AS_ERRORS=OFF`（开发期顺滑迭代 + `gdb` 调试）；
     - `release`：`-O3 -DNDEBUG -g`（保留符号供真实 Linux `perf` 火焰图剖析，不默认加 `-march=native`），`HTTPSERVER_WARNINGS_AS_ERRORS=OFF`；
     - `asan-ubsan`：`-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all`，`HTTPSERVER_WARNINGS_AS_ERRORS=ON`；
     - `tsan`：`-O1 -g -fno-omit-frame-pointer -fsanitize=thread`，`HTTPSERVER_WARNINGS_AS_ERRORS=ON`。
   - **警告与零静默抑制护栏**：仅对自有 target 开启 `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wnon-virtual-dtor`；提供 `scripts/verify-sanitizers.sh` 串行构建并运行 `asan-ubsan` 与 `tsan` 全量 CTest：
     - `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1:halt_on_error=1`（**不加 `abort_on_error=1`**，避免 `SIGABRT` 跳过 LSan 退出泄漏收尾报告）；
     - `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`；
     - `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`；
     - TSan 阶段先探测 `setarch "$(uname -m)" -R true 2>/dev/null`，可用时包裹执行以防新内核高 ASLR 映射冲突，若受容器/内核权限限制则提示并回退直接运行；
     - 严禁对框架自有代码添加任何 Sanitizer suppression（外部库误报仅在具备复现证据时按单条精确规则豁免）。

5. **真实 Linux 裸机部署、构建元信息自证与只读环境预检**：
   - **裸机原生压测部署**：在租用的真实 Linux 宿主机原生执行 `release` 预设（可设 `-DHTTPSERVER_BUILD_TESTS=OFF`）编译运行，不套 Docker 容器以消除虚拟网络与 cgroup 干扰。
   - **构建模式自证**：通过 CMake 注入编译期构建元信息，在服务端启动日志与 `--version` 输出中直接打印构建模式（如 `Build: Release | Clang 18 | Sanitizers: none`）。
   - **只读预检脚本 `scripts/linux-preflight.sh`**：仅核查并输出状态与精确修复命令，**绝不静默修改宿主机内核参数**；核查项包含内核/CPU/内存、`ulimit -n`（`>= 65536`）与 `/proc/sys/fs/file-max`、TCP 参数（`net.core.somaxconn >= 4096`、`tcp_max_syn_backlog`、`ip_local_port_range`、`tcp_tw_reuse`）、`/proc/sys/kernel/perf_event_paranoid`（便于直接采集 `perf` 火焰图）、OpenSSL `>= 3.0` 与编译/压测工具链，以及待测二进制防呆检查（结合 `--version` 输出与 `nm` / `readelf -Ws` / `ldd` 确认不含 `__asan_init` / `__tsan_init` / `__ubsan_` 符号）。

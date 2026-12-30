# 11: Linux 开发容器、CMake 构建预设与 Sanitizer 最小闭环

**What to build:** 搭建完整的 Linux C++17 构建、开发容器与 Sanitizer 自动化验证底座，使后续每个切片都能在可复现的 Ubuntu 24.04 环境中以显式源文件列表完成编译，并在 ASan+UBSan 与 TSan 下执行分层冒烟验证。

**Blocked by:** None (can start immediately)

**Status:** ready-for-agent

- [ ] Ubuntu 24.04 Linux 开发容器预装 Clang/LLD/LLVM（构建期验证无后缀 `clang++` 与 `llvm-symbolizer` 在 `PATH` 中直接可用）、备用 GCC 13、CMake、Ninja、OpenSSL 3 开发包、预缓存锁定版本的 GoogleTest 源码、示例用 JSON 库、`gdb`、`curl` 与 `wrk`，并配备标准化启动包装自动注入 `SYS_PTRACE`、`seccomp=unconfined` 与 `nofile=65536`。
- [ ] CMake C++17 配置禁用编译器私有扩展并导出编译数据库，产出单一核心静态库 `httpserver_core`（附别名 `httpserver::core`），采用扁平 `httpserver` 命名空间（内部实现归入 `httpserver::detail`）与显式模块源文件列表（无通配递归扫描、无硬编码系统头路径），以 `PRIVATE` 方式链接 OpenSSL 3（版本 `>= 3.0`）与线程库，核心库零 `nlohmann/json` 依赖且所有第三方头文件按 `SYSTEM` 引入。
- [ ] 四套 Ninja+Clang 构建预设（`debug` `-O0 -g3` 关闭 `-Werror`、`release` `-O3 -DNDEBUG -g` 不默认启用 `-march=native`、`asan-ubsan` 与 `tsan` `-O1 -g -fno-omit-frame-pointer` 开启 `-Werror`）以及备用 `gcc-release` 预设均能干净配置并构建，自有目标开启 `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wnon-virtual-dtor`。
- [ ] GoogleTest 始终随当前构建预设从源码编译（自动继承 Sanitizer 插桩、禁用安装目标，容器内优先复用离线缓存，无缓存时回退在线拉取），并通过 `gtest_discover_tests()` 划分 `unit` 与 `integration` 两个 CTest 标签。
- [ ] 编译期注入构建元信息（构建模式、编译器、Sanitizer 状态），支持通过 `--version` 输出自证。
- [ ] 自动化 Sanitizer 验证脚本串行构建并运行 `asan-ubsan`（`ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1:halt_on_error=1`，严禁 `abort_on_error=1`；`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`）与 `tsan`（`TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`，探测可用时以 `setarch -R` 包裹执行，受限则提示并回退直跑），零自有代码抑制规则，在最小冒烟 `unit` 与 `integration` 测试上全绿通过。

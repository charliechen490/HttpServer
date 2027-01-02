# 全局导航索引（INDEX）

本文件列出自研 C++17 HTTP/HTTPS 服务框架的文档地图与模块路径；具体实现细节直接查阅对应源码。

## 1. 文档地图（均相对于仓库根目录）

- `README.md`：项目总入口，链接至快速开始（`docs/quick-start/`）、概念学习（`docs/learn/`）、任务指南（`docs/guides/`）与完整公开 API/CLI 参考（`docs/api/`）。
- `docs/urls.txt` / `docs/redirects.json`：已发布用户文档的 URL/锚点清单与重定向表（由 `scripts/check-docs.py` 校验）。
- `AGENTS.md`：全局约束、常用构建/检查命令与一级导航。
- `GLOSSARY.md`：核心领域术语表（`Main Loop`、`Sub Loop`、`Connection`、`Transport`、`ConnId`、`Worker Pool`、`Offload Quota`、`Drain Window`、`Session`）。
- `CODING_STANDARDS.md`：代码评审判断规范（供 `/code-review` 消费）。
- `docs/adr/0001-connid-lookup-and-loop-confined-connection-ownership.md`：ADR-0001（`ConnId` 查表与归属 I/O 线程独占所有权）。
- `docs/adr/0002-hybrid-io-worker-offload-and-nonblocking-three-phase-shutdown.md`：ADR-0002（混合 I/O / 有界卸载与三阶段非阻塞停机）。
- `docs/adr/0003-socket-free-transport-and-memory-bio-tls.md`：ADR-0003（无 socket `Transport` 策略与 Memory BIO TLS 分层）。
- `docs/agents/`：本地任务追踪、triage 标签与领域文档约定（`issue-tracker.md`、`triage-labels.md`、`domain.md`）。

## 2. 自研核心模块

| 模块 | 职责 | 公开头 / 源码 | 测试入口 |
| --- | --- | --- | --- |
| `common` | 内部共享 `errno` 格式化（统一 GNU/XSI `strerror_r`）与错误输出辅助（不暴露公开头） | `src/common/error_utils.h` | `tests/unit/async_logger_test.cpp`、`static_file_handler_test.cpp` |
| `net` | 多 Sub Loop Reactor、`EpollPoller`、`Buffer`、`Connection`、`ConnectionHost`、`WorkerPool`、`SignalBridge`、`Server` | `include/httpserver/net/`、`src/net/` | `tests/unit/buffer_test.cpp`、`connection_test.cpp`、`event_loop_wakeup_test.cpp`、`socket_ops_test.cpp`、`fake_connection_host.h`、`worker_pool_test.cpp`、`signal_bridge_test.cpp`、`tests/integration/*reactor*`、`*worker_pool*`、`*graceful_shutdown*` |
| `transport` | 无 socket `Transport` / `TransportStep` 策略、`PlainTransport`、OpenSSL 3 `TlsContext` / Memory BIO `TlsTransport` | `include/httpserver/transport/`、`src/transport/` | `tests/unit/plain_transport_test.cpp`、`tls_transport_test.cpp`、`tests/integration/https_tls_test.cpp`、`tests/tls_test_helpers.h` |
| `http` | `HeaderMap`、`HttpRequest`/`HttpResponse`、增量 `HttpParser`、`url_codec`、`RequestContext`、`StaticFileHandler` | `include/httpserver/http/`、`src/http/`（静态路径段解码见 `url_codec_internal.h`） | `tests/unit/http_*`、`static_file_handler_test.cpp`、`tests/integration/static_file_integration_test.cpp` |
| `router` | 运行期冻结 Segment Trie 路由树与 `405`/`HEAD`/`OPTIONS *` 分发 | `include/httpserver/router/`、`src/router/` | `tests/unit/router_test.cpp`、`tests/integration/router_middleware_cors_test.cpp` |
| `middleware` | 零堆分配洋葱 `MiddlewareChain`、`CorsMiddleware`、`AccessLogMiddleware` | `include/httpserver/middleware/`、`src/middleware/` | `tests/unit/middleware_cors_test.cpp`、`tests/integration/router_middleware_cors_test.cpp` |
| `session` | RFC 6265 `Cookie`、64 分片 `MemorySessionStorage`、`SessionManager`、`SessionMiddleware` | `include/httpserver/session/`、`src/session/`（含过期时间计算 `session_time.h`） | `tests/unit/session_and_cookie_test.cpp`、`tests/integration/session_integration_test.cpp` |
| `log` | RAII 双缓冲 `AsyncLogger` 与同步测试模式 | `include/httpserver/log/`、`src/log/` | `tests/unit/async_logger_test.cpp`、`access_log_and_metrics_test.cpp`、`tests/integration/observability_integration_test.cpp` |
| `metrics` | 缓存行对齐单写者 `LoopMetrics`、`Server::metricsSnapshot()`、Prometheus `MetricsHandler` | `include/httpserver/metrics/`、`src/metrics/` | `tests/unit/access_log_and_metrics_test.cpp`、`tests/integration/observability_integration_test.cpp` |
| `examples` | 完整 HTTP/HTTPS 示例服务 `httpserver_demo`（`nlohmann/json` 严格隔离于此） | `examples/demo_server/main.cpp` | `tests/integration/demo_server_e2e_test.cpp` |

## 3. 构建、验证与压测工具

- `CMakeLists.txt` / `CMakePresets.json` / `cmake/`：C++17 构建系统、5 套 Ninja 预设（`debug`/`release`/`asan-ubsan`/`tsan`/`gcc-release`）与告警/Sanitizer 配置。
- `docker/Dockerfile` / `scripts/dev-container.sh`：Ubuntu 24.04 开发容器（Clang/LLD、OpenSSL 3、离线 GoogleTest、`ccache`、`shellcheck`、`wrk`）。
- `scripts/check.sh`：仓库机械护栏（只读校验、公开头卫生、核心隔离、显式 CMake 源列表、`bash -n` + `shellcheck`、用户文档 5 项自动化检查）。
- `scripts/check-docs.py`：用户文档 5 项自动化检查脚本（C++ 示例与签名编译校验、Clang AST + CLI 双向覆盖率、交叉链接、断链、URL 清单与重定向）。
- `scripts/githooks/pre-commit`：本地 Git `pre-commit` 钩子（通过 `git config core.hooksPath scripts/githooks` 启用，提交前自动执行 `scripts/check.sh`）。
- `scripts/verify-sanitizers.sh`：串行 `asan-ubsan` 与 `tsan` 门禁脚本。
- `tests/temp_dir_helper.h`：单元测试和集成测试共用的临时目录，离开作用域时递归清理日志、FIFO 和文件夹等测试文件。
- `scripts/gen-dev-cert.sh`：本地自签 ECDSA P-256 证书生成脚本（默认输出 `.dev-certs/`）。
- `scripts/smoke-benchmarks.sh`：压测脚本与 CLI 防呆快速冒烟验证。
- `benchmarks/`：裸机只读预检（`preflight.sh`）、6 场景压测套件（`run-benchmarks.sh`、`scripts/`）、同机 ABBA 热路径对照脚本（`compare-hotpath.sh`）与报告模板（`REPORT_TEMPLATE.md`）。
- `.github/workflows/ci.yml`：Ubuntu 24.04 CI 流水线。

## 4. 只读参考仓库（按需查阅）

`Kama-HTTPServer/` 严格只读，其完整模块矩阵、符号映射与请求链路见 `docs/reference/kama-architecture.md`，已知缺陷与避坑清单见 `docs/reference/kama-pitfalls.md`。

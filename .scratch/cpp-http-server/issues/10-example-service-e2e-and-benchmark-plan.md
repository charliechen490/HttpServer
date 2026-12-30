# 端到端验证示例服务、高并发 Sanitizer 测试集与 Linux 压测基准方案

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 05, 06, 07, 08, 09
Blocking-Links: [HTTP/1.1 增量解析状态机、报文零拷贝边界与协议安全防御](./05-http11-parser-and-message-model.md), [只读无锁路由树与无异常洋葱中间件链设计](./06-router-and-middleware-execution-model.md), [高并发线程安全 Session 管理与安全 Cookie 机制](./07-thread-safe-session-management.md), [高并发日志架构与运行期可观测性设计](./08-logging-and-runtime-observability.md), [CMake 构建组织、Linux 开发 Docker 环境与 Sanitizer 自动化护栏](./09-build-docker-sanitizer-workflow.md)

## Question

在核心模块与构建/Docker/Sanitizer 护栏全部落定后，敲定用于全链路验证与简历量化成果产出的示例服务、自动化测试集与真实 Linux 压测方案：

1. **端到端验证示例服务设计**：替代参考项目五子棋业务，自研框架配套的轻量示例服务应包含哪些典型端点（如纯内存 `/ping`、`:id` 路径参数 + Query/JSON REST、带 `SessionMiddleware` 的登录/状态/ID 轮换/注销、CORS 预检、`StaticFileHandler` 挂 `WorkerPool`、可配置延迟的慢 Handler 卸载测试端点、`/metrics` Prometheus 端点，以及 HTTP/HTTPS 证书配置示例）？
2. **GoogleTest 分层测试集与 ASan/TSan 验收硬门槛**：汇总前序所有票据移交的必测场景（单飞 Pipelining 明文/TLS 顺序响应、5s 排空 + 7s 慢 Handler 单/多 Loop 优雅停机、TLS 1.2 & TLS 1.3 握手分块与对端先关、Request Smuggling / `chunked` / 大请求体增量消费、Segment Trie DFS 回溯与 `405`、同用户并发 Session + `sweepShard` + `maxSessions` + 停机屏障、`AsyncLogger` 满队列丢弃与刷盘 `join()`），如何划分为快单测与并发 Sanitizer 集成测试套件，并固化“TSan 未报告数据竞争，ASan 未报告内存错误”的自动化验收口径？
3. **真实 Linux 服务器高并发压测与剖析基准**：明确在真实 Linux 服务器上执行的压测矩阵（明文 HTTP/1.1 Keep-Alive、HTTPS TLS 1.2/1.3、短连接高并发、`IoLoop` vs `WorkerPool` 对比、高并发 Session 读写、慢客户端背压与停机压测）、采集指标（QPS、P50/P99/P999 延迟、RSS 内存、CPU 利用率、`MetricsSnapshot` 计数）以及报告沉淀形式。

## Answer

经首轮深度收敛与实操细节补充，端到端示例服务、分层 GoogleTest 与 Sanitizer 门禁及真实 Linux 压测基准方案契约如下（本票据不新增 `GLOSSARY.md` 条目与 ADR）：

1. **端到端验证示例服务（`examples/demo_server` / `httpserver_demo`）与本地证书脚本**：
   - **单可执行文件覆盖 6 组核心端点**（`nlohmann/json` 严格隔离于示例层，核心库零依赖）：
     1. `GET /ping`（`IoLoop`）：纯内存返回 `pong`（零 JSON、零 Session 分配，作压测基准热路径）；
     2. `GET /api/items/:id` 与 `POST /api/echo`（`IoLoop`）：覆盖 `:id` 路径参数单次解码、Query 解析与 JSON 序列化/反序列化；
     3. `POST /api/session/login`、`GET /api/session/me`、`POST /api/session/rotate`、`POST /api/session/logout`（`IoLoop` + 全局 `SessionMiddleware` + `CorsMiddleware`）：覆盖懒加载、显式建会话、并发读写、提权 ID 轮换、注销清 Cookie 与跨域 CORS 预检；
     4. `GET /`（映射 `/index.html`）与 `GET /static/*filepath`（`WorkerPool` + `StaticFileHandler`，仅在配置 `--static-root` 且 `workerThreads > 0` 时挂载）：覆盖安全静态资源托管与 `HEAD` 自动回退；
     5. `GET /api/slow?ms=<N>&kind=sleep|cpu`（参数上限保护如 `<= 10000ms`，`sleep` 模拟阻塞睡眠、`cpu` 模拟 CPU 计算，内部均周期检查 `ctx.isCancelled()`）：覆盖耗时业务卸载与协作式取消；
     6. `GET /metrics`（`IoLoop` + `MetricsHandler`）：暴露零依赖 Prometheus 纯文本运行期指标。
   - **标准化 CLI 与压测切换开关**：支持 `--host`、`--port`、`--io-threads`、`--worker-threads`、`--slow-mode=io|worker`（遵守票据 `06` `workerThreads == 0` 禁挂 `WorkerPool` 路由的 fail-fast 契约，便于无痛切换对比）、`--tls-cert`、`--tls-key`、`--tls-max-version=1.2|1.3`（底层经 `SSL_CTX_set_max_proto_version()` 并校验返回值 `== 1`，稳定隔离 TLS 1.2 与 TLS 1.3 压测）、`--static-root`、`--access-log=on|off`、`--log-level`、`--version`（打印构建元信息）；启用 TLS 时 Cookie `Secure` 默认自动对齐为 `true`（明文演示自动 `false`）。
   - **本地自签证书脚本**：提供 `scripts/gen-dev-cert.sh` 在构建/临时目录生成含 `DNS:localhost,IP:127.0.0.1` SAN 的测试证书与私钥（私钥绝不入库）。

2. **GoogleTest 双层测试套件（`unit` / `integration`）与防 Flaky 护栏**：
   - 通过 `gtest_discover_tests()` 划分为两层 CTest 标签套件：
     - **快单测（`tests/unit/`，标签 `unit`，纯内存零 socket、秒级跑完）**：覆盖 `Buffer`（`size`/`capacity`、强制缩容、零预算守卫）、`PlainTransport` & `TlsTransport`（**进程内双 `SSL` 对象对喂 Memory BIO 完成零 socket 验证**：TLS 1.2/1.3 分片握手、`<= 16 KiB` 固定块重试、`recv()==0` 三步法、出站防溢出、预算耗尽续推、TLS 1.2 vs 1.3 被动关闭差异）、`HttpParser`/`HttpResponse`（7 方法、Smuggling 红线、`chunked` + trailer、大请求体增量消费、四级 `Content-Length`、值语义复用重置）、`Router`/`Middleware`（Segment Trie DFS 回溯与 `405`、尾斜杠与 `*filepath` 非空、`:param` 单次解码、`HEAD` 回退、`OPTIONS *`、不可拷贝 `Next&`、`CorsMiddleware`）、`Cookie`/`Session` 单线程语义、`StaticFileHandler`（`openat(O_NOFOLLOW | O_NONBLOCK)` 防符号链接/FIFO）、`AsyncLogger` 同步模式与防日志注入清洗。
     - **并发与端到端集成测试（`tests/integration/`，标签 `integration`，真实 loopback TCP/TLS）**：**所有监听 socket 一律绑定临时端口 `0`**（`getsockname()` 读取实际端口，杜绝 `TIME_WAIT` / `EADDRINUSE` 冲突）；覆盖单 Loop（`ioThreads == 0`）与多 Sub Loop 全链路、单飞 Pipelining（客户端一次发慢 A + 快 B 后静默，明文 & TLS 均依序收齐 A/B）、优雅停机与销毁屏障（**以可配置短超时如 `drain = 300ms` + `std::promise`/`std::future` 同步点确认慢 Handler 已启动再触发停机与晚回投**，替代硬等 `5s + 7s`）、真实 Linux TLS 1.2 与 TLS 1.3 端到端测试、各维度超时与 `4 MiB` 背压/`503` 拒载、`Session` 同用户高并发混合操作 + 并发 `sweepShard` + `maxSessions` 触顶 + 停机屏障、`AsyncLogger` 满队零阻塞丢弃与最外层刷盘 `join()`、`LoopMetrics` 并发更新与 `metricsSnapshot()` TSan 零竞争。
   - **防 Flaky 铁律**：并发竞态窗口一律由显式同步原语驱动，禁止依赖脆弱短 `sleep` 猜时序；仅对必须等待真实时钟的超时用例在 Sanitizer 构建下应用超时宽松倍率（如 3x），保障 TSan 降速后仍 100% 稳定。

3. **ASan/UBSan/TSan 三段式自动化验收门禁**：
   - 在 `scripts/verify-sanitizers.sh` 内固化三段式硬门槛（任一步非零即判定失败）：
     1. **零警告编译**：`asan-ubsan` 与 `tsan` 预设均在 `HTTPSERVER_WARNINGS_AS_ERRORS=ON` 下干净编译通过；
     2. **双 Sanitizer 全量绿灯**：两套构建分别运行全量 `unit` + `integration` CTest，延续票据 `09` 环境变量约定（`ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1:halt_on_error=1` 不加 `abort_on_error=1`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`、`TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1` 及探测式 `setarch -R`）；
     3. **独立进程并发复跑门禁**：通过 **`ctest -L integration --repeat until-fail:N`**（验收默认 `N = 5`，日常快速验证支持 `--repeat=1`）以**独立进程隔离**重复运行并发集成套件（避免同进程 `--gtest_repeat` 串状态），且关键停机/并发用例退出前断言 `activeConnections == 0`、`outstandingWorkerTasks == 0`。

4. **真实 Linux 服务器 6 场景压测矩阵与科学观测口径**：
   - **6 组核心压测场景**：
     1. **明文 HTTP/1.1 Keep-Alive（`GET /ping`，`IoLoop`）**：测极限吞吐与 `ioThreads`（如 1/2/4 线程）水平扩展曲线（关闭 `AccessLogMiddleware`）；
     2. **HTTPS Keep-Alive（`GET /ping`，借 `--tls-max-version=1.2|1.3` 分别实测 TLS 1.2 与 TLS 1.3）**：量化 OpenSSL 3 Memory BIO TLS 相对明文开销；
     3. **HTTP/1.1 短连接高并发（`Connection: close`）**：压测 `Main Loop` `accept4` 分发、连接四步同步销毁与定时器高频增删，验证停压后活跃连接归零；
     4. **`IoLoop` vs `WorkerPool` 混合卸载对比**：明确区分 `/api/slow?ms=5&kind=sleep`（阻塞睡眠）与 `kind=cpu`（CPU 计算），除记录慢接口自身吞吐/延迟外，**同步压测并记录同 Loop 并发快路径 `GET /ping` 的 P99 尾延迟对比**，直观量化卸载对快路径队头阻塞的保护收益；
     5. **高并发 Session 读写（`GET /api/session/me` + 混合写/轮换）**：验证 64 分片 `alignas(64)` `std::shared_mutex` 的并发扩展表现；
     6. **慢客户端背压 + 压测期优雅停机（`SIGTERM` under load）**：在持续流量下叠加慢速客户端（验证 `writeStallTimeout` / `4 MiB` 硬上限防 OOM）与在线 `SIGTERM`（验证排空窗口内已准入请求正常收尾、进程干净退出）。
   - **核隔离、内存稳定判据与全维观测**：
     - 支持单机 `taskset` 核隔离（服务端与 `wrk` 绑定互不重叠核）及双机参数化目标 URL；每场景先预热（5–10s）再正式采样（30s），明确注明 `wrk` 的 coordinated omission 特性；
     - 统一采集 **QPS**、**P50/P90/P99/P999 延迟**、**非 2xx 错误率**、**服务端 CPU 利用率**、**`/metrics`（`MetricsSnapshot`）前后增量**与核心热路径 **1 份 `perf` CPU 火焰图**；
     - **RSS 内存稳定判据**：考虑 Linux glibc `ptmalloc2` 会保留部分已释放堆页、压测后 RSS 未必立刻跌回启动初值，以“**多轮重复压测后稳态 RSS 趋于平台期、不单调增长**”为运行时内存判据，并与 ASan/LSan 零泄漏结果交叉印证。

5. **压测自动化脚本与 100% 可复现报告沉淀**：
   - `benchmarks/lua/` 存放各场景 `wrk` Lua 脚本，`benchmarks/scripts/` 存放慢客户端背压与在线 `SIGTERM` 停机验证脚本；
   - `benchmarks/run-benchmark.sh` 统一串联 `scripts/linux-preflight.sh` 与 `--version` 非 Sanitizer Release 防呆校验 → 预热与采样 → `/metrics` 前后快照与 RSS/CPU 记录，并将**每个场景实际执行的完整 `httpserver_demo` CLI 参数与 `wrk`/脚本完整命令**连同原始输出一并写入 `benchmarks/results/<timestamp>/`（纳入 `.gitignore`）以保证所有数据 100% 可复现；
   - `benchmarks/REPORT.md` 固化正式压测报告模板（宿主机规格/内核/sysctl/Git commit/构建元信息、6 场景对比表、多轮稳态 RSS 曲线与火焰图热点复盘），用于沉淀真实 Linux 量化成果。

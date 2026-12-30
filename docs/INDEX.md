# 全局导航指针总索引（INDEX）

本文件为工作区的二级导航中枢，聚合所有文档指针、参考模块矩阵、核心符号到文件的直接映射以及请求处理链路跳转。

> **约束提醒**：`Kama-HTTPServer/` 为只读参考仓库，严禁修改其内部任何文件；详细规则见 `../AGENTS.md`。

## 1. 文档地图

### 现有文档

- `../AGENTS.md`：Agent 全局铁律、工作区结构与一级导航入口。
- `../GLOSSARY.md`：自研 HTTP/HTTPS 服务框架核心领域术语表。
- `adr/0001-connid-lookup-and-loop-confined-connection-ownership.md`：ADR-0001（`ConnId` 查表与归属 I/O 线程独占连接所有权）。
- `adr/0002-hybrid-io-worker-offload-and-nonblocking-three-phase-shutdown.md`：ADR-0002（混合 I/O 同步/有界名额卸载与非阻塞三阶段停机）。
- `adr/0003-socket-free-transport-and-memory-bio-tls.md`：ADR-0003（`Connection` 独占 socket 与无 socket 依赖 `Transport` / Memory BIO TLS 分层）。
- `agents/issue-tracker.md`：本地 Markdown 任务与 spec 追踪约定（`.scratch/<feature-slug>/`）。
- `agents/triage-labels.md`：五个标准 triage 角色标签映射。
- `agents/domain.md`：单领域文档结构与消费规则（`GLOSSARY.md` + `docs/adr/`）。
- `reference/kama-architecture.md`：参考仓库技术栈、端到端请求生命周期与七个子模块的详细结构指针。
- `reference/kama-pitfalls.md`：参考仓库已核实的缺陷、线程安全隐患、内存泄漏风险与自研重构避坑清单。

### 自研工程入口

- `../CMakeLists.txt` / `../CMakePresets.json`：根级 C++17 构建配置与 `debug`/`release`/`asan-ubsan`/`tsan`/`gcc-release` 预设。
- `../cmake/`：`Sanitizers.cmake`、`CompilerOptions.cmake`、`build_config.h.in`（编译期元信息注入）。
- `../docker/Dockerfile`：Ubuntu 24.04 Linux 开发容器（Clang 18/LLD/LLVM、`libclang-rt-dev`、GCC 13、GoogleTest `v1.15.2` 离线缓存、OpenSSL 3、`nlohmann-json3-dev`、`gdb`、`curl`、`wrk`）。
- `../scripts/dev-container.sh`：标准化容器启动包装脚本（`SYS_PTRACE`、`seccomp=unconfined`、`nofile=65536`）。
- `../scripts/verify-sanitizers.sh`：串行 `asan-ubsan` + `tsan` 构建与 CTest 验证门禁脚本（含 `setarch -R` 探测与 `--repeat=N` 复跑）。
- `../scripts/gen-dev-cert.sh`：本地自签 ECDSA P-256 TLS 证书与私钥生成脚本（含 `DNS:localhost,IP:127.0.0.1` SAN，默认输出至 `.dev-certs/` 并纳入 `.gitignore`）。
- `../include/httpserver/build_info.h` / `../src/build_info.cpp`：核心库构建元信息与私有 OpenSSL 3 链接校验。
- `../include/httpserver/net/` / `../src/net/`：连续 `Buffer`（含 `readv()` 零预算守卫与 `swap` 强制缩容）、纯 Linux 私有 `EpollPoller`（LT、`EPOLL_CTL_DEL(nullptr)`、`EINTR` 立即重检截止时间）与 `SocketOps`（`accept4`、`MSG_NOSIGNAL`、`eventfd`、`recvDiscard`、`getrlimit(RLIMIT_NOFILE)`）、主从多 **Sub Loop** `EventLoop` / `Connection`（`SharedServerState`、`PendingConnection`、零丢失 `eventfd` 唤醒、`EMFILE`/`ENFILE` 短退避、单 `std::multimap` 多维超时归并含端到端 `workerTimeout`、每轮收发预算、入出站背压硬上限、`ConnId` 四步同步关闭、RFC 9112 明文半关闭读弃、停机准入截断与 `100 Continue` 抑制、单飞 Pipelining 主动本地推进）、有界 `WorkerPool`（`OffloadQuotaLease`、`WorkerTask`/`WorkerResult` 显式移动结构体、整条洋葱链同栈卸载与协作式取消重绑定）、解耦应用层 `SignalBridge`（`pipe2(O_NONBLOCK | O_CLOEXEC)` 自管道信号桥接，零 Linux 头泄露）及 `Server`。
- `../include/httpserver/transport/transport.h` / `../include/httpserver/transport/tls_config.h` / `../include/httpserver/transport/tls_context.h` / `../src/transport/plain_transport.cpp` / `../src/transport/tls_context.cpp` / `../src/transport/tls_transport.h` / `../src/transport/tls_transport.cpp`：无 socket 依赖的 `Transport` 策略接口、`PlainTransport` 直通实现、隐藏 OpenSSL 细节的只读共享 `TlsContext` 与 OpenSSL 3 Memory BIO `TlsTransport`（固定 `16 KiB` 在途块、防溢出出站校验、三步 EOF 与 TLS 1.2/1.3 差异化被动关闭）。
- `../include/httpserver/http/` / `../src/http/`：共享扁平 ASCII 小写 `HeaderMap`、单一方法表与状态短语 `http_types`（含 `kHttpMethodCount` 与方法索引映射）、分离式 `url_codec`（Query `+` 转空格与路径纯百分号解码完全解耦）、自持有 `HttpRequest`（含按需懒解析 Query）、四级 `Content-Length` 规则与 `1xx` 禁 `Connection` 的 `HttpResponse`、完整 RFC 9110/9112 合规的增量 `HttpParser`（增量 `chunked` 与 trailer 校验丢弃、`Expect: 100-continue`、走私红线防护与 `414`/`400` 分类）、挂载于 **Worker Pool** 的描述符安全纯内存 `StaticFileHandler`（`openat(O_NOFOLLOW)` 逐段防 TOCTOU、末段 `O_NONBLOCK` 防 FIFO 阻塞、`fstat(S_ISREG)` 封顶读取与启动期容量校验），以及聚合自持有 `RouteParams`、轻量 `Attributes` 与可重绑定取消探针的 `RequestContext`。
- `../include/httpserver/router/router.h` / `../src/router/router.cpp`：运行期冻结只读的路径优先 Segment Trie 路由树（`static > :param > *filepath`、注册期两遍 fail-fast 冲突校验、短深度 DFS 回溯区分终结节点 `405 + Allow` 与纯中间节点、精确尾斜杠匹配、`:param` 单次纯百分号解码与 `*filepath` 非空原样透传、隐式 `HEAD` 回退与 `OPTIONS *` 前置处理）。
- `../include/httpserver/middleware/middleware.h` / `../src/middleware/middleware_chain.cpp` / `../include/httpserver/middleware/cors_middleware.h` / `../src/middleware/cors_middleware.cpp` / `../include/httpserver/middleware/access_log_middleware.h` / `../src/middleware/access_log_middleware.cpp`：基于栈上不可拷贝 `Next&` 的无异常全局洋葱中间件链（热路径零堆分配、Debug 断言/Release no-op 防重入、冻结后零锁只读执行）、Fetch 合规 `CorsMiddleware`（`allowCredentials` 与 `*` 启动期 fail-fast、动态 `Origin` 回显、`Vary` 追加不覆盖、三要素预检短路与大小写不敏感请求头校验）及可选解耦的 `AccessLogMiddleware`（`steady_clock` 耗时统计与字段注入清洗）。
- `../include/httpserver/session/` / `../src/session/`：高并发线程安全 Session 管理与安全 Cookie——RFC 6265 严格多行 `Cookie` 解析与 `Set-Cookie` 格式化（`cookie.h/.cpp`、`SameSite=None` 缺 `Secure` 启动期 fail-fast、64 位小写十六进制预检与重复拒收）、单 `Session` 无嵌套细粒度锁与 `destroyed_` 防复活（`session.h/.cpp`）、纯行为 `SessionStorage` 接口与 `64` 个 `alignas(64)` `std::shared_mutex` 分片的 `MemorySessionStorage`（`session_storage.h`/`memory_session_storage.cpp`、`try_emplace` 仅插不覆、ABA 安全惰性淘汰）、OpenSSL 3 `RAND_priv_bytes(32)` 会话 ID + 原子 CAS `maxSessions` 预占 + 滑动续期防 `Max-Age=0` + 安全 `regenerateId()` 的 `SessionManager`（`session_manager.h/.cpp`，接入 `MainLoop` 低频增量分片清理定时器与 `Server::metricsSnapshot().activeSessions`）以及懒加载、单 `CookieAction` 至多发一条 `Set-Cookie` 的 `SessionMiddleware`（`session_middleware.h/.cpp`）。
- `../include/httpserver/log/async_logger.h` / `../src/log/async_logger.cpp`：显式 RAII 非单例双缓冲异步日志 `AsyncLogger`（默认 `1 MiB` 块、`maxPendingBuffers = 16`、`flushInterval = 1s`、单条硬截断 `4–8 KiB`、写盘后最多复用 2 块空缓冲、满队零阻塞丢弃与 `totalDroppedLogs_` / `pendingDropped_.exchange(0, acq_rel)` 双计数、`EINTR`/部分写与 `ENOSPC` 节流告警、原子 `LogLevel` 预过滤、合并 `SYS_gettid` + POSIX 秒级时间 `thread_local` 缓存、`\r`/`\n` 注入清洗与单测同步 `stderr` 模式）。
- `../include/httpserver/metrics/metrics.h` / `../src/metrics/metrics.cpp` / `../include/httpserver/metrics/metrics_handler.h` / `../src/metrics/metrics_handler.cpp` / `../src/metrics/loop_metrics.h`：缓存行对齐的固定槽位单写者 `LoopMetrics`（`store(load(relaxed) + 1, relaxed)`）、独立 `alignas(64)` 全局实时水位、纯值 `Server::metricsSnapshot()` 及零 JSON 依赖的 Prometheus 纯文本 `MetricsHandler`（`text/plain; version=0.0.4; charset=utf-8`）。
- `../examples/demo_server/main.cpp`：完整端到端示例服务 `httpserver_demo`（`nlohmann/json` 严格隔离于示例目标；覆盖 `/ping`、`/api/items/:id` + `/api/echo`、Session + CORS 生命周期、WorkerPool 静态资源、支持 `sleep`/`cpu` 与协作取消的 `/api/slow`、零 JSON `/metrics` 6 组端点；标准化 CLI、`--version`、`SignalBridge` 优雅停机与最外层 RAII `AsyncLogger`，TLS 模式下 Session Cookie `Secure` 自动为 `true`）。
- `../tests/unit/` / `../tests/integration/`：按 `unit` 与 `integration` CTest 标签分层的 GoogleTest 测试集（含 `demo_server_e2e_test.cpp` 端到端 HTTP/HTTPS 进程验收）。
- `../benchmarks/preflight.sh` / `../benchmarks/run-benchmarks.sh` / `../benchmarks/scripts/` / `../benchmarks/REPORT_TEMPLATE.md`：只读 Linux 裸机预检（含 `--version` 与 `nm`/`readelf` Sanitizer 符号防呆）、覆盖 6 组核心场景的 `wrk` Lua 与慢客户端/在线 `SIGTERM` 脚本（`keepalive_ping.lua`、`short_conn.lua`、`slow_mixed.lua`、`session_mix.lua`、`slow_client_and_sigterm.sh`）、支持 `taskset` 核隔离与双机 `--target-url` 的一键运行器（归档命令行、原始输出、`/metrics` 增量、CPU % 与多轮 `VmRSS` 到忽略入库的 `benchmarks/results/<timestamp>/`）及正式压测报告模板。

### 预留自研目录指针（尚未创建）

- `docs/design/`：后续自研 HTTP 服务框架的架构设计、模块接口规范、协议/并发方案文档。

## 2. 参考模块总览与指针矩阵

| 模块名 | 核心职责 | 参考头文件入口 | 参考实现入口 | 架构详解锚点 | 避坑重点 |
| --- | --- | --- | --- | --- | --- |
| HTTP 核心与报文解析 | TCP 连接接入、HTTP 状态机解析、请求/响应对象封装与分发 | `Kama-HTTPServer/HttpServer/include/http/` | `Kama-HTTPServer/HttpServer/src/http/` | `reference/kama-architecture.md#1-http-核心与报文解析模块` | `swap()` 漏字段、缺 `HEAD`、`stoi` 无校验、Header 大小写敏感、响应状态行默认值 |
| 路由模块 (`router`) | 静态路由哈希匹配、正则动态路由匹配与参数提取、对象/回调双模式处理器 | `Kama-HTTPServer/HttpServer/include/router/` | `Kama-HTTPServer/HttpServer/src/router/` | `reference/kama-architecture.md#2-路由模块-router` | `regexCallbacks_` 传错 `req`、参数名写死为 `param1`、线性扫描正则 |
| 中间件模块 (`middleware`) | 请求前置/响应后置拦截链与 CORS 跨域及预检处理 | `Kama-HTTPServer/HttpServer/include/middleware/` | `Kama-HTTPServer/HttpServer/src/middleware/` | `reference/kama-architecture.md#3-中间件模块-middleware` | `throw response` 控流、预检响应缺版本/状态文本、`Origin` 未动态回显 |
| 会话管理 (`session`) | Cookie 会话 ID 生成/提取、会话生命周期与内存存储 | `Kama-HTTPServer/HttpServer/include/session/` | `Kama-HTTPServer/HttpServer/src/session/` | `reference/kama-architecture.md#4-会话管理模块-session` | 多线程无锁竞争、非密码学安全随机数、过期清理空实现、Cookie 解析脆弱 |
| SSL/TLS 安全通信 (`ssl`) | OpenSSL 上下文配置、证书加载、内存 BIO 握手与加解密包装 | `Kama-HTTPServer/HttpServer/include/ssl/` | `Kama-HTTPServer/HttpServer/src/ssl/` | `reference/kama-architecture.md#5-ssltls-安全通信模块-ssl` | `sslConns_` 无锁、响应未加密、`setupProtocol()` 选项反转、`!MDS` 拼写、BIO 读写缺失 |
| 数据库连接池与工具 (`utils`) | MySQL 连接池、预处理语句、文件读取与 JSON 别名 | `Kama-HTTPServer/HttpServer/include/utils/` | `Kama-HTTPServer/HttpServer/src/utils/db/` | `reference/kama-architecture.md#6-数据库连接池与工具模块-utils` | 裸指针 `ResultSet*` 泄漏、局部 `stmt` 生命周期、`detach()` 悬空线程、硬编码业务路径 |
| 示例应用与客户端 | 五子棋 Web 服务（8 个 Handler + 5 个 HTML）与 HTTPS 测试客户端 | `Kama-HTTPServer/WebApps/GomokuServer/include/` | `Kama-HTTPServer/WebApps/GomokuServer/src/` | `reference/kama-architecture.md#7-示例应用与客户端-webapps--examples` | 业务层依赖 Linux 路径、查询结果未释放、`LogoutHandler.h` 对应 `Loginout.cpp` |

## 3. 关键符号速查指针（Symbol → File Pointer）

### HTTP 核心

- `http::HttpServer` → `Kama-HTTPServer/HttpServer/include/http/HttpServer.h` / `Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp`
- `http::HttpContext` → `Kama-HTTPServer/HttpServer/include/http/HttpContext.h` / `Kama-HTTPServer/HttpServer/src/http/HttpContext.cpp`
- `http::HttpRequest` → `Kama-HTTPServer/HttpServer/include/http/HttpRequest.h` / `Kama-HTTPServer/HttpServer/src/http/HttpRequest.cpp`
- `http::HttpResponse` → `Kama-HTTPServer/HttpServer/include/http/HttpResponse.h` / `Kama-HTTPServer/HttpServer/src/http/HttpResponse.cpp`

### 路由模块

- `http::router::Router` → `Kama-HTTPServer/HttpServer/include/router/Router.h` / `Kama-HTTPServer/HttpServer/src/router/Router.cpp`
- `http::router::RouterHandler` → `Kama-HTTPServer/HttpServer/include/router/RouterHandler.h`

### 中间件模块

- `http::middleware::Middleware` → `Kama-HTTPServer/HttpServer/include/middleware/Middleware.h`
- `http::middleware::MiddlewareChain` → `Kama-HTTPServer/HttpServer/include/middleware/MiddlewareChain.h` / `Kama-HTTPServer/HttpServer/src/middleware/MiddlewareChain.cpp`
- `http::middleware::CorsConfig` → `Kama-HTTPServer/HttpServer/include/middleware/cors/CorsConfig.h`
- `http::middleware::CorsMiddleware` → `Kama-HTTPServer/HttpServer/include/middleware/cors/CorsMiddleware.h` / `Kama-HTTPServer/HttpServer/src/middleware/cors/CorsMiddleware.cpp`

### 会话管理

- `http::session::Session` → `Kama-HTTPServer/HttpServer/include/session/Session.h` / `Kama-HTTPServer/HttpServer/src/session/Session.cpp`
- `http::session::SessionManager` → `Kama-HTTPServer/HttpServer/include/session/SessionManager.h` / `Kama-HTTPServer/HttpServer/src/session/SessionManager.cpp`
- `http::session::SessionStorage` → `Kama-HTTPServer/HttpServer/include/session/SessionStorage.h`
- `http::session::MemorySessionStorage` → `Kama-HTTPServer/HttpServer/include/session/SessionStorage.h` / `Kama-HTTPServer/HttpServer/src/session/SessionStorage.cpp`

### SSL/TLS 模块

- `ssl::SSLVersion` / `ssl::SSLError` / `ssl::SSLState` → `Kama-HTTPServer/HttpServer/include/ssl/SslTypes.h`
- `ssl::SslConfig` → `Kama-HTTPServer/HttpServer/include/ssl/SslConfig.h` / `Kama-HTTPServer/HttpServer/src/ssl/SslConfig.cpp`
- `ssl::SslContext` → `Kama-HTTPServer/HttpServer/include/ssl/SslContext.h` / `Kama-HTTPServer/HttpServer/src/ssl/SslContext.cpp`
- `ssl::SslConnection` → `Kama-HTTPServer/HttpServer/include/ssl/SslConnection.h` / `Kama-HTTPServer/HttpServer/src/ssl/SslConnection.cpp`

### 数据库与工具

- `http::db::DbConnectionPool` → `Kama-HTTPServer/HttpServer/include/utils/db/DbConnectionPool.h` / `Kama-HTTPServer/HttpServer/src/utils/db/DbConnectionPool.cpp`
- `http::db::DbConnection` → `Kama-HTTPServer/HttpServer/include/utils/db/DbConnection.h` / `Kama-HTTPServer/HttpServer/src/utils/db/DbConnection.cpp`
- `http::db::DbException` → `Kama-HTTPServer/HttpServer/include/utils/db/DbException.h`
- `http::MysqlUtil` → `Kama-HTTPServer/HttpServer/include/utils/MysqlUtil.h`
- `FileUtil` → `Kama-HTTPServer/HttpServer/include/utils/FileUtil.h`
- `json` (`nlohmann::json`) → `Kama-HTTPServer/HttpServer/include/utils/JsonUtil.h`

### 示例应用与客户端

- `GomokuServer` → `Kama-HTTPServer/WebApps/GomokuServer/include/GomokuServer.h` / `Kama-HTTPServer/WebApps/GomokuServer/src/GomokuServer.cpp`
- `AiGame` → `Kama-HTTPServer/WebApps/GomokuServer/include/AiGame.h` / `Kama-HTTPServer/WebApps/GomokuServer/src/AiGame.cpp`
- `HttpsClient` → `Kama-HTTPServer/HttpServer/examples/test_client.cc`

## 4. 请求处理链路快速跳转

1. **TCP 连接建立与 SSL 初始化**：`Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp` — `HttpServer::onConnection()`（若 `useSSL_` 为真，创建 `ssl::SslConnection` 并调用 `startHandshake()`；否则/同时绑定 `HttpContext`）。
2. **字节流接收与（可选）TLS 解密**：`Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp` — `HttpServer::onMessage()` → `Kama-HTTPServer/HttpServer/src/ssl/SslConnection.cpp` — `SslConnection::onRead()`。
3. **HTTP 报文状态机解析**：`Kama-HTTPServer/HttpServer/src/http/HttpContext.cpp` — `HttpContext::parseRequest()` / `HttpContext::processRequestLine()`。
4. **连接级长短连接判断与响应封装入口**：`Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp` — `HttpServer::onRequest()`。
5. **前置中间件链执行**：`Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp` — `HttpServer::handleRequest()` → `Kama-HTTPServer/HttpServer/src/middleware/MiddlewareChain.cpp` — `MiddlewareChain::processBefore()`。
6. **路由分发与业务处理器执行**：`Kama-HTTPServer/HttpServer/src/router/Router.cpp` — `Router::route()`（静态 Handler → 静态 Callback → 正则 Handler → 正则 Callback）→ 示例业务见 `Kama-HTTPServer/WebApps/GomokuServer/src/handlers/`。
7. **后置中间件逆序执行、序列化发送与连接重置**：`Kama-HTTPServer/HttpServer/src/middleware/MiddlewareChain.cpp` — `MiddlewareChain::processAfter()` → `Kama-HTTPServer/HttpServer/src/http/HttpResponse.cpp` — `HttpResponse::appendToBuffer()` → `HttpServer::onRequest()` 中 `conn->send()`、`shutdown()` 或 `context->reset()`。

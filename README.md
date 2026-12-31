# HttpServer

基于 Linux `epoll` 与 OpenSSL 3 的 C++17 HTTP/HTTPS 服务框架（`httpserver::core`），附带端到端示例服务 `httpserver_demo`。

## 快速开始（Quick Starts）

按你的使用方式选择入口：

- **C++17 库模式**：[链接 `httpserver::core` 启动第一个 HTTP 服务](docs/quick-start/library.md)
- **示例服务 CLI 模式**：[运行 `httpserver_demo` 并验证 HTTP/HTTPS、Session 与指标端点](docs/quick-start/cli.md)

## 学习路径（Learn）

按依赖顺序系统掌握框架概念与设计不变量：

1. [概览与 Main/Sub Reactor 线程模型](docs/learn/01-overview-and-reactor.md) — 框架解决的问题、Main Loop、Sub Loop、Connection、ConnId 与启动前冻结
2. [HTTP/1.1 报文、路由与洋葱中间件](docs/learn/02-http-and-routing.md) — 增量防走私解析、Segment Trie 路由与无异常洋葱中间件
3. [Buffer、无 socket Transport 与 TLS 1.2/1.3](docs/learn/03-transport-and-tls.md) — 用户态缓冲、TransportStep 指令契约与 OpenSSL 3 Memory BIO
4. [混合卸载与三阶段优雅停机](docs/learn/04-concurrency-and-shutdown.md) — Worker Pool、Offload Quota、静态文件安全与 Drain Window
5. [线程安全 Session 与异步可观测性](docs/learn/05-session-and-observability.md) — 64 分片 Session、严格 Cookie、AsyncLogger 与单写者运行期指标

## 任务指南（Guides）

面向具体工程任务的分步操作手册：

- [为服务启用 HTTPS 与本地自签证书](docs/guides/enable-https.md)
- [将慢业务或静态文件卸载到 Worker Pool](docs/guides/offload-blocking-handlers.md)
- [接入 SignalBridge 实现 SIGINT/SIGTERM 优雅停机](docs/guides/graceful-shutdown-and-signals.md)
- [在真实 Linux 裸机上运行 6 场景压测](docs/guides/benchmarks-on-linux.md)

## API 与 CLI 参考（Reference）

全部公开 C++ 导出与示例服务 CLI 选项的逐项参考（由自动化检查与源码保持一致）：

- [网络核心、信号桥接与构建信息](docs/api/net.md) — `Server`、`ServerConfig`、`ConnId`、`Buffer`、`SignalBridge`、`BuildInfo`
- [传输层与 TLS 配置](docs/api/transport.md) — `Transport`、`TransportStep`、`PlainTransport`、`TlsContext`、`TlsConfig`
- [HTTP/1.1 报文、解析器、上下文与静态文件](docs/api/http.md) — `HttpRequest`、`HttpResponse`、`HttpParser`、`HeaderMap`、`RequestContext`、`StaticFileHandler`
- [路由与中间件](docs/api/router-and-middleware.md) — `Router`、`MiddlewareChain`、`Middleware`、`Next`、`CorsMiddleware`、`AccessLogMiddleware`
- [Session 与 Cookie](docs/api/session.md) — `Session`、`SessionStorage`、`MemorySessionStorage`、`SessionManager`、`SessionMiddleware`、`CookieConfig`
- [异步日志与运行期指标](docs/api/observability.md) — `AsyncLogger`、`MetricsSnapshot`、`MetricsHandler`
- [示例服务 CLI 选项](docs/api/cli.md) — `httpserver_demo` 全部命令行标志

## 维护者与架构记录

- 领域术语表：[GLOSSARY.md](GLOSSARY.md)
- 架构决策记录：[ADR-0001](docs/adr/0001-connid-lookup-and-loop-confined-connection-ownership.md)、[ADR-0002](docs/adr/0002-hybrid-io-worker-offload-and-nonblocking-three-phase-shutdown.md)、[ADR-0003](docs/adr/0003-socket-free-transport-and-memory-bio-tls.md)
- 仓库模块索引与检查命令：[docs/INDEX.md](docs/INDEX.md)

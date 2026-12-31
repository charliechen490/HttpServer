# Reference：示例服务 CLI 选项（`httpserver_demo`）

本页记录 `examples/demo_server/main.cpp` 定义的全部命令行选项。选项均支持 `--flag=VALUE` 与 `--flag VALUE` 两种写法，参数校验失败时进程返回退出码 `2`。

## --host

- **默认值**：`127.0.0.1`
- **作用**：指定监听绑定地址（不可为空字符串），映射至 `ServerConfig::host`。
- **相关概念**：[Main Loop 与 Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)。

## --port

- **默认值**：`8080`
- **取值范围**：`0..65535`（`0` 表示由内核分配临时空闲端口）。
- **作用**：指定监听端口，映射至 `ServerConfig::port`。
- **相关概念**：[Server 生命周期与启动前冻结](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)。

## --io-threads

- **默认值**：`0`
- **取值范围**：非负整数（`0` 为单循环模式，`> 0` 为 Sub Loop 数量）。
- **作用**：配置 `ServerConfig::ioThreads`。
- **相关概念**：[Main Loop 与 Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)。

## --worker-threads

- **默认值**：`0`
- **取值范围**：非负整数。启用 `--slow-mode=worker` 或 `--static-root` 时必须 `> 0`，否则 fail-fast 退出码 `2`。
- **作用**：配置 `ServerConfig::workerThreads`。
- **相关概念**：[Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)。

## --max-connections

- **默认值**：未指定时取 `ServerConfig::maxConnections`（`10000`）；若当前进程 `RLIMIT_NOFILE` 软限制小于 `10000 + reservedFds`（`10064`），示例服务自动将其夹紧至 `RLIMIT_NOFILE - reservedFds` 并输出告警。
- **取值范围**：正整数（`>= 1`）。显式指定时不做自动夹紧，超出 `RLIMIT_NOFILE - reservedFds` 时由 `Server::start()` 严格 fail-fast 并输出原因。
- **作用**：配置 `ServerConfig::maxConnections`。
- **相关概念**：[Server 生命周期与启动前冻结](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)。

## --slow-mode

- **默认值**：`io`
- **可选值**：`io`（`ExecMode::kIoLoop`）或 `worker`（`ExecMode::kWorkerPool`，要求 `--worker-threads > 0`）。
- **作用**：控制 `GET /api/slow?ms=<0..5000>&kind=<sleep|cpu>` 的执行位置，用于对比阻塞 Sub Loop 与卸载至 Worker Pool 的尾延迟差异。
- **相关概念**：[Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)。

## --tls-cert

- **默认值**：空（关闭 TLS）
- **作用**：指定 PEM 证书链文件路径，必须与 `--tls-key` 成对提供。启用后同步将 Session Cookie 的 `Secure` 标志置为 `true`。
- **相关概念**：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

## --tls-key

- **默认值**：空（关闭 TLS）
- **作用**：指定 PEM 私钥文件路径，必须与 `--tls-cert` 成对提供。
- **相关概念**：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

## --tls-max-version

- **默认值**：`1.3`
- **可选值**：`1.2`（`TlsVersion::kTls1_2`）或 `1.3`（`TlsVersion::kTls1_3`）。
- **作用**：在开启 TLS 时限制最高协议版本（最低版本始终锁定 TLS 1.2），便于基准压测对比 TLS 1.2 与 TLS 1.3。
- **相关概念**：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

## --static-root

- **默认值**：空（不挂载静态文件路由）
- **作用**：指定静态资源根目录（要求 `--worker-threads > 0`），自动挂载 `GET /`（`index.html`）与 `GET /static/*filepath` 至 `StaticFileHandler`（`ExecMode::kWorkerPool`）。
- **相关概念**：[挂载于 Worker Pool 的安全静态文件服务](../learn/04-concurrency-and-shutdown.md#static-file-security)。

## --access-log

- **默认值**：`off`
- **可选值**：`on` 或 `off`。
- **作用**：控制是否注册全局 `AccessLogMiddleware`；高并发压测默认关闭以消除访问日志干扰。
- **相关概念**：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

## --log-level

- **默认值**：`info`
- **可选值**：`debug`、`info`、`warn`、`error`、`off`。
- **作用**：设置最外层 `AsyncLogger` 的最低输出级别。
- **相关概念**：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

## --version

- **作用**：调用 `formatBuildInfo()` 向标准输出打印构建类型、编译器、Sanitizer 状态与 OpenSSL 版本后以退出码 `0` 退出。压测预检脚本依赖此输出拦截非 Release 构建。
- **相关概念**：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

## --help

- **别名**：`-h`
- **作用**：打印完整用法与选项摘要后以退出码 `0` 退出。
- **相关概念**：[Server 生命周期与启动前冻结](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)。

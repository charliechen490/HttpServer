# 5. 线程安全 Session 与异步可观测性

<a id="sharded-session-and-cookie"></a>
## 64 分片线程安全 Session 与严格 Cookie

### 问题

HTTP 本身无状态，跨请求的用户登录态需要服务端 Session 承载。如果用一把全局互斥锁保护所有 Session，多线程高并发下会严重争用。如果一边持分片锁一边锁单个 Session 对象，并发登录轮换与读写之间极易触发 AB-BA 死锁。如果为每个匿名静态资源请求自动创建 Session，还会引入写锁放大与 Session 表洪泛攻击。

### 概念：Session、64 分片无嵌套锁存储与 RFC 6265 Cookie

- **Session**（[`Session`](../api/session.md#session)）：跨多个 HTTP 请求持久化的服务端用户状态，与单条网络 [Connection](01-overview-and-reactor.md#connection-and-connid) 概念独立。ID、创建时间与单会话键值字节上限不可变；过期时间戳用无锁原子毫秒数存储（基于 `steady_clock`）；键值表、字节计数与销毁标记由对象内部独立 `std::mutex` 保护，超配写入被拒绝且不破坏已有键值，销毁时立即清空内部数据且 `get()` / `snapshotData()` 均返回空。
- **[`SessionStorage`](../api/session.md#sessionstorage) 与 [`MemorySessionStorage`](../api/session.md#memorysessionstorage)**：默认内存实现采用 64 个缓存行对齐（`alignas(64)`）的读写锁分片，消除伪共享。严格遵守无嵌套锁纪律：持有分片锁期间绝不获取单个 [`Session`](../api/session.md#session) 的锁，过期检查只读无锁原子时间戳与不可变创建时间。插入采用 `try_emplace` 语义，永不覆盖已有项。
- **[`SessionManager`](../api/session.md#sessionmanager)**：按 [`SessionConfig`](../api/session.md#sessionconfig) 管理完整生命周期：
  - 使用 OpenSSL 3 `RAND_priv_bytes(32)` 生成 64 字符小写十六进制 Session ID（失败返回 `std::nullopt`，绝不回退弱随机数）。
  - 通过原子 CAS 预占全局 `maxSessions` 配额（满载时对目标分片执行一次淘汰重试），并结合饱和扣减与静默期校准防止外部存储操作导致计数下溢或漂移。
  - 读时与后台分片巡检统一结合空闲 `ttl`（`expiresAt`）与绝对 `maxLifetime` 判定过期，执行 ABA 安全惰性淘汰或按需/定时回收。
  - 当剩余寿命不足 `ttl / 2` 且有效剩余 `>= 1s` 时，经 CAS 门控滑动续期并补发一次 `Set-Cookie`。
  - [Main Loop](01-overview-and-reactor.md#main-loop-and-sub-loop) 低频限量调用 `sweepNextShards()` 增量回收空闲或超过 `maxLifetime` 的过期会话，不引入额外后台线程。
  - 登录提权时通过 `regenerateId()` 轮换 ID：先校验旧会话存储归属与空闲/绝对过期（过期则 ABA 安全淘汰）并预占新配额（满额直接失败且保留旧会话），再重新校验并移除旧 ID、归还旧槽位，然后单独锁旧 Session 快照数据并标毁，最后插入新 Session（若写入失败则归还预占槽位），全程无嵌套锁，防御会话固定攻击。
- **严格 Cookie 与惰性中间件**：[`CookieConfig`](../api/session.md#cookieconfig) 校验要求 `SameSite=None` 必须开启 `secure = true`；[`parseSessionCookie`](../api/session.md#parsesessioncookie) 遍历全部 `Cookie` 头并精确匹配名称、拒绝同名重复与非法十六进制值。全局 [`SessionMiddleware`](../api/session.md#sessionmiddleware) 仅在收到合法有效 Cookie 时惰性加载 Session，绝不为匿名请求创建 Session，并在洋葱回溯阶段依据 [`RequestContext`](../api/http.md#requestcontext) 的单一 [`CookieAction`](../api/http.md#cookieaction) 至多输出一条 `Set-Cookie`。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/session/session_middleware.h"

#include <memory>
#include <string>

bool setupSession(httpserver::ServerConfig& serverCfg, httpserver::Server*& outServer) {
    (void)outServer;
```

</details>

```cpp
    httpserver::SessionConfig sessionCfg;
    sessionCfg.cookie.name = "SID";
    sessionCfg.cookie.httpOnly = true;
    sessionCfg.cookie.sameSite = httpserver::CookieSameSite::kLax;
    sessionCfg.cookie.secure = true;

    std::string err;
    if (!httpserver::SessionManager::validateConfig(sessionCfg, &err)) {
        return false;
    }

    auto manager = std::make_shared<httpserver::SessionManager>(sessionCfg);
    serverCfg.sessionManager = manager; // 挂入 Main Loop 增量清理

    httpserver::Server server(serverCfg);
    if (!server.use(std::make_shared<httpserver::SessionMiddleware>(manager))) {
        return false;
    }

    return server.Post("/login", [](httpserver::RequestContext& ctx) {
        auto session = ctx.createSession();
        if (!session) {
            ctx.response.setStatus(httpserver::HttpStatus::kServiceUnavailable);
            return;
        }
        (void)session->set("user", "alice");
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
    });
}
```

<details>
<summary>深入细节：独立 Cookie 工具函数</summary>

脱离中间件单独测试或自定义 Cookie 行为时，可直接调用 [`validateCookieConfig`](../api/session.md#validatecookieconfig)、[`isValidSessionIdFormat`](../api/session.md#isvalidsessionidformat)、[`parseSessionCookie`](../api/session.md#parsesessioncookie)（返回 [`CookieParseResult`](../api/session.md#cookieparseresult) 与 [`CookieParseStatus`](../api/session.md#cookieparsestatus)）、[`formatSetCookie`](../api/session.md#formatsetcookie) 及 [`formatClearCookie`](../api/session.md#formatclearcookie)。

</details>

服务在生产环境中还需要不阻塞热路径的日志与零争用指标：[双缓冲异步日志 AsyncLogger](#async-logger)。

---

<a id="async-logger"></a>
## 双缓冲异步日志 AsyncLogger

### 问题

同步写磁盘会在 I/O 抖动或磁盘满时直接阻塞 [Sub Loop](01-overview-and-reactor.md#main-loop-and-sub-loop) 与 [Worker Pool](04-concurrency-and-shutdown.md#worker-pool-and-offload-quota) 线程。使用全局日志单例无法保证析构晚于服务线程退出，导致停机期悬空访问。

### 概念：显式 RAII 双缓冲有界丢弃日志

- **[`AsyncLogger`](../api/observability.md#asynclogger)**：无全局单例的显式 RAII 日志对象，由 [`AsyncLoggerConfig`](../api/observability.md#asyncloggerconfig) 配置运行模式（[`LogMode::kAsync`](../api/observability.md#logmode) 或同步测试模式 [`LogMode::kSyncStderr`](../api/observability.md#logmode)）、日志级别（[`LogLevel`](../api/observability.md#loglevel)）、缓冲块大小与最大待刷队列长度。
- **永不阻塞生产线程**：当待刷缓冲队列达到 `maxPendingBuffers` 上限时，新日志立即丢弃而不是阻塞等待，同时递增严格单调的 `totalDroppedLogs()` 并在下一次刷盘时追加丢弃摘要行。
- **安全清洗与最外层停机序**：[`sanitizeLogField`](../api/observability.md#sanitizelogfield) 自动转义 `\r`/`\n` 并替换控制字符以防止多行日志注入。按[三阶段停机顺序](04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)，[`AsyncLogger`](../api/observability.md#asynclogger) 必须作为最外层对象早于 [`Server`](../api/net.md#server) 启动，并在 [`Server::wait()`](../api/net.md#server) 返回、全部事件循环与 Worker Pool 均退出后再调用 `stop()` 刷尽落盘。
- **[`AccessLogMiddleware`](../api/router-and-middleware.md#accesslogmiddleware)**：将访问日志解耦为可选的全局[洋葱中间件](02-http-and-routing.md#onion-middleware-and-cors)，用 `steady_clock` 统计延迟、对双引号字段转义 `\` 与 `"` 防止字段注入，并在下游抛出未处理异常时确保记录 `status=500`（同时由 I/O 线程或 Worker Pool 异常隔离层向已配置的 [`AsyncLogger`](../api/observability.md#asynclogger) 输出含 HTTP 方法、脱敏路径与异常摘要的 `ERROR` 诊断日志）；压测场景可零成本关闭。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/log/async_logger.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/net/server.h"

#include <memory>
#include <string>

bool runWithLogger() {
```

</details>

```cpp
    httpserver::AsyncLoggerConfig logCfg;
    logCfg.minLevel = httpserver::LogLevel::kInfo;
    auto logger = std::make_shared<httpserver::AsyncLogger>(logCfg);

    std::string err;
    if (!logger->start(&err)) {
        return false;
    }

    {
        httpserver::ServerConfig srvCfg;
        srvCfg.logger = logger;
        httpserver::Server server(srvCfg);
        (void)server.use(std::make_shared<httpserver::AccessLogMiddleware>(logger));
        // server.start(); ... server.stop(); server.wait();
    }

    // 全部事件循环与 Worker Pool 退出后再停日志
    logger->stop();
    return true;
}
```

除了结构化文本日志，运行时吞吐、错误与超时计数由无争用指标系统采集：[单写者运行期指标与 Prometheus 输出](#single-writer-metrics)。

---

<a id="single-writer-metrics"></a>
## 单写者运行期指标与 Prometheus 输出

### 问题

多个 [Sub Loop](01-overview-and-reactor.md#main-loop-and-sub-loop) 同时用 `fetch_add` 累加同一个全局请求计数器时，缓存行会在多核之间高频乒乓迁移，拉低高并发吞吐。此外，性能压测时如果不校验二进制自身的构建元数据，很容易误拿 Debug 或带 Sanitizer 插桩的产物当作正式 Release 基线。

### 概念：单写者槽位、纯值快照与零 JSON Prometheus 处理器

- **单写者计数与 [`MetricsSnapshot`](../api/observability.md#metricssnapshot)**：每个事件循环独占一个缓存行对齐的指标槽位，仅由该循环线程写入（含 Main Loop 达到 `maxConnections` 拒连时的 `rejectedMaxConnections`，卸载任务的统计结果回投归属 Loop 登记）。调用 [`Server::metricsSnapshot()`](../api/net.md#server) 时聚合为线程安全的纯值快照，覆盖全部计数与实时水位（完整字段列表见 [`MetricsSnapshot`](../api/observability.md#metricssnapshot)）。
- **[`formatPrometheusMetrics`](../api/observability.md#formatprometheusmetrics) 与 [`MetricsHandler`](../api/observability.md#metricshandler)**：零 JSON 依赖地将 [`MetricsSnapshot`](../api/observability.md#metricssnapshot) 格式化为 Prometheus 0.0.4 纯文本格式（内容类型 [`kPrometheusContentType`](../api/observability.md#kprometheuscontenttype)），可直接作为路由处理器挂在 `/metrics` 上。
- **构建元信息**：[`buildInfo`](../api/net.md#buildinfo-1) 与 [`formatBuildInfo`](../api/net.md#formatbuildinfo) 返回编译期注入的 [`BuildInfo`](../api/net.md#buildinfo)，压测预检脚本依赖其中的 `sanitizers` 标记防止误测插桩二进制。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/build_info.h"
#include "httpserver/metrics/metrics_handler.h"
#include "httpserver/net/server.h"

bool exposeMetrics(httpserver::Server& server) {
```

</details>

```cpp
    const httpserver::BuildInfo info = httpserver::buildInfo();
    (void)info;

    return server.Get("/metrics", httpserver::MetricsHandler(server));
}
```

### 下一步

至此你已完整走完框架的全部核心概念。接下来可以按需查阅[任务指南](../guides/enable-https.md)或直接检索 [API 与 CLI Reference](../api/net.md)。

# Reference：异步日志与运行期指标

本页记录 RAII 双缓冲异步日志与单写者运行期指标 / Prometheus 文本格式处理器的全部公开导出。

---

## LogLevel

```cpp signature
#include "httpserver/log/async_logger.h"

enum class LogLevel : std::uint8_t {
    kDebug = 0,
    kInfo = 1,
    kWarn = 2,
    kError = 3,
    kOff = 4,
};
```

日志级别枚举，按严重程度递增；设为 `kOff` 时屏蔽全部输出。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## logLevelToString

```cpp signature
#include "httpserver/log/async_logger.h"

std::string_view logLevelToString(LogLevel level) noexcept;
```

返回 `LogLevel` 对应的大写级别标签视图（如 `"INFO"`、`"WARN"`）。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## parseLogLevel

```cpp signature
#include "httpserver/log/async_logger.h"

std::optional<LogLevel> parseLogLevel(std::string_view text) noexcept;
```

大小写不敏感解析 `"debug"`、`"info"`、`"warn"`、`"error"`、`"off"` 为 `LogLevel`；无效输入返回 `std::nullopt`。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## sanitizeLogField

```cpp signature
#include "httpserver/log/async_logger.h"

std::string sanitizeLogField(std::string_view input);
```

转义 `\r`、`\n` 并将其他 ASCII 控制字符（含 `\0`）替换为空格，防止来自不可信请求字段的多行日志注入。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## LogMode

```cpp signature
#include "httpserver/log/async_logger.h"

enum class LogMode : std::uint8_t {
    kAsync,
    kSyncStderr,
};
```

`AsyncLogger` 运行模式：`kAsync` 为默认后台双缓冲刷盘模式；`kSyncStderr` 为无后台线程的同步测试模式，便于单元测试确定性断言。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## AsyncLoggerConfig

```cpp signature
#include "httpserver/log/async_logger.h"

struct AsyncLoggerConfig {
    LogMode mode = LogMode::kAsync;
    LogLevel minLevel = LogLevel::kInfo;
    std::string filePath;
    std::size_t bufferSize = 1024 * 1024;
    std::size_t maxPendingBuffers = 16;
    std::chrono::milliseconds flushInterval{1000};
    std::size_t maxLineBytes = 4096;
    std::chrono::milliseconds errorAlertInterval{5000};
    bool useLocalTime = false;
};
```

`AsyncLogger` 的初始化配置。`filePath` 为空时输出到 `stderr`，非空时以追加模式写入指定文件（不做文件轮转）；单行超过 `maxLineBytes` 会执行硬截断。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## AsyncLogger

```cpp signature
#include "httpserver/log/async_logger.h"

class AsyncLogger {
public:
    explicit AsyncLogger(AsyncLoggerConfig config = {});
    ~AsyncLogger();

    [[nodiscard]] bool start(std::string* errorOut = nullptr);
    void stop() noexcept;

    bool shouldLog(LogLevel level) const noexcept;
    void setLevel(LogLevel level) noexcept;
    LogLevel level() const noexcept;

    void log(LogLevel level, std::string_view message) noexcept;
    void debug(std::string_view message) noexcept;
    void info(std::string_view message) noexcept;
    void warn(std::string_view message) noexcept;
    void error(std::string_view message) noexcept;

    std::uint64_t totalDroppedLogs() const noexcept;
};
```

显式 RAII 双缓冲有界丢弃异步日志器（无全局单例），不可拷贝、不可移动。

- **`start(errorOut)`**：校验配置、打开目标文件（若配置了 `filePath`）并拉起刷盘线程；失败返回 `false`。
- **`log()` / `debug()` / `info()` / `warn()` / `error()`**：线程安全、永不阻塞；待刷队列满时立即丢弃并累加严格单调的 `totalDroppedLogs()`。
- **`stop()`**：线程安全、幂等，刷尽剩余缓冲并 `join()` 刷盘线程。必须在全部 Sub Loop、Main Loop 与 Worker Pool 退出后再调用。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。

---

## MetricsSnapshot

```cpp signature
#include "httpserver/metrics/metrics.h"

struct MetricsSnapshot {
    std::uint64_t totalRequests = 0;
    std::uint64_t totalBytesIn = 0;
    std::uint64_t totalBytesOut = 0;
    std::uint64_t status2xx = 0;
    std::uint64_t status3xx = 0;
    std::uint64_t status4xx = 0;
    std::uint64_t status5xx = 0;
    std::uint64_t handshakeTimeouts = 0;
    std::uint64_t headerTimeouts = 0;
    std::uint64_t bodyTimeouts = 0;
    std::uint64_t idleTimeouts = 0;
    std::uint64_t writeStallTimeouts = 0;
    std::uint64_t workerTimeouts = 0;
    std::uint64_t rejected503 = 0;
    std::uint64_t rejectedMaxConnections = 0;
    std::uint64_t emfileBackoffs = 0;
    std::uint64_t activeConnections = 0;
    std::uint64_t outstandingWorkerTasks = 0;
    std::uint64_t activeSessions = 0;
    std::uint64_t totalDroppedLogs = 0;
    std::uint64_t uptimeMs = 0;
};
```

由 `Server::metricsSnapshot()` 聚合产出的纯值运行期指标快照，可自由跨线程拷贝。包含按循环聚合的单调计数器（含 Main Loop 满载拒连计数 `rejectedMaxConnections`）、实时水位 gauge（`activeConnections`、`outstandingWorkerTasks`、`activeSessions`）、丢弃日志总数与运行时长 `uptimeMs`。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

---

## formatPrometheusMetrics

```cpp signature
#include "httpserver/metrics/metrics.h"

std::string formatPrometheusMetrics(const MetricsSnapshot& snapshot);
```

将 `MetricsSnapshot` 序列化为标准 Prometheus 0.0.4 纯文本暴露格式（含 `httpserver_rejected_max_connections_total` 等全部计数器与 gauge），零 JSON 依赖。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

---

## kPrometheusContentType

```cpp signature
#include "httpserver/metrics/metrics_handler.h"

inline constexpr std::string_view kPrometheusContentType =
    "text/plain; version=0.0.4; charset=utf-8";
```

Prometheus 0.0.4 文本指标响应所使用的 `Content-Type` 常量。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

---

## MetricsHandler

```cpp signature
#include "httpserver/metrics/metrics_handler.h"

class MetricsHandler {
public:
    using SnapshotProvider = std::function<MetricsSnapshot()>;

    explicit MetricsHandler(const Server& server);
    explicit MetricsHandler(SnapshotProvider provider);

    void operator()(RequestContext& ctx) const;
};
```

可选的零 JSON 依赖 Prometheus 指标路由处理器。可直接绑定到 `Server` 实例或自定义 `SnapshotProvider` 回调，将 `formatPrometheusMetrics()` 输出写入 `200 OK` 响应并设置 `kPrometheusContentType`。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

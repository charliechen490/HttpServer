# Reference：网络核心、信号桥接与构建信息

本页记录网络运行时、用户态缓冲、信号桥接与构建元信息的全部公开导出。

---

## Server

```cpp signature
#include "httpserver/net/server.h"

class Server {
public:
    explicit Server(ServerConfig config = {});
    ~Server();

    [[nodiscard]] bool addRoute(HttpMethod method,
                                std::string_view pattern,
                                Handler handler,
                                ExecMode execMode = ExecMode::kIoLoop,
                                std::string* errorOut = nullptr);
    [[nodiscard]] bool Get(std::string_view pattern, Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Head(std::string_view pattern, Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Post(std::string_view pattern, Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Put(std::string_view pattern, Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Delete(std::string_view pattern, Handler handler,
                              ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Options(std::string_view pattern, Handler handler,
                               ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Patch(std::string_view pattern, Handler handler,
                             ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);

    [[nodiscard]] bool use(std::shared_ptr<Middleware> middleware);
    [[nodiscard]] bool use(MiddlewareFn fn);

    [[nodiscard]] bool start(std::string* errorOut = nullptr);
    void stop() noexcept;
    void wait();

    std::uint16_t boundPort() const noexcept;
    std::size_t activeConnections() const noexcept;
    MetricsSnapshot metricsSnapshot() const noexcept;
};
```

HTTP/HTTPS 服务顶层宿主，不可拷贝、不可移动。

- **配置期方法**：`addRoute()`、`Get()`、`Head()`、`Post()`、`Put()`、`Delete()`、`Options()`、`Patch()` 与 `use()` 必须在 `start()` 之前调用；服务冻结或参数非法时返回 `false`，可选通过 `errorOut` 输出原因。
- **`start()`**：先校验 `ServerConfig` 跨层不变量、进程 `RLIMIT_NOFILE`、路由与中间件配置，随后初始化可选 `TlsContext` 与各事件循环并同步绑定监听套接字，确认就绪后在拉起线程前冻结路由树与中间件链，最后启动可选 Worker Pool、Sub Loop 与 Main Loop。失败时返回 `false` 并可通过可选 `errorOut` 输出具体原因；成功返回 `true` 后 `boundPort()` 立即返回实际监听端口。
- **`stop()` / `wait()`**：`stop()` 线程安全、幂等且异步，立即触发 Drain Window；`wait()` 必须由外部生命周期线程调用，依次等待 Worker Pool、Sub Loop 与 Main Loop 全部 `join()`，并发调用均会阻塞直至所有后台线程完全回收。
- **`activeConnections()` / `metricsSnapshot()`**：线程安全读取当前活跃 Connection 数与完整运行期指标快照。

相关概念：[Server 生命周期与启动前冻结](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)、[Drain Window 与三阶段非阻塞优雅停机](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)。

---

## ServerConfig

```cpp signature
#include "httpserver/net/types.h"

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::size_t ioThreads = 0;
    std::size_t workerThreads = 0;
    std::size_t maxOutstandingTasks = 1024;
    int listenBacklog = 1024;
    std::size_t maxConnections = 10000;
    std::size_t reservedFds = 64;
    std::size_t perRoundAcceptBudget = 64;
    std::size_t perRoundReadBudget = 65536;
    std::size_t perRoundWriteBudget = 65536;
    std::size_t readHighWaterMark = 256 * 1024;
    std::size_t readLowWaterMark = 128 * 1024;
    std::size_t maxAppInputBytes = 1024 * 1024;
    std::size_t maxWriteBufferBytes = 4 * 1024 * 1024;
    std::chrono::milliseconds acceptBackoff{50};
    std::chrono::milliseconds drainTimeout{5000};
    std::chrono::milliseconds handshakeTimeout{10000};
    std::chrono::milliseconds headerTimeout{10000};
    std::chrono::milliseconds bodyTimeout{30000};
    std::chrono::milliseconds idleTimeout{60000};
    std::chrono::milliseconds shutdownTimeout{5000};
    std::chrono::milliseconds writeStallTimeout{15000};
    std::chrono::milliseconds workerTimeout{30000};
    HttpParserLimits parserLimits{};
    std::optional<TlsConfig> tls;
    std::shared_ptr<AsyncLogger> logger;
    std::shared_ptr<SessionManager> sessionManager;
};
```

`Server` 的全部运行期参数聚合结构。

- **线程与接入**：`ioThreads == 0` 运行单循环模式，`> 0` 启动对应数量的 Sub Loop；`workerThreads > 0` 启用 Worker Pool 并受 `maxOutstandingTasks`（Offload Quota）约束；`port == 0` 由内核分配临时端口。Main Loop 对新接入的客户端 Connection 套接字默认启用 `TCP_NODELAY`，避免短连接、TLS 握手/关闭告警及 `100 Continue` 等小包写出触发 Nagle 延迟合并。
- **流控与阈值校验**：`Server::start()` 在启动期 Fail-Fast 校验 `listenBacklog > 0`、`acceptBackoff > 0`、全部超时配置均非负（`>= 0`）、`maxRequestLineBytes < maxHeaderBytes`、`readLowWaterMark <= readHighWaterMark`、`RLIMIT_NOFILE >= maxConnections + reservedFds`，并在明文模式下校验 `maxHeaderBytes <= readHighWaterMark <= maxAppInputBytes`（启用 `tls` 时额外计入 `kTlsRecordHeadroom`：`maxHeaderBytes + kTlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`）。
- **超时**：涵盖握手（`handshakeTimeout`）、请求头（`headerTimeout`）、请求体（`bodyTimeout`）、空闲（`idleTimeout`）、关闭（`shutdownTimeout`）、写停滞（`writeStallTimeout`）、Drain Window（`drainTimeout`）与端到端卸载（`workerTimeout`）；均要求 `>= 0`，传 `0` 表示禁用对应阶段超时或立即截止（负数在启动期直接拒绝）。
- **可选组件**：`tls` 启用 HTTPS；`logger` 关联最外层 `AsyncLogger`，既用于统计 `totalDroppedLogs`，也用于在中间件或路由抛出未捕获异常返回 `500` 时记录 `ERROR` 诊断日志；`sessionManager` 挂入 Main Loop 定时增量清理。

相关概念：[Main Loop 与 Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)、[用户态 Buffer、单轮预算与背压](../learn/03-transport-and-tls.md#user-space-buffer)。

---

## ConnId

```cpp signature
#include "httpserver/net/types.h"

using ConnId = std::uint64_t;
```

由 Main Loop 分配的单调递增、永不复用的 64 位连接唯一标识符，用于隔离 `epoll` 残留事件、fd 复用 ABA 与跨线程迟到回调。

相关概念：[Connection 与 ConnId](../learn/01-overview-and-reactor.md#connection-and-connid)。

---

## kInvalidConnId

```cpp signature
#include "httpserver/net/types.h"

inline constexpr ConnId kInvalidConnId = 0;
```

表示无效或未分配的 `ConnId` 哨兵值（`0`）。

相关概念：[Connection 与 ConnId](../learn/01-overview-and-reactor.md#connection-and-connid)。

---

## kListenFdSentinelId

```cpp signature
#include "httpserver/net/types.h"

inline constexpr ConnId kListenFdSentinelId = 1;
```

Main Loop `epoll` 中用于标识监听套接字的保留哨兵 ID（`1`）。

相关概念：[Connection 与 ConnId](../learn/01-overview-and-reactor.md#connection-and-connid)。

---

## kWakeupFdSentinelId

```cpp signature
#include "httpserver/net/types.h"

inline constexpr ConnId kWakeupFdSentinelId = 2;
```

事件循环 `epoll` 中用于标识跨线程唤醒 `eventfd` 的保留哨兵 ID（`2`）。

相关概念：[Connection 与 ConnId](../learn/01-overview-and-reactor.md#connection-and-connid)。

---

## kFirstConnId

```cpp signature
#include "httpserver/net/types.h"

inline constexpr ConnId kFirstConnId = 1024;
```

第一个分配给客户端 Connection 的起始 `ConnId`（`1024`），与低位保留哨兵 ID 隔离。

相关概念：[Connection 与 ConnId](../learn/01-overview-and-reactor.md#connection-and-connid)。

---

## Buffer

```cpp signature
#include "httpserver/net/buffer.h"

class Buffer {
public:
    static constexpr std::size_t kInitialSize = 4096;
    static constexpr std::size_t kShrinkThreshold = 65536;
    static constexpr std::size_t kReadvExtraBufSize = 65536;

    Buffer() noexcept = default;
    explicit Buffer(std::size_t initialSize);

    std::size_t readableBytes() const noexcept;
    std::size_t writableBytes() const noexcept;
    std::size_t prependableBytes() const noexcept;
    std::size_t capacity() const noexcept;
    std::size_t size() const noexcept;
    bool empty() const noexcept;

    std::string_view readableView() const noexcept;

    void append(const char* data, std::size_t len);
    void append(std::string_view data);

    void retrieve(std::size_t len) noexcept;
    void retrieveAll() noexcept;

    void ensureWritableBytes(std::size_t len);
    char* writableData() noexcept;
    void commitWrite(std::size_t len) noexcept;
    void swap(Buffer& other) noexcept;

    ReadFdResult readFd(int fd, std::size_t maxBytes);
};
```

连续字节缓冲区，严格区分可写区大小 `size()` 与底层容量 `capacity()`，不含固定 prepend 区。

- **惰性分配**：默认构造 `Buffer()` 不分配堆内存（`size() == 0`、`capacity() == 0`、`writableData() == nullptr`），首次写入或读取到非零字节时按至少 `kInitialSize`（4 KiB）分配；`Buffer(initialSize)` 按显式指定大小预分配。
- **`readableView()`**：临时只读视图；任何修改方法（`append`、`retrieve`、`retrieveAll`、`ensureWritableBytes`、`commitWrite`、`readFd`、`swap`）都会使此前借用的视图失效。
- **直接可写切片**：`ensureWritableBytes(len)` 保证至少 `len` 字节连续可写空间后，可通过 `writableData()` 直接写入目标区间并调用 `commitWrite(written)` 推进写游标（越界长度会被安全截断至 `writableBytes()`），消除额外中转拷贝。
- **自动前移与缩容**：空间不足时优先复用前段空闲区；`retrieve()` / `retrieveAll()` 读空且容量超过 `kShrinkThreshold`（64 KiB）时通过 `swap` 归还堆内存。
- **`readFd(fd, maxBytes)`**：使用 64 KiB 栈上辅助缓冲执行有界 `readv()`；`maxBytes == 0` 时直接返回 `ReadFdResult{.budgetZero = true}`，不触发系统调用；空缓冲遇到 `EAGAIN` 或直接 EOF 时不触发堆分配。

相关概念：[用户态 Buffer、单轮预算与背压](../learn/03-transport-and-tls.md#user-space-buffer)。

---

## ReadFdResult

```cpp signature
#include "httpserver/net/buffer.h"

struct ReadFdResult {
    std::size_t bytesRead = 0;
    bool eof = false;
    bool budgetZero = false;
    int err = 0;
};
```

`Buffer::readFd()` 的结构化返回结果。

- `bytesRead`：本次实际读入缓冲的字节数。
- `eof`：对端关闭写端（`readv` 返回 `0`）时为 `true`。
- `budgetZero`：调用方传入 `maxBytes == 0` 时为 `true`（未执行 `readv`）。
- `err`：发生错误时保存的 `errno`（如 `EAGAIN` 或真实 socket 错误）。

相关概念：[用户态 Buffer、单轮预算与背压](../learn/03-transport-and-tls.md#user-space-buffer)。

---

<a id="ksignalfdsentinelid"></a>

## SignalBridge

```cpp signature
#include "httpserver/net/signal_bridge.h"

class SignalBridge {
public:
    SignalBridge() noexcept = default;
    ~SignalBridge() noexcept;

    [[nodiscard]] bool init() noexcept;

    bool valid() const noexcept;
    int readFd() const noexcept;
    int writeFd() const noexcept;

    static void writeSignalByte(int writeFd, int signum) noexcept;
    void notify(int signum = 0) const noexcept;
    bool drain(int* outSignum = nullptr) noexcept;
    SignalWaitResult wait(std::chrono::milliseconds timeout = std::chrono::milliseconds{-1},
                          int* outSignum = nullptr) noexcept;
    void stop() noexcept;
    void close() noexcept;
};
```

基于 `pipe2(O_NONBLOCK | O_CLOEXEC)` 的可选应用层自管道信号桥接，不可拷贝、不可移动。

- **`init()`**：创建非阻塞 `CLOEXEC` 管道；已初始化或系统调用失败时返回 `false`。
- **`writeSignalByte()` / `notify()`**：严格异步信号安全，保留 `errno`，可在 POSIX 信号处理函数中直接调用。
- **`wait(timeout, outSignum)`**：阻塞等待信号到达、`stop()` 调用或超时（负超时表示无限等待）。
- **生命周期约束**：调用 `close()` 或析构前，调用方必须先卸载引用该实例或其 `writeFd()` 的所有信号处理器，且不得与正在执行的 `wait()` 竞争。

相关概念：[Drain Window 与三阶段非阻塞优雅停机](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)。

---

## SignalWaitResult

```cpp signature
#include "httpserver/net/signal_bridge.h"

enum class SignalWaitResult : std::uint8_t {
    kSignaled,
    kTimeout,
    kClosed,
};
```

`SignalBridge::wait()` 的等待结果枚举：`kSignaled` 表示收到信号字节，`kTimeout` 表示等待超时，`kClosed` 表示桥接已停止或未初始化。

相关概念：[Drain Window 与三阶段非阻塞优雅停机](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)。

---

## BuildInfo

```cpp signature
#include "httpserver/build_info.h"

struct BuildInfo {
    std::string_view projectName;
    std::string_view projectVersion;
    std::string_view buildType;
    std::string_view compilerId;
    std::string_view compilerVersion;
    std::string_view sanitizers;
};
```

编译期注入的框架构建元数据视图，所有字段指向静态只读字符串，永不悬空。`sanitizers` 在 Release 构建下为 `"none"`，在 Sanitizer 构建下记录启用的检测器名称。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

---

## buildInfo

```cpp signature
#include "httpserver/build_info.h"

BuildInfo buildInfo() noexcept;
```

返回当前链接的 `httpserver::core` 编译期元信息结构 `BuildInfo`，无异常、无分配。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

---

## formatBuildInfo

```cpp signature
#include "httpserver/build_info.h"

std::string formatBuildInfo();
```

将 `BuildInfo` 与运行期 OpenSSL 版本格式化为单行文本（供 `httpserver_demo --version` 与压测预检脚本校验使用）。

相关概念：[单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)。

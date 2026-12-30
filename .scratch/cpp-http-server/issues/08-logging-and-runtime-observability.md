# 高并发日志架构与运行期可观测性设计

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 03
Blocking-Links: [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md)

## Question

结合 [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md) 确定的主从 Reactor、可选 Worker Pool 与外部线程三阶段停机销毁屏障，敲定框架的高并发日志与运行期指标设计：

1. **日志模型与停机落盘契约**：首版采用同步轻量日志还是自研双缓冲异步线程安全日志（多线程前端低锁写入 + 后台单线程刷盘）？若引入后台刷盘线程，它如何接入三阶段停机销毁屏障（在所有 Loop 与 Worker 均完成退出后再最后刷盘并 `join()`，坚持零 `detach()`）以及背压/丢日志策略如何设定？
2. **运行期并发指标统计与导出**：核心指标（活跃连接数、累计请求/QPS、各维度超时次数、`maxOutstandingTasks` 卸载配额水位、`503` 拒载数、`EMFILE`/`ENFILE` 退避次数）采用全局原子计数器还是“每 Loop 局部计数 + 定时/查询聚合”？以何种 C++ 接口（如只读快照结构体或内置只读状态端点）暴露，并保证在 TSan 下零数据竞争？

## Answer

经首轮深度收敛与并发边界复核，高并发异步日志与运行期可观测性架构契约如下（本票据不新增 `GLOSSARY.md` 条目与 ADR）：

1. **自研双缓冲异步日志（`AsyncLogger`）、有界丢弃背压与最外层停机屏障**：
   - **双缓冲前后端解耦 + 单测同步模式**：前端多线程共享 `std::mutex` + `currentBuffer_` / `nextBuffer_`（默认单块 `1 MiB`）+ `pendingBuffers_` 队列；后台单刷盘线程通过 `std::condition_variable` 等待（每 `flushInterval = 1s` 或缓冲写满唤醒），锁内仅做 O(1) 指针交换、锁外批量写盘；同时提供同步直写 `stderr` 模式便于 GoogleTest 单测确定性断言。
   - **单条长度硬截断与缓冲回收封顶**：单条日志设硬截断上限（默认 `4 KiB` / `8 KiB`，超长截断并补 `...\n`），确保任何单条消息严格小于 `1 MiB` 块容量；后台写盘结束后**最多仅保留 2 块空 buffer 复用**，其余历史积压块立即释放回堆，防突发流量后长期常驻 `16 MiB`。
   - **零阻塞满队列丢弃与双计数防回退**：待刷队列硬上限默认 `maxPendingBuffers = 16`（`16 MiB`）；满时前端绝不阻塞，立即丢弃新日志并同时递增单调原子 `totalDroppedLogs_`（供 `MetricsSnapshot`/Prometheus 严格单调不回退）与区间丢弃原子 `pendingDropped_`；后台恢复写盘时通过 **`pendingDropped_.exchange(0, std::memory_order_acq_rel)`** 一次性取出并清零补写 `[dropped N log lines]`（杜绝 `load + store(0)` 吞计数）。
   - **写盘短写与不可恢复错误处理**：写盘循环完整处理 `EINTR` 与 partial write；遇 `ENOSPC` / `EIO` 等不可恢复错误时绝不死循环重试，改为计入丢弃并节流向 `stderr` 输出告警。
   - **原子级别快路径、显式 RAII 与最外层停机 `join()` 屏障**：以 `std::atomic<LogLevel>`（`relaxed` 读）在格式化前过滤级别；采用显式 RAII 生命周期（位于 `Server` 外层，**绝不使用静态全局单例**防 `atexit()` 析构竞态）；停机位于三阶段屏障最外层——待 **Worker Pool**、全部 **Sub Loop** 与 **Main Loop** 均完成 `join()` 后再调用 `logger.stop()`（`stop()` 后任何迟到 `append()` 立即返回），刷完全部残留 `pendingBuffers_` 与非空 `currentBuffer_` 后 `join()` 刷盘线程（零 `detach()`）。

2. **日志格式、线程局部缓存、防注入与 `AccessLogMiddleware` 解耦**：
   - **结构化单行与合并 `thread_local` 缓存**：单行格式 `[YYYY-MM-DD HH:MM:SS.mmm] [LEVEL] [tid] msg`；将 Linux 线程 ID（`syscall(SYS_gettid)`）与基于 POSIX `gmtime_r`/`localtime_r` 的秒级时间字符串缓存在**同一个 `thread_local` 结构体**内，免除每条日志重复系统调用与秒级格式化。
   - **防日志注入**：对进入日志的外部可控字段（如请求路径、User-Agent 等）统一清洗/替换 `\r`、`\n` 控制字符，防止伪造多行日志条目。
   - **输出目标与 Access Log 解耦**：首版仅支持输出至 `stderr` 或单个指定文件路径（追加写），不做框架内文件轮转与压缩（交由 Linux `logrotate` / Docker 日志采集）；访问日志解耦为可选全局洋葱中间件 **`AccessLogMiddleware`**（栈上 `steady_clock::now()` 跨越 `next()` 记录 method、path、status、latency_ms），高并发压测时可关闭。

3. **每 Loop 单写者 `relaxed` 累加计数 + 独立缓存行实时水位**：
   - **固定槽位 `alignas(64) LoopMetrics` + 严格单写者红线**：`Server::start()` 前按 `ioThreads + 1` 一次性分配 `alignas(64) LoopMetrics` 数组且运行期**绝不 `resize`**；存放高频单调累加指标（`totalRequests`、`totalBytesIn`、`totalBytesOut`、状态码分桶 `2xx`/`3xx`/`4xx`/`5xx`、各维度超时 `handshake`/`header`/`body`/`idle`/`writeStall`/`worker`、`rejected503`、`emfileBackoffs`）。归属 `EventLoop` 作为唯一写者执行 **`counter.store(counter.load(relaxed) + 1, relaxed)`**（既在 C++17 原子模型与 TSan 下零数据竞争，又避开多核 `LOCK XADD` 总线开销与伪共享）；**严守单写者前提**：即使业务卸载到 **Worker Pool**，所有 `LoopMetrics` 累加项（含请求数、状态码分桶、超时与 `503`）也必须在结果回投至归属 **Sub Loop** 登记响应时再更新，严禁 Worker 线程直接写任何 `LoopMetrics` 槽位。外部查询通过 `load(relaxed)` 对各槽位求和聚合。
   - **全局实时瞬态指标独立对齐**：`activeConnections`、`outstandingWorkerTasks`、`activeSessions`、`totalDroppedLogs` 各自使用独立 `alignas(64)` 缓存行隔离，避免与高频计数器产生伪共享；指标结构由 `Server` 持有，生命周期覆盖所有 Loop 与 Worker 线程直至全员 `join()`。

4. **运行期指标导出与零外部依赖红线**：
   - **C++ 只读快照 API**：提供 `MetricsSnapshot Server::metricsSnapshot() const` 返回纯值类型只读结构体（聚合全部 Loop 计数、实时水位与 `uptimeMs`）。
   - **可选零依赖 `MetricsHandler`（固定 Prometheus 纯文本格式）**：不强制默认开启公开端口，提供可选 **`MetricsHandler`** 供业务按需挂载（如 `/metrics`），固定输出轻量 Prometheus 纯文本格式（`Content-Type: text/plain; version=0.0.4; charset=utf-8`），不同时维护 JSON 序列化，彻底守住框架核心**零 `nlohmann/json` 依赖**边界。

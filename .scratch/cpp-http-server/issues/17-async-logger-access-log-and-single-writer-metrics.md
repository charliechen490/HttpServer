# 17: 双缓冲异步日志、AccessLogMiddleware 与单写者运行期指标

**What to build:** 交付高并发双缓冲异步日志系统、解耦的访问日志中间件、缓存行隔离的单写者 per-Loop 指标统计、`Server::metricsSnapshot()` 只读 API 以及零 JSON 依赖的 Prometheus 纯文本 `MetricsHandler`。

**Blocked by:** 16: 只读冻结 Segment Trie 路由树、无异常洋葱中间件与合规 CORS

**Status:** ready-for-agent

- [ ] 自研双缓冲 `AsyncLogger`（默认 `1 MiB` 块、`maxPendingBuffers = 16`、`flushInterval = 1s`、单条硬截断 `4–8 KiB`、写盘后最多复用 `2` 块空缓冲余量归堆）满队时零阻塞丢弃新日志，同时递增单调原子 `totalDroppedLogs_` 并通过 `pendingDropped_.exchange(0, acq_rel)` 一次性取出补写 `[dropped N log lines]`；写盘循环完整处理 `EINTR` 与部分写，不可恢复写盘错误（通过真实写入 `/dev/full` 触发 `ENOSPC` 验证）计入丢弃并节流向 `stderr` 告警；提供原子 `LogLevel` 预过滤、合并 `SYS_gettid` 与秒级 POSIX 时间的 `thread_local` 缓存、外部可控字段 `\r`/`\n` 注入清洗、显式 RAII 非单例生命周期及供单测断言的同步 `stderr` 模式。
- [ ] 可选全局 `AccessLogMiddleware` 在 `next()` 前后以 `steady_clock` 计算耗时并输出清洗后的访问日志（与核心 I/O 路径解耦）；服务端启动日志输出编译期构建元信息。
- [ ] `Server::start()` 前按 `ioThreads + 1` 一次性定长分配 `alignas(64) LoopMetrics` 数组（运行期绝不 `resize`），高频单调计数（请求数、收发字节、状态码分桶、各维度超时、`503` 拒载、`EMFILE` 退避）严守归属 Loop 单写者 `store(load(relaxed) + 1, relaxed)`；全局实时水位（`activeConnections`、`outstandingWorkerTasks`、`activeSessions`、`totalDroppedLogs`）各自独立 `alignas(64)` 对齐隔离伪共享。
- [ ] 提供纯值类型 `Server::metricsSnapshot() const` 及可选、固定输出 `text/plain; version=0.0.4; charset=utf-8` 的零 JSON 依赖 `MetricsHandler`。
- [ ] `unit` 与多线程 `integration` 测试覆盖满队丢弃与双计数、`/dev/full` 错误处理、日志注入清洗、单测同步模式以及高并发 `metricsSnapshot()` 读取与累加，全部通过 `asan-ubsan` 与 `tsan`。

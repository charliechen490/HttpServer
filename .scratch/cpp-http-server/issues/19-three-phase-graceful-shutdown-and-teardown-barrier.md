# 19: 三阶段优雅停机、Drain Window 与最外层销毁屏障

**What to build:** 交付零 `detach()` 的确定性三阶段优雅停机机制，将有界 **Drain Window** 与线程回收阶段严格分离，贯通停机期的 HTTP/TLS 准入截断、可选应用层 `pipe2` 信号桥接，以及位于最外层的 `AsyncLogger` 最终刷盘与 `join()` 屏障。

**Blocked by:** 18: Worker Pool 混合卸载、有界 Offload Quota 与单飞 Pipelining

**Status:** done

- [x] `Server::stop()` 线程安全、幂等且异步；可选 `pipe2(O_NONBLOCK | O_CLOEXEC)` 自管道信号桥接由应用层独立管理生命周期，与核心 `Server` 解耦。
- [x] **Main Loop** 首次处理停止请求时先发布共享停机状态与唯一绝对 `drainDeadline`（默认 `+5s`，重复 `stop()` 不延长，单连接关闭期限不晚于 `drainDeadline`），再关闭监听描述符、取消退避定时器并广播通知各 Loop 与 **Worker Pool**。
- [x] **Sub Loop** 每次接管待处理描述符（若已进入停机则只回收 `UniqueFd` 与配额）及每次解析/派发下一请求前均检查共享停机状态；停机期绝不发送 `100 Continue`，未开始解析的缓冲流水线请求待已准入响应排空后关闭，已开始解析但未派发的半截请求统一返 `503`（受 `4 MiB` 与 `drainDeadline` 约束）；**Worker Pool** 在队列锁内关闭新提交并按 `drainDeadline` 停领新任务、丢弃未开始任务并归还 **Offload Quota**。
- [x] **Drain Window** 到期后各 Loop 按四步同步关闭残留连接使 **ConnId** 失效，但保留 `EventLoop` 与 `eventfd` 用于接收并丢弃迟到结果；外部生命周期管理线程在 Loop 仍存活期间 `join()` **Worker Pool**（绝不阻塞任何 `EventLoop`、绝不 `detach()`），随后投递最终控制命令驱动各 Loop 消费/丢弃全部剩余结果并归还全部配额，再由归属线程注销关闭 `eventfd` 并退出，最后 `join()` 全部 **Sub Loop** 与 **Main Loop**，最外层再调用 `AsyncLogger` 停止、刷盘并 `join()`。
- [x] 单 Loop（`ioThreads == 0`）与多 **Sub Loop** 真实 loopback `integration` 测试使用短可配置 **Drain Window**（如 `300ms`）+ `std::promise`/`std::future` 同步点确认慢 Handler 已启动后再触发 `stop()`，验证网络准时关闭、迟到结果被丢弃、停机前断言 `activeConnections == 0` 与 `outstandingWorkerTasks == 0`、日志完整落盘且全员 `join()`，全部通过 `asan-ubsan` 与 `tsan`。

## Comments

- 新增独立解耦的应用层自管道信号桥接 `SignalBridge`（`include/httpserver/net/signal_bridge.h` + `src/net/signal_bridge.cpp`），底层采用 `pipe2(O_NONBLOCK | O_CLOEXEC)`，公共头零 Linux 头泄露；提供保留 `errno` 的异步信号安全写入入口 `writeSignalByte()` / `notify()`、`drain()`、`wait()` 与不竞争关闭 `poll` 描述符的 `stop()`。
- 审计并修复 `Connection::processAppInput()` 与 `Connection::onServerDrain()`：
  - 在 `ParseStatus::kNeedMoreData` 分支先更新 `requestInProgress_` 并检查 `loop_.isDraining()`，停机期绝不发送 `100 Continue`，已开始解析但未派发的半截请求返 `503`（受 `4 MiB` 与 `drainDeadline` 约束）；
  - 在 `ParseStatus::kComplete` 完成重置后、`ExecMode` 派发前重查 `loop_.isDraining()`，防止停机竞态期间新派发请求；
  - `onServerDrain()` 在无 `requestInProgress_` 且未解析请求行时，若出站队列非空或存在未解析流水线缓冲数据（`appInputBuffer_` / `wireInputBuffer_`），走 `beginGracefulClose()` 排空已准入响应并优雅关闭而不误返 `503` 且避免 TCP RST。
- 调整 `EventLoop::beginDrain()` 顺序，发布共享停机状态与不可延长 `drainDeadline` 后立即关闭 `listenFd` 并取消退避定时器，再通知 `WorkerPool` 与各 `SubLoop`；确认 `Server::wait()` 在 `stop()` 前/后调用（含 `workerThreads == 0` 与 `workerThreads > 0`）均先在 Loop 存活期间 `join()` `WorkerPool`，再投递 `requestFinalExit()` 消费/丢弃剩余结果并归还配额，最后依次 `join()` 各 Loop。
- 新增 `tests/unit/signal_bridge_test.cpp`（6 用例）与 `tests/integration/graceful_shutdown_test.cpp`（10 用例），覆盖单/多 Loop 短 `drainTimeout`（`300ms`）迟到结果丢弃与未开始任务丢弃、未解析流水线排空无 `503`（Worker 与 IoLoop 批次）、半截请求 `503` 与 `100 Continue` 抑制、并发重复 `stop()` 幂等且不延长截止时间、`SIGUSR1` 自管道桥接、最外层 `AsyncLogger` 落盘 `join()` 及 `wait()` 先于 `stop()` 调用。

# 19: 三阶段优雅停机、Drain Window 与最外层销毁屏障

**What to build:** 交付零 `detach()` 的确定性三阶段优雅停机机制，将有界 **Drain Window** 与线程回收阶段严格分离，贯通停机期的 HTTP/TLS 准入截断、可选应用层 `pipe2` 信号桥接，以及位于最外层的 `AsyncLogger` 最终刷盘与 `join()` 屏障。

**Blocked by:** 18: Worker Pool 混合卸载、有界 Offload Quota 与单飞 Pipelining

**Status:** ready-for-agent

- [ ] `Server::stop()` 线程安全、幂等且异步；可选 `pipe2(O_NONBLOCK | O_CLOEXEC)` 自管道信号桥接由应用层独立管理生命周期，与核心 `Server` 解耦。
- [ ] **Main Loop** 首次处理停止请求时先发布共享停机状态与唯一绝对 `drainDeadline`（默认 `+5s`，重复 `stop()` 不延长，单连接关闭期限不晚于 `drainDeadline`），再关闭监听描述符、取消退避定时器并广播通知各 Loop 与 **Worker Pool**。
- [ ] **Sub Loop** 每次接管待处理描述符（若已进入停机则只回收 `UniqueFd` 与配额）及每次解析/派发下一请求前均检查共享停机状态；停机期绝不发送 `100 Continue`，未开始解析的缓冲流水线请求待已准入响应排空后关闭，已开始解析但未派发的半截请求统一返 `503`（受 `4 MiB` 与 `drainDeadline` 约束）；**Worker Pool** 在队列锁内关闭新提交并按 `drainDeadline` 停领新任务、丢弃未开始任务并归还 **Offload Quota**。
- [ ] **Drain Window** 到期后各 Loop 按四步同步关闭残留连接使 **ConnId** 失效，但保留 `EventLoop` 与 `eventfd` 用于接收并丢弃迟到结果；外部生命周期管理线程在 Loop 仍存活期间 `join()` **Worker Pool**（绝不阻塞任何 `EventLoop`、绝不 `detach()`），随后投递最终控制命令驱动各 Loop 消费/丢弃全部剩余结果并归还全部配额，再由归属线程注销关闭 `eventfd` 并退出，最后 `join()` 全部 **Sub Loop** 与 **Main Loop**，最外层再调用 `AsyncLogger` 停止、刷盘并 `join()`。
- [ ] 单 Loop（`ioThreads == 0`）与多 **Sub Loop** 真实 loopback `integration` 测试使用短可配置 **Drain Window**（如 `300ms`）+ `std::promise`/`std::future` 同步点确认慢 Handler 已启动后再触发 `stop()`，验证网络准时关闭、迟到结果被丢弃、停机前断言 `activeConnections == 0` 与 `outstandingWorkerTasks == 0`、日志完整落盘且全员 `join()`，全部通过 `asan-ubsan` 与 `tsan`。

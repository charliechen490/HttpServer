# 18: Worker Pool 混合卸载、有界 Offload Quota 与单飞 Pipelining

**What to build:** 打通默认同步 I/O 与可选有界 **Worker Pool** 的混合执行模型，交付全局 **Offload Quota**、端到端 `workerTimeout`、整条洋葱链同栈卸载、协作式取消重绑定，以及明文与 TLS 下的单飞 Pipelining 解除后主动本地推进。

**Blocked by:** 14: OpenSSL 3 Memory BIO TlsTransport 与 TLS 1.2 / 1.3 HTTPS 端到端, 17: 双缓冲异步日志、AccessLogMiddleware 与单写者运行期指标

**Status:** ready-for-agent

- [ ] 启动期 `freeze()` 校验若 `workerThreads == 0` 且存在任何 `ExecMode::WorkerPool` 路由则立即 fail-fast（严禁静默降级至 I/O 线程）。
- [ ] 归属 **Sub Loop** 先无锁匹配路由判定 `ExecMode`；`ExecMode::WorkerPool` 路由申请全局 **Offload Quota**（`maxOutstandingTasks` 覆盖排队任务 + 运行中任务 + 待消费结果），独立保留序列化上下文（方法、版本、关闭判定），将 `RequestContext::isCancelled()` 重绑定至任务自持有的独立 `std::atomic<bool>`（绝不携带 **Connection** 裸指针），通过明确结构的 `WorkerTask` 将请求与整条全局洋葱链 + 匹配处理器以 `std::move` 移交 **Worker Pool** 同栈同步执行，完成后将 `WorkerResult` 按 **ConnId** 回投归属 Loop。
- [ ] **Offload Quota** 仅在任务启动前被丢弃或结果被归属 Loop 接收/丢弃后归还（连接提前断开或超时触发绝不提前释放仍在执行任务的名额）；所有卸载请求的 `LoopMetrics` 累加项仅在结果回投至归属 **Sub Loop** 登记响应时写入。
- [ ] 配额耗尽或端到端 `workerTimeout`（默认 `30s`，`0` 关闭，自 `TrySubmit` 成功起算至归属 Loop 接受结果，`now >= deadline` 时超时优先）通过统一有序发送队列返回 `503 Service Unavailable`（受 `4 MiB` 硬上限约束），并在提前断连或超时后置位协作式取消标志。
- [ ] 单飞卸载期间暂停 HTTP 请求解析与派发；响应按序登记解除单飞后，只要连接状态与背压允许，立即主动安排一次有预算的用户态接收缓冲与 TLS/BIO 本地推进。
- [ ] 真实 loopback `integration` 测试覆盖配额打满 `503`、`workerTimeout` 协作式取消与迟到结果安全丢弃，并验证客户端一次性发送慢卸载请求 A + 快请求 B 后保持静默时，明文 TCP 与 TLS 均能依序收齐 A 与 B 两个响应，全部通过 `asan-ubsan` 与 `tsan`。

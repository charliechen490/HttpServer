# Reactor 并发架构、线程归属模型与连接生命周期安全设计

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 01
Blocking-Links: [Linux epoll 事件触发、唤醒、定时器与连接关闭机制调研](./01-reactor-io-multiplexing-and-timers.md)

## Question

结合 [Linux epoll 事件触发、唤醒、定时器与连接关闭机制调研](./01-reactor-io-multiplexing-and-timers.md) 的纯 Linux 调研结论，敲定整个框架的高并发骨架与精确线程安全契约：

1. **主从 Reactor 拓扑与业务线程池边界**：Main `EventLoop`（负责 `accept` 与分发）+ Sub `EventLoop` 线程池（负责连接 I/O 与协议解析）之外，框架是否内置**业务计算工作线程池（Worker ThreadPool）**？若支持将耗时 Handler 卸载到计算线程池，请求/响应对象的跨线程所有权移交与结果回投原 I/O 线程发包的精确协议是什么？
2. **`EpollPoller` 契约、预算背压与跨线程唤醒**：具体 `EpollPoller`（默认 LT、`accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`、完整按需 `EPOLLOUT` 规则）下，单连接待发硬上限与每轮 `accept`/读/写处理预算如何配置？`EventLoop` 跨线程任务队列采用互斥队列 + `eventfd`（先读清零再锁内 `swap`，不做原子标记去重）时，停机如何确保投递者先停止再摘除关闭 `eventfd`？
3. **连接身份、生命周期与分态关闭机制**：基于 `epoll_event.data.u64 = connId`（控制 fd 用哨兵 ID），事件、定时器与跨线程回投任务统一按 `connId` 在归属 Loop 查表并持局部 `std::shared_ptr<Connection>`，关闭时按“失效 ID → 删定时项 → `EPOLL_CTL_DEL(nullptr)` → `close(fd)`”并区分半关闭（`EPOLLRDHUP` / `recv()==0` 读尽后摘 `EPOLLIN`/`EPOLLRDHUP`）与致命错误——确认是否彻底省去 `Channel*`、`tie()` 与整批延迟释放机制？
4. **单容器定时器与多线程优雅停机**：每个 Loop 使用单一 `std::multimap<Deadline, ConnId>`（连接存迭代器直删，基于 `steady_clock` + `epoll_wait` 毫秒向上取整）统一承载 TLS 握手超时与 Keep-Alive 空闲超时；收到退出信号（自管道 `pipe2` 通知 Main Loop）时，Acceptor、Sub `EventLoop`、工作线程池与在途连接如何按确定顺序优雅退出且零 `detach()` 野线程，并在优雅排空窗口到期后明确处置未开始的任务、仍在运行的超时任务和未发完的响应？

## Answer

经两轮访谈与条件复核，完整架构与线程安全契约收敛如下：

1. **主从 Reactor 拓扑与线程归属**：
   - **Main Loop** 专职 `accept4`，使用线程独占、**非原子**的 `nextSubLoopIndex_`（Round-Robin）与 `nextConnId_` 分发新连接并分配单调递增、永不复用的 64 位 **ConnId**。
   - 支持 `ioThreads == 0` 退化为单 `EventLoop` 同时承担 `accept` 与连接 I/O（便于确定性 GoogleTest 单测）。
   - 跨线程增减的全局 `activeConnections_` 使用原子计数；Main→Sub 在途未接管的 fd 统一由 RAII `UniqueFd` 持有，防停机或交接失败泄漏并同步维护连接配额。

2. **连接身份、所有权与四步同步销毁**（详见 [ADR-0001](../../../docs/adr/0001-connid-lookup-and-loop-confined-connection-ownership.md)）：
   - 彻底摒弃 `Channel*` 裸指针、`tie()` 锚定与整批延迟释放队列；`epoll_event.data.u64 = connId`（低位区间保留给 `listenFd`、`wakeupFd`、`signalFd` 等控制 fd 哨兵 ID）。
   - `std::shared_ptr<Connection>` 严格仅存在于归属 Loop 的连接表与当前事件栈帧中，外部线程绝不持有或捕获。
   - 关闭严格按四步执行：**连接表 `erase(connId)` 失效 ID → 删定时项 → `EPOLL_CTL_DEL(nullptr)` → `close(fd)`**；区分半关闭（`EPOLLRDHUP` / `recv() == 0` 读尽摘 `EPOLLIN`/`EPOLLRDHUP`）与致命错误（直关）。

3. **启动校验、每轮预算、背压硬上限与 `EMFILE`/`ENFILE` 防护**：
   - 启动期调用 `getrlimit(RLIMIT_NOFILE)` 校验 `maxConnections <= rlim_cur - reservedFds`（超限 **fail-fast**）。
   - 每轮 `accept` 预算（默认 `64`）按**每次 `accept4` 尝试次数**统计（含失败与超限拒载）；每轮单连接读/写预算默认各 `64 KiB`；单连接待发硬上限默认 `4 MiB`（超限关闭）。
   - 放弃 `idle-fd` 技巧：运行期遇 `EMFILE`/`ENFILE` 时临时摘除 `listenFd` 的 `EPOLLIN` 并挂短退避定时器（默认 `50ms`，可配）后重挂。
   - 入站缓冲区与请求体大小硬上限在后续缓冲/协议票据中配套落地，与写出停滞超时共同补齐 LT 模式下的公平性与资源保护。

4. **单连接单活跃定时项 + 多维超时条件**：
   - 每条 **Connection** 维护多个独立维度截止时间，归并取最早 `minDeadline` 写入归属 Loop 的单一 `std::multimap<Deadline, ConnId>`（单迭代器 O(log N) 更新）：
     - `handshakeTimeout`（默认 `10s`）、`headerTimeout`（默认 `10s`）、`bodyTimeout`（默认 `30s`）、`idleTimeout`（默认 `60s`）、`shutdownTimeout`（默认 `5s`）；
     - `writeStallTimeout`（默认 `15s`）：**待发数据总量从 0 变为非 0 时立即激活**（不等 `EAGAIN`），每次实际写出 `> 0` 字节滑动重置，总量归零时清除；
     - `workerTimeout`（默认 `30s`，支持 `0` 关闭）：**端到端期限**，从 `TrySubmit` 成功起算至归属 Loop 接受结果（覆盖排队 + 执行 + 回投待消费）。`now >= deadline` 时**超时优先**，仅负责连接与响应侧超时处置，不强杀 Worker，仍在执行的任务继续占用配额。
   - HTTP 状态码遵循 RFC 9110 §15.6：源站本地暂时过载或超时返回 `503 Service Unavailable`，内部故障返回 `500`，`504` 留给网关/代理等待上游超时。

5. **可选 Worker Pool 显式卸载、单飞推进与终止响应关闭规则**（详见 [ADR-0002](../../../docs/adr/0002-hybrid-io-worker-offload-and-nonblocking-three-phase-shutdown.md)）：
   - 默认轻量 Handler 在所属 I/O 线程同步执行（性能收益以基准测试实证）；耗时路由在注册期显式标记 `ExecMode::WorkerPool`；使用明确的 `WorkerTask` 与 `WorkerResult` 结构体（避免复杂类型擦除），请求/响应通过 `std::move` 独占移交。
   - 概念上严格区分：单飞期间**必须暂停 HTTP 请求解析与派发**；**是否暂停底层 socket 读取（`EPOLLIN`）**按明文/TLS 推进条件与入站缓冲上限决定。
   - **单飞解除后主动推进已有数据**：请求 A 响应按序登记后，只要连接状态与背压允许，立即安排一次有预算的用户态 `inputBuffer_` 或 TLS/BIO 处理，防止只恢复 `EPOLLIN` 遗漏已缓存数据导致后续请求卡死（参考 [OpenSSL `SSL_pending`](https://docs.openssl.org/3.0/man3/SSL_pending/)）。
   - 全局在途配额 `maxOutstandingTasks`（$N_{\text{排队}} + N_{\text{执行}} + N_{\text{待消费结果}} \le N_{\text{上限}}$）：提交成功即占名额，仅在未开始前被丢弃或结果被归属 Loop 接收/丢弃后才归还；连接早关或 `workerTimeout` 到期**不提前归还**仍在执行任务的名额。
   - **终止响应写出与关闭规则**（参考 RFC 9112 §9.6、§9.8）：`503` 与超时响应进入同一有序发送队列并受 `4 MiB` 硬上限约束（非直接 `close(fd)`）。明文发完尾响应后先执行 `shutdown(fd, SHUT_WR)`，在 `shutdownTimeout`（受 `drainDeadline` 封顶）期限内读弃至对端 EOF 再 `close(fd)`，避免未读流水线数据触发 RST 导致客户端丢失尾响应；TLS 按传输票推进 `close_notify`。

6. **停机入口、三阶段优雅停机与覆盖最后一次唤醒的销毁屏障**：
   - 核心提供线程安全、幂等、异步的 `Server::stop()`；可选 `pipe2(O_NONBLOCK | O_CLOEXEC)` 自管道信号桥接由应用层管理生命周期（确保信号处理器不再写入自管道后再释放）。
   - **停准入以 Main 发布共享状态为界**：Main 首次处理 `stop()` 时先发布共享停机状态与唯一绝对 `drainDeadline`（默认 `+5s`，重复 `stop()` 不延长，单连接关闭期限不晚于 `drainDeadline`），再关闭 `listenFd`、取消 `accept` 退避定时器并广播通知。旧的 fd 交接任务可能排在 `Draining` 通知前面，因此 Sub 每次接管 fd、开始解析下一请求或派发前都要检查共享状态；先通过检查的操作按已准入收尾，之后的交接只回收 `UniqueFd` 与连接配额。已序列化或部分发送的响应不改写响应头，排空后关闭。`WorkerPool` 在提交与领取共用的队列锁内关闭新提交并设置同一绝对 `drainDeadline`。
   - **排空窗口与原子取消**：Worker 领取与清空待执行队列由同一队列互斥锁协调，每次领取前检查 `drainDeadline`，到期后禁止领取新任务；未领取任务直接丢弃并归还名额；在途任务暴露协作式取消标志；连接与配额提前归零则提前结束排空。
   - **分离网络排空期限与线程回收期限 + 销毁屏障**：`drainDeadline` 仅约束 **Drain Window**，不约束线程回收总时长。到期后各归属 Loop 按四步关闭残留连接并使 `ConnId` 失效，但保留 `EventLoop`、投递入口与 `eventfd` 用于接收和丢弃迟到结果。**首版固定由外部生命周期管理线程在各 Loop 仍运行时 `join()` `WorkerPool`**（依据 C++17 `thread::join()` 同步保证覆盖所有 Worker 最后一次入队及 `write(eventfd)`，绝不阻塞任何 `EventLoop`，同时适用于 `ioThreads == 0` 与多 Sub Loop）；投递路径的“状态检查 + 入队 + 唤醒 `eventfd`”与关闭入口同步（覆盖外部 `stop()` 与 Loop 间控制投递）。`WorkerPool` 全部 `join()` 后，通过最终控制命令驱动归属 Loop 消费/丢弃剩余任务、归还全部配额，再由归属线程注销关闭 `eventfd` 并退出，最后由外部线程 `join()` 各 Sub Loop 与 Main Loop。（若后续改用 `activeWorkers_` 方案，须在每个 Worker 完成最后一次入队和唤醒后登记退出，并明确最终控制命令如何等待既有结果被消费。）
   - **析构与验收边界**：`Server` 析构与阻塞等待必须由外部生命周期管理线程调用（避免自等待与自 `join()`）；若 Handler 永久阻塞且不支持协作式取消，坚持零 `detach()`、不强杀线程下无法保证有限时间内退出。
   - **核心集成测试验收门槛**：
     1. “`5s` 排空 + `7s` 慢 Handler”：用同步点确认 Handler 已开始，分别在单 Loop 和多 Sub Loop 下验证网络先关闭、晚结果被丢弃、配额归零、线程最终 `join()`；
     2. 单飞推进测试：客户端一次发送慢 A 和快 B 后保持静默，明文与 TLS 均应依序收到 A、B 两个响应；
     3. ASan 与 TSan 结果以实现后的 Linux 实测为准。

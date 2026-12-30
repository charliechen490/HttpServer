# 13: 多 Sub Loop 主从 Reactor、多维超时与背压半关闭

**What to build:** 将单 Loop 明文服务扩展为完整的多核 **Main Loop** + 多 **Sub Loop** 主从 Reactor 架构，补齐跨线程零丢失唤醒、描述符限额校验、每轮收发公平性预算、单容器多维超时归并、入出站背压硬上限以及符合 RFC 9112 的明文半关闭与读弃收尾。

**Blocked by:** 12: 单 Loop 明文 HTTP/1.1 端到端贯通切片（GET /ping）

**Status:** ready-for-agent

- [ ] `ioThreads > 0` 时 **Main Loop** 专职接入新连接，以线程独占非原子轮询下标将封装于 RAII `UniqueFd` 的描述符分发给各 **Sub Loop**，并同步维护全局原子 `activeConnections_`；跨线程唤醒采用互斥队列 + `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)`（无原子去重标记），消费端先读 8 字节清零计数器再锁内 `swap` 取出任务并于锁外执行。
- [ ] 启动期调用 `getrlimit(RLIMIT_NOFILE)` 校验 `maxConnections <= rlim_cur - reservedFds`（超限 fail-fast）；运行期执行每轮 `accept` 尝试次数预算（默认 `64`）与单连接每轮读/写字节预算（默认各 `64 KiB`）；遇 `EMFILE`/`ENFILE` 临时摘除监听描述符 `EPOLLIN` 并在短退避定时器（默认 `50ms`）后恢复，通过真实进程描述符耗尽场景完成验证而不引入 mock poller。
- [ ] 每个 Loop 维护单一纯用户态 `std::multimap<Deadline, ConnId>`（基于 `steady_clock` 与 `epoll_wait` 正余量毫秒向上取整），每条 **Connection** 以单个活跃迭代器归并 `handshakeTimeout`（`10s`）、`headerTimeout`（`10s`）、`bodyTimeout`（`30s`）、`idleTimeout`（`60s`）、`shutdownTimeout`（`5s`）与 `writeStallTimeout`（`15s`，待发总量由 `0` 变 `> 0` 且直写后仍 `> 0` 时激活，仅底层 socket `send()` 实际写出 `> 0` 字节时滑动重置，归零时清除）。
- [ ] 强制实施出站 `4 MiB` 硬上限（超限关闭），入站软水位（`256 KiB` / `128 KiB`）绝不在当前请求仍需更多输入时死锁读事件，并辅以独立应用层入站硬上限 `maxAppInputBytes = 1 MiB`（超限异常关闭）。
- [ ] 严格区分对端半关闭（`EPOLLRDHUP` 或 `recv() == 0` 读尽残留后摘除 `EPOLLIN`/`EPOLLRDHUP`，让已收齐请求发完响应）与致命 socket 错误（直接四步销毁）；明文优雅关闭发完尾响应后先执行 `shutdown(SHUT_WR)` 并在 `shutdownTimeout` 内有界读弃至真实 TCP EOF 再关闭描述符。
- [ ] 多 **Sub Loop** 真实 Linux loopback `integration` 测试覆盖高并发连接、多维超时、`writeStallTimeout`、慢客户端 `4 MiB` 背压断连与半关闭行为，全部通过 `asan-ubsan` 与 `tsan`。

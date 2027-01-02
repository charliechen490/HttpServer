# 05: 网络与 TLS 缓冲零拷贝、惰性分配与跨线程唤醒合并

**What to build:** 在不削弱现有 `Connection` 单线程归属（ADR-0001）、**Worker Pool** 卸载配额（ADR-0002）与无 socket **Transport** 分层（ADR-0003）的前提下，优化网络与 TLS 收发路径的内存占用、拷贝次数与跨线程唤醒开销：每连接缓冲区改为首次读写时惰性分配；明文空队列直写套接字仅将未写完尾字节入队，TLS 读写直通缓冲区可写切片消除 16 KiB 栈中转拷贝；跨线程任务/连接/结果入队仅在队列由空转非空时在解锁后触发 `eventfd` 唤醒。

**Blocked by:** 02: 启动期 Fail-Fast 配置校验、TLS 加密私钥非阻塞拒绝与 TCP_NODELAY, 03: 可观测性闭环——异常 500 诊断日志、防日志引号注入与满载拒连指标

**Status:** ready-for-agent

## Acceptance Criteria

- [ ] `Buffer` 支持零开销默认构造并在首次读写时按默认初始容量惰性分配，既有收缩阈值、可读视图、零长度 `readFd` 防护与溢出保护语义全部保持不变；万级空闲连接的基础缓冲区内存底噪显著下降。
- [ ] 明文 **Connection** 在发送队列为空时优先直接从响应序列化缓冲写出（受每轮写预算约束），仅将 `EAGAIN` 或超出预算的剩余字节拷入连接发送缓冲；写停滞超时与背压水位行为与原有状态机契约完全一致。
- [ ] TLS **Transport** 的 `wbio` 排空与 `SSL_read_ex` 解密直接操作目标缓冲区可写区间，消除每次收发的 16 KiB 栈中转拷贝，同时严格保留 OpenSSL 写重试缓冲不变性、密文配速水位与所有内部内存上限校验。
- [ ] **Main Loop** 与 **Worker Pool** 向 **Sub Loop** 投递连接、任务与结果时，在队列互斥锁内检测队列是否从全空变为非空，仅在发生空→非空跃迁时于解锁后写 `eventfd`，在无锁竞争放大与零丢唤醒前提下减少批量场景系统调用次数。
- [ ] 全部 `Buffer`、`Connection`（含虚拟时钟）、`TlsTransport`、多 Loop、Worker Pool 与优雅停机测试在 Debug（`-Werror`）、ASan/UBSan/LSan 与 TSan 下连续重复运行全部通过，且 `./scripts/check.sh` 全绿。

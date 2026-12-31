# 02: 补齐 Connection 全状态机确定性单测安全网（明文 + 真实 TLS + Worker 卸载 + Drain Window）

**What to build:** 基于 Ticket 01 交付的内存虚拟时钟 `ConnectionHost` 测试 adapter，围绕 **Connection** interface 构建覆盖全部协议状态跃迁的毫秒级确定性单元测试安全网，仅装配真实的 `PlainTransport` 与 `TlsTransport`（绝不 mock 旧 **Transport**），使 Phase 2 重构 **Transport** seam 时具备完整、快速、无 socket 依赖的回归保护。

**Blocked by:** 01: 落地 ConnectionHost 内部 Seam 与 EventLoop 连接槽位收口

**Status:** done

- [x] 所有 **Connection** 单元测试仅通过 `Connection` 与内存虚拟时钟 `ConnectionHost` 测试 adapter 交互，且只装配真实的 `PlainTransport` 与 `TlsTransport`（零 mock **Transport**）。
- [x] 确定性覆盖全部 7 类超时（`handshakeTimeout`、`headerTimeout`、`bodyTimeout`、`idleTimeout`、`writeStallTimeout`、`closeDeadline`、`workerTimeout`）的独立激活、优先级归并、按虚拟时钟推进触发与关闭行为，并验证 `syncTimer()` 在截止时间未变时不产生多余定时器更新调用。
- [x] 确定性覆盖背压与分轮预算机制：入站高/低水位滞回暂停与恢复读事件、解析或握手仍需输入时软高水位不死锁、每轮读/写预算耗尽后触发 continuation、写缓冲超硬上限立即关闭、队空直写快路径以及非空追加写入不误重置 `writeStallTimeout`。
- [x] 确定性覆盖 HTTP/1.1 协议与 **Worker Pool** 卸载：Pipelining 多请求单飞暂停并在完成后自动推进后续缓存数据、`Expect: 100-continue` 与前序响应严格 FIFO 保序、畸形/超限请求错误关闭、任务提交成功、配额满返回 `503 Service Unavailable`、`workerTimeout` 到期与连接提前断连均触发协作取消令牌，以及迟到或过期序号结果被安全丢弃。
- [x] 确定性覆盖 **Drain Window** 与明文 / TLS 1.2 / TLS 1.3 优雅关闭：排空期空闲连接立即关闭、在途请求限期收尾、`closeDeadline` 受 `drainDeadline` 收紧、明文与 TLS 1.3 被动关闭允许写完已受理响应、TLS 1.2 被动 `close_notify` 立即取消在途卸载并禁止再写，以及服务端主动关闭时明文直接走零拷贝丢弃而未收 `close_notify` 的 TLS 先经线缆接收缓冲丢弃并在收到 `close_notify` 后切回零拷贝丢弃。
- [x] 新增测试全部在毫秒级稳定通过，不引入任何 `sleep_for`、真实 socket 或后台线程；新模块/测试同步更新至仓库索引，并通过容器内构建、CTest 与静态护栏检查。

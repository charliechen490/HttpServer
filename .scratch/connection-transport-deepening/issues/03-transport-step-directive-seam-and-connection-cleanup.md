# 03: 收缩 Transport 18 方法契约为正交 TransportStep Seam 并清理 Connection 协议泄漏

**What to build:** 在 Ticket 02 的确定性单测安全网保护下，直接将公开 **Transport** interface 从 18 个虚函数收缩为正交的 `TransportStep` 步进指令契约，把明文/TLS 加密差异、TLS 1.2/1.3 被动关闭策略和写路径 `WANT_READ` 阻塞语义全部收回 **Transport** adapter 内部，使 **Connection** 彻底协议盲视，并同步将明文与 TLS 单元测试迁移到新契约。

**Blocked by:** 02: 补齐 Connection 全状态机确定性单测安全网

**Status:** done

- [x] 直接演进公开 **Transport** interface（不保留废弃兼容桥），删除零调用死方法 `isShutdownComplete()` 以及 11 个分散布尔状态查询谓词（含 `isEncrypted()`、`allowsWriteAfterPeerClose()`、`needsWireInputForWrite()` 等），保留 7 个步进操作统一返回 `TransportStep`，并提供轻量只读 `state()` 快照与入/出站待处理字节数查询。
- [x] `TransportStep` 包含正交字段：`status`（`kOk` / `kClosed` / `kError`）、`phase`（`kHandshaking` / `kOpen` / `kPeerClosedWritable` / `kPeerClosedReadOnly` / `kLocalShutdownQueued`）、`wireReadNeed`（`kNone` / `kForProgress` / `kForWrite`）、独立布尔 `needsClosingWireDiscard` 以及 `needsOutboundFlush`，并严格保证硬不变量“当 `wireReadNeed == kForWrite` 时，`needsOutboundFlush` 必须为 `false`”。
- [x] `PlainTransport` 与 `TlsTransport` 完整实现新契约，保留明文及已收齐 `close_notify` 的 TLS 在关闭态走零拷贝原始丢弃的快路径（`needsClosingWireDiscard == false`），未收 `close_notify` 的 TLS 保持 `needsClosingWireDiscard == true`。
- [x] **Connection** 彻底删除全部 3 处 `isEncrypted()` 分支、`allowsWriteAfterPeerClose()` 分支及跨多个内部函数传递的 `waitForWireRead` / `flushWaitingForRead` 临时标志，完全由 `TransportStep` 驱动事件关注集、关闭态丢弃路径与出站 continuation 调度。
- [x] 同步迁移 `PlainTransport` 与 `TlsTransport` 单元测试至 `TransportStep` 契约：删掉针对 `isShutdownComplete()` 的死方法断言，保留 `TlsTransport` 现有的 6 个底层 `*ForTest()` 内部测试钩子（用于 ADR-0003 固定地址 16 KiB staging chunk 校验与 OpenSSL BIO 故障注入），并新增对 `wireReadNeed == kForWrite => needsOutboundFlush == false`、TLS 1.2/1.3 `phase` 跃迁与 `needsClosingWireDiscard` 切换的显式单元测试。
- [x] Ticket 02 建立的全部 **Connection** 状态机单元测试（明文 + TLS）及既有集成测试无需削弱断言即可全绿通过，且公开头文件保持零 Linux/OpenSSL 系统头泄露，仓库静态护栏检查通过。

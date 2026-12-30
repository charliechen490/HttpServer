# 14: OpenSSL 3 Memory BIO TlsTransport 与 TLS 1.2 / 1.3 HTTPS 端到端

**What to build:** 在既有 **Connection** 抽象内通过 `TlsContext` 与无 socket 依赖的 OpenSSL 3 Memory BIO `TlsTransport` 无缝启用 HTTPS（TLS 1.2 与 TLS 1.3），从分层上杜绝上层绕过加密发包或维护全局 TLS 连接表。

**Blocked by:** 13: 多 Sub Loop 主从 Reactor、多维超时与背压半关闭

**Status:** ready-for-agent

- [ ] `TlsContext` 启动期校验并强制设置 `TLS1_2_VERSION` 为最低协议版本（校验返回 `== 1`），支持配置可选最高协议版本以隔离 TLS 1.2 与 TLS 1.3 验证，使用目标 Linux 系统默认密码套件，加载证书链与私钥并校验 `SSL_CTX_check_private_key()`（任一步失败 fail-fast），开启 `SSL_OP_NO_COMPRESSION` 与 `SSL_OP_NO_RENEGOTIATION`，保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认关闭，并冻结为多线程只读共享 `SSL_CTX*`。
- [ ] `TlsTransport` 使用 `BIO_s_mem`（`SSL_set0_rbio`/`SSL_set0_wbio`）与 OpenSSL 默认写模式（不开启部分写或移动缓冲标志），首次需要写入时懒分配一次固定地址 `16 KiB` 在途分块；严格遵守 `ERR_clear_error()` → 同线程 `SSL_get_error()` → 防溢出出站上限校验（`maxWriteBufferBytes + tlsWriteHeadroom`）→ 搬运 `wbio` 顺序；握手完成前禁调应用发送；遇 `WANT_READ`/`WANT_WRITE` 锁定原地址与长度重试；密文积压达 `64 KiB` 节拍水位优先发密文；当发送预算耗尽导致线缆队列清空但仍有待加密明文时主动向归属 Loop 安排下一轮推进。
- [ ] 入站可观测水位统计包含 `BIO_ctrl_pending(rbio) + SSL_pending(ssl)` 并配独立 `maxTlsInputBytes = 256 KiB` 硬上限；`handshakeTimeout` 与 `writeStallTimeout` 统一覆盖握手、控制消息、业务数据与 `close_notify` 等全部 TLS 出站来源；收到 `recv() == 0` 严格执行三步 EOF 切换（先喂完遗留密文 → `BIO_set_mem_eof_return(rbio, 0)` → 继续推进 TLS）。
- [ ] 显式区分 `DrainingOutput` 与 `Closing`（统一受首次决策起算的 `closeDeadline` 约束）：`SSL_shutdown() == 0` 为正常中间态禁调 `SSL_get_error()`，致命错误禁调 `SSL_shutdown()`；仅在确认所有明文加密完成、本端 `close_notify` 已入队且整条有序队列已交给内核 TCP 后才执行 `shutdown(SHUT_WR)`，并在剩余 `closeDeadline` 内有界读弃穿过对端 `close_notify` 至真实 TCP EOF；对端先发 `close_notify` 时，TLS 1.2 丢弃未加密明文尽快回告（存在未完密文或写重试则异常关闭），TLS 1.3 冻结新请求并允许已接纳且序号匹配的响应在期限内完成登记后再回复 `close_notify`。
- [ ] 复用无 socket 的 **Transport** 边界，以进程内双 `SSL` 对象对喂 Memory BIO 的 `unit` 测试确定性覆盖 1 字节任意分片握手、`16 KiB` 写重试不变量、预留空间防溢出、预算耗尽主动续推、三步 EOF 与异常 EOF 区分、TLS 1.2 与 TLS 1.3 被动关闭差异；真实 Linux loopback `integration` 测试分别验证 TLS 1.2 与 TLS 1.3 端到端 HTTPS 通信，全部通过 `asan-ubsan` 与 `tsan`。

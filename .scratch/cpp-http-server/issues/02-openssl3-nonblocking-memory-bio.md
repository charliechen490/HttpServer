# OpenSSL 3 非阻塞内存 BIO 握手、加解密循环与关闭状态机调研

Type: research
Label: wayfinder:research
Status: resolved
Blocked by: None

## Question

针对纯 Linux `EpollPoller` + 用户态 `Buffer` + `std::multimap<Deadline, ConnId>` 定时器 Reactor 集成 OpenSSL 3.x 实现 HTTPS 的场景，基于 OpenSSL 3.x 官方文档（`BIO_s_mem(3)`、`SSL_set_bio(3)`、`SSL_do_handshake(3)`、`SSL_read_ex(3)`、`SSL_write_ex(3)`、`SSL_get_error(3)`、`SSL_shutdown(3)`、`SSL_CTX_set_min_proto_version(3)`、`SSL_CTX_use_certificate(3)`、`openssl-threads(7)`、`ERR_get_error(3)`）核实以下规范，并对照 `docs/reference/kama-pitfalls.md` 第 5 节给出避坑映射：

1. **纯 Linux `epoll` 内存 BIO 接入与 TCP EOF 传递**：`BIO_s_mem` 相比 `SSL_set_fd` 的耦合度与 `EPOLLOUT` 复杂度；`SSL_set0_rbio` / `SSL_set0_wbio` 所有权移交；`BIO_set_mem_eof_return(rbio, -1)` 与收到 `recv() == 0` 时切换为 `0` 的精确步骤，以及默认关闭 `SSL_OP_IGNORE_UNEXPECTED_EOF` 的意义。
2. **缓冲硬上限、固定小块写与失败处理顺序**：进站密文与出站待发总量的硬上限；保留 OpenSSL 默认写模式并按固定 ≤16 KiB 分块推进的重试约束；每次 TLS 调用前 `ERR_clear_error()`、失败后紧接着同线程 `SSL_get_error()` 再处理 BIO 的顺序要求。
3. **`SSL_shutdown` 返回值、关闭顺序与超时截止时间**：`1` / `0` / `< 0` 的精确语义（`0` 不得调 `SSL_get_error()`）、响应加密与 `close_notify` 同队列按 `EPOLLOUT` 排空后再关闭 TCP 的顺序、Reactor 定时器截止时间，以及致命错误禁调 `SSL_shutdown()`。
4. **多线程契约、首版配置基线与目标 Linux 验证清单**：`SSL_CTX*` 冻结后只读共享与连接级 `SSL*`/`BIO*` 单 I/O 线程独占；`TLS1_2_VERSION` + 默认密码套件 + 启动加载证书链/私钥并 `SSL_CTX_check_private_key()` fail-fast；目标 Linux 实测清单与后续评估/移交项（`RAND_bytes` 移交 Ticket `07`）。

## Answer

1. **纯 Linux `epoll` 接入与 TCP EOF 传递**：
   - 首版选用 `BIO_s_mem` + `SSL_set0_rbio()` / `SSL_set0_wbio()`（分别创建两个独立内存 BIO 并移交所有权，避免 `SSL_set_bio()`）；底层明文与密文统一走 `send()` / `sendmsg()` + `MSG_NOSIGNAL`，仅在存在待发密文时挂 `EPOLLOUT`。
   - 初始化时显式调用 `BIO_set_mem_eof_return(rbio, -1)`（仅适用于 TCP 仍打开时的临时空读）。**收到 `recv() == 0` 时必须执行精确三步**：① 先把此前已收到的全部密文喂入 `rbio`；② 调用 **`BIO_set_mem_eof_return(rbio, 0)`** 切换为真 EOF；③ 继续推进 TLS（否则 OpenSSL 可能持续返回 `SSL_ERROR_WANT_READ`，连接只能等超时回收）。
   - 保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认关闭，区分正常 `close_notify`（`SSL_ERROR_ZERO_RETURN`）与裸 TCP 断开（`SSL_ERROR_SSL` + `SSL_R_UNEXPECTED_EOF_WHILE_READING`）。

2. **缓冲硬上限、默认写模式与失败处理顺序**：
   - 设硬上限（首版超限直接关闭连接）：进站密文总量 = `inputBuffer_` + `BIO_ctrl_pending(rbio)`；出站待发总量 = 待加密明文 + `BIO_ctrl_pending(wbio)` + `outputBuffer_`。
   - **保留 OpenSSL 默认写模式**（不开启 `SSL_MODE_ENABLE_PARTIAL_WRITE` / `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`），按固定小块（如每块 ≤16 KiB 明文，由连接固定持有在途分块）调用 `SSL_write_ex()`；遇 `WANT_READ`/`WANT_WRITE` 保留原地址、内容与长度重试，仅返回 `1` 后推进偏移。
   - 严格顺序：调用前 `ERR_clear_error()` → 失败时先在同一线程紧接着调 `SSL_get_error(ssl, ret)` → 再处理 BIO（`WANT_*` 排空 `wbio` 等待重试；致命错误循环 `ERR_get_error()` 记录后直接关闭）。无论处于握手、读取、写入或关闭，调用后均须排空 `wbio`。

3. **`SSL_shutdown` 返回值、关闭顺序与超时**：
   - `SSL_shutdown(ssl)`：`1` 表示双向关闭完成；**`0` 为正常中间态（`close_notify` 已写入 `wbio`），不得对其调用 `SSL_get_error()`**；**只有 `< 0` 才调用 `SSL_get_error(ssl, ret)`**。
   - 主动关闭顺序：① 完成响应加密并排空 `wbio`；② 调 `SSL_shutdown()` 并把 `close_notify` 排进**同一条 `outputBuffer_` 发送队列**；③ 靠 `send()`/`sendmsg()` + `MSG_NOSIGNAL` 与 `EPOLLOUT` 将队列全部交给内核后再关闭 TCP / `shutdown(SHUT_WR)`（禁止搬入 `outputBuffer_` 后立即 `shutdown(SHUT_WR)`，以防截断响应或 `close_notify`）。等待对端 `close_notify` 与排空发送队列均通过 `std::multimap<Deadline, ConnId>` 设置截止时间。
   - 致命错误（`SSL_ERROR_SYSCALL` / `SSL_ERROR_SSL`）严禁调用 `SSL_shutdown()`，循环排空 `ERR_get_error()` 日志后直接关闭 TCP。

4. **多线程契约、配置基线与验证清单**：
   - `SSL_CTX*` 在首次 `SSL_new(ctx)` 前完成配置并冻结为多线程只读共享；每连接 `SSL*`/`BIO*` 由所属唯一 I/O 线程独占；错误栈须严格清理与 `ERR_error_string_n()` 格式化。
   - 首版基线：`SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)` + **使用目标 Linux 环境默认密码套件**（不手写列表）+ 依次加载 `SSL_CTX_use_certificate_chain_file`、`SSL_CTX_use_PrivateKey_file` 并校验 `SSL_CTX_check_private_key()`，任一步失败即终止 HTTPS 初始化。
   - 实际 OpenSSL 3.x 版本/选项、默认 TLS 1.2/1.3 握手与证书私钥不匹配 fail-fast 须在目标 Linux 部署环境实测记录；kTLS、BIO pair（`BIO_s_bio`）、手写密码套件列表留作后续评估；`RAND_bytes` 细节移交 Session 调研（Ticket `07`）。

详见：[完整调研报告](../research/02-openssl3-nonblocking-memory-bio.md)

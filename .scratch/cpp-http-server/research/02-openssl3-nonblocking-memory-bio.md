# OpenSSL 3 非阻塞内存 BIO 握手、加解密循环与关闭状态机调研报告

- **对应 Issue**：[`../issues/02-openssl3-nonblocking-memory-bio.md`](../issues/02-openssl3-nonblocking-memory-bio.md)
- **调研范围**：纯 Linux 平台下，将 OpenSSL 3.x 非阻塞内存 BIO（`BIO_s_mem`）接入自研 `EpollPoller` + 用户态 `Buffer` + `std::multimap<Deadline, ConnId>` 定时器 Reactor 的精确协议状态机、缓冲背压上限与启动配置基线。
- **对齐前置报告**：[`01-reactor-io-multiplexing-and-timers.md`](./01-reactor-io-multiplexing-and-timers.md)（纯 Linux `EpollPoller`、LT 模式、`send()`/`sendmsg()` + `MSG_NOSIGNAL`、按需 `EPOLLOUT`、`connId` 生命周期、`std::multimap<Deadline, ConnId>` 定时器）。
- **关联避坑文档**：[`../../../docs/reference/kama-pitfalls.md`](../../../docs/reference/kama-pitfalls.md)（第 5 节）、只读参考源码 `Kama-HTTPServer/HttpServer/src/ssl/` 与 `Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp`。
- **一手资料来源**：OpenSSL 3.x 官方文档（`https://docs.openssl.org/`）：
  - [`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)
  - [`SSL_set_bio(3)`](https://docs.openssl.org/man3/SSL_set_bio/)
  - [`SSL_set_fd(3)`](https://docs.openssl.org/man3/SSL_set_fd/)
  - [`SSL_set_accept_state(3)`](https://docs.openssl.org/man3/SSL_set_accept_state/)
  - [`SSL_do_handshake(3)`](https://docs.openssl.org/man3/SSL_do_handshake/)
  - [`SSL_read_ex(3)`](https://docs.openssl.org/man3/SSL_read_ex/)
  - [`SSL_write_ex(3)`](https://docs.openssl.org/man3/SSL_write_ex/)
  - [`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)
  - [`SSL_shutdown(3)`](https://docs.openssl.org/man3/SSL_shutdown/)
  - [`SSL_CTX_new(3)`](https://docs.openssl.org/man3/SSL_CTX_new/)
  - [`SSL_CTX_set_min_proto_version(3)`](https://docs.openssl.org/man3/SSL_CTX_set_min_proto_version/)
  - [`SSL_CTX_set_mode(3)`](https://docs.openssl.org/man3/SSL_CTX_set_mode/)
  - [`SSL_CTX_set_options(3)`](https://docs.openssl.org/man3/SSL_CTX_set_options/)
  - [`SSL_CTX_use_certificate(3)`](https://docs.openssl.org/man3/SSL_CTX_use_certificate/)（含 `SSL_CTX_use_certificate_chain_file`、`SSL_CTX_use_PrivateKey_file`、`SSL_CTX_check_private_key`）
  - [`SSL_CTX_set_num_tickets(3)`](https://docs.openssl.org/man3/SSL_CTX_set_num_tickets/)
  - [`SSL_key_update(3)`](https://docs.openssl.org/man3/SSL_key_update/)
  - [`ERR_get_error(3)`](https://docs.openssl.org/man3/ERR_get_error/)
  - [`ERR_clear_error(3)`](https://docs.openssl.org/man3/ERR_clear_error/)
  - [`OPENSSL_init_ssl(3)`](https://docs.openssl.org/man3/OPENSSL_init_ssl/)
  - [`openssl-threads(7)`](https://docs.openssl.org/man7/openssl-threads/)

> 平台与验证说明：本报告仅针对 **纯 Linux `epoll`** 部署环境给出规范。所有与目标库版本/编译选项相关的行为（如默认 TLS 1.2/1.3 协商结果与默认密码套件），均须在**目标 Linux 容器或服务器实际链接的 OpenSSL 3.x 版本**上按 §3.3 清单实测并记录，不以开发宿主机结果替代部署验证。

---

## 1. 纯 Linux `epoll` 下内存 BIO（`BIO_s_mem`）接入与 EOF 语义

### 1.1 `BIO_s_mem` vs `SSL_set_fd`（仅针对纯 Linux `epoll`）

| 维度 | 内存 BIO（`BIO_new(BIO_s_mem())` + `SSL_set0_rbio` / `SSL_set0_wbio`） | 非阻塞 Socket BIO（`SSL_set_fd(ssl, fd)`） |
| --- | --- | --- |
| **底层数据路径** | **收**：`socket -> recv -> inputBuffer_ -> BIO_write(rbio) -> SSL_read_ex -> appBuffer`<br>**发**：`appData -> SSL_write_ex -> BIO_read(wbio) -> outputBuffer_ -> send/sendmsg(MSG_NOSIGNAL) -> socket`（多一次用户态密文中转拷贝） | **收**：`socket -> (BIO_s_socket recv) -> SSL_read_ex -> appBuffer`<br>**发**：`appData -> SSL_write_ex -> (BIO_s_socket send) -> socket`（少一次用户态密文拷贝） |
| **与 `EpollPoller` 耦合度** | **低（完全解耦）**：OpenSSL 不直接触碰 `fd` 或发起系统调用；明文与 TLS 密文共用同一条底层非阻塞 `send()` / `sendmsg()` + `MSG_NOSIGNAL` 路径，TLS 层仅作为用户态字节流转换器。 | **高（强耦合）**：OpenSSL 直接对 `fd` 执行系统调用，绕过连接输出队列，难以统一 `MSG_NOSIGNAL`、每轮 I/O 预算与基于队列字节数的背压。 |
| **`EPOLLIN` / `EPOLLOUT` 控制复杂度** | **低**：与报告 01 §1.3 完全一致——**仅当发送队列存在待发密文时才注册 `EPOLLOUT`**，排空后立即通过 `EPOLL_CTL_MOD` 摘除；无需把 OpenSSL 状态机反向映射为 `fd` 读写事件掩码。 | **高**：`SSL_read_ex` 可能触发 `SSL_ERROR_WANT_WRITE`（如 TLS 1.3 `KeyUpdate` 或重协商），`SSL_write_ex` 也可能触发 `SSL_ERROR_WANT_READ`；`EpollPoller` 必须维护“读等待写 / 写等待读”双状态并动态切换事件掩码。 |
| **背压与可测性** | **极佳**：可直接对入站密文（`inputBuffer_` + `rbio`）与出站总量（待加密明文 + `wbio` + `outputBuffer_`）施加统一硬上限（§2.2）；单测可直接注入分段字节流和 TCP EOF，无需真实 socket。 | **受限**：难以统一统计和限制 OpenSSL 内部缓冲之外的队列总量，且无法脱离 `fd` 做纯内存分片测试。 |
| **内存特征** | `BIO_s_mem` 底层为按需扩容的 `BUF_MEM`，无固定容量截断；若每次调用后立即将 `wbio` 排空至 `outputBuffer_`，可避免 `BUF_MEM` 持续增长与频繁搬移。 | 少一次密文内存拷贝。 |
| **首版选型结论** | **本项目首选**：与纯 Linux `EpollPoller` + LT + 按需 `EPOLLOUT` + `send()`/`sendmsg()` + `MSG_NOSIGNAL` 架构天然契合。 | 不作为首版方案。 |

**依据**：[`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)、[`SSL_set_fd(3)`](https://docs.openssl.org/man3/SSL_set_fd/)、[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)（`Caveat`）、报告 01 §1.3 / §4.2。

### 1.2 `SSL_set0_rbio` / `SSL_set0_wbio` 所有权移交与 `BIO_set_mem_eof_return` 切换语义

1. **使用 `SSL_set0_rbio` / `SSL_set0_wbio`，避免 `SSL_set_bio`**：
   - 官方 [`SSL_set_bio(3)`](https://docs.openssl.org/man3/SSL_set_bio/) 明确指出：`SSL_set_bio()` 对新旧指针相同/不同存在复杂的引用计数分支，**应避免使用，改用 `SSL_set0_rbio()` 与 `SSL_set0_wbio()`**。
   - 读写流互相独立，**必须分别创建两个 `BIO_new(BIO_s_mem())`**，再分别移交所有权给 `ssl`（`SSL_free(ssl)` 时自动通过 `BIO_free_all()` 释放）。
   - 若创建 `rbio` 成功但 `wbio` 失败（尚未移交给 `ssl`），调用方必须自行 `BIO_free(rbio)` 再 `SSL_free(ssl)`；移交成功后，调用方**严禁**再手动 `BIO_free`（仅保留生命周期不超过 `ssl` 的非拥有指针）。
2. **`BIO_set_mem_eof_return(rbio, -1)` 仅用于 TCP 仍打开时的临时空读**：
   - 依据 [`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)：
     - 当 `v != 0`（推荐取 **`-1`**，避免与正常正字节数歧义）时，`rbio` 读空返回 `-1` 并置位读重试标志（`BIO_should_retry(rbio)` / `BIO_read_retry(rbio)` 为真），OpenSSL 据此返回 `SSL_ERROR_WANT_READ`，表示“TCP 连接仍打开，暂时没有更多密文到达”。
     - 当 `v == 0` 时，`rbio` 读空返回 `0` 且 `BIO_should_retry(rbio)` 为假，OpenSSL 将其视为**底层真 EOF**。
   - **初始化时必须显式调用 `BIO_set_mem_eof_return(rbio, -1)`**，不要依赖库默认行为。
   - **注意**：内存 BIO 的 `BIO_eof(rbio)` 仅表示“当前内存中没有数据”，**不能**用于判断对端 TCP 是否关闭（[`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)）。
3. **收到对端 TCP EOF（`recv() == 0`）时必须切换 `rbio` 返回值为 `0`**：
   - 完整三步传递协议见 §2.1 第 3 点。若漏掉将 `rbio` 切换为 `BIO_set_mem_eof_return(rbio, 0)`，对端断开后 `rbio` 空读仍返回 `-1` + retry，OpenSSL 会一直以为“暂时无数据”而返回 `SSL_ERROR_WANT_READ`，连接只能等定时器超时才能回收。
4. **保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认设置（关闭）**：
   - 依据 [`SSL_CTX_set_options(3)`](https://docs.openssl.org/man3/SSL_CTX_set_options/) 与 [`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)，保持该选项默认关闭：
     - 对端正常发送 `close_notify` 时走 **`SSL_ERROR_ZERO_RETURN`** 分支；
     - 对端未发送 `close_notify` 直接断开 TCP（裸 TCP EOF）时，OpenSSL 3.x 返回 **`SSL_ERROR_SSL`**，错误栈携带 **`SSL_R_UNEXPECTED_EOF_WHILE_READING`**，走异常断链分支（记录日志并直接关闭 TCP）。
   - 两条路径语义清晰分离，避免将截断或异常断开静默吞并成正常关闭。

**依据**：[`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)、[`SSL_set_bio(3)`](https://docs.openssl.org/man3/SSL_set_bio/)、[`SSL_CTX_set_options(3)`](https://docs.openssl.org/man3/SSL_CTX_set_options/)、[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)。

---

## 2. 非阻塞内存 BIO 状态机、缓冲上限与关闭顺序

### 2.1 状态推进、TCP EOF 传递与 `wbio` 排空

1. **服务端初始化**：
   - `SSL_new(ctx)` 后先调用 [`SSL_set_accept_state(ssl)`](https://docs.openssl.org/man3/SSL_set_accept_state/)（使用 `SSL_do_handshake()` 前必须显式设置服务端模式），再创建并绑定 `rbio`/`wbio`，并对 `rbio` 调用 `BIO_set_mem_eof_return(rbio, -1)`。
2. **TCP 仍打开、收到密文时**：
   - 不论连接处于 `HANDSHAKE`、`ESTABLISHED` 还是 `CLOSING`，先将已收到的密文在入站硬上限（§2.2）内写入 `rbio`（`BIO_write` / `BIO_write_ex`），消费底层 `inputBuffer_`。
   - 按状态推进（每次 TLS 调用前必须 `ERR_clear_error()`）：
     - **`HANDSHAKE`**：调用 `SSL_do_handshake(ssl)`。若返回 `1` 进入 `ESTABLISHED`，必须**立即排空 `wbio`**，并紧接着尝试进入 `SSL_read_ex()` 循环（客户端可能随最后的握手包捎带首条 HTTP 请求，否则可能再也等不到 `EPOLLIN`）。
     - **`ESTABLISHED`**：循环调用 `SSL_read_ex(ssl, buf, sizeof(buf), &readBytes)`，直到返回 `0`（失败）且 `SSL_get_error(ssl, 0)` 为 `SSL_ERROR_WANT_READ` / `SSL_ERROR_WANT_WRITE` / `SSL_ERROR_ZERO_RETURN` / 致命错误（[`SSL_read_ex(3)`](https://docs.openssl.org/man3/SSL_read_ex/)：单次最多返回一条 ≤16 KiB record 的数据；对齐报告 01 §1.5，不得单靠 `SSL_has_pending()` 替代读到 `WANT_READ`）。
     - **`CLOSING`**（本端已发 `close_notify`，等待对端 `close_notify`）：继续调用 `SSL_read_ex()` 或 `SSL_shutdown()` 推进接收，直到收到对端 `close_notify`（`SSL_ERROR_ZERO_RETURN` 或 `SSL_shutdown() == 1`）或等待定时器到期（§2.4）。
3. **真正收到 `recv() == 0`（对端 TCP EOF）时的精确三步**：
   1. **先喂完遗留密文**：把 `recv() == 0` 之前已收到的全部密文喂入 `rbio`（仍受入站硬上限约束，超限直接关闭连接）；
   2. **切换 `rbio` 为真 EOF**：调用 **`BIO_set_mem_eof_return(rbio, 0)`**，将空读返回值从 `-1`（retry）切换为 `0`（真 EOF，`BIO_should_retry(rbio) == false`）；
   3. **继续推进 TLS**：按当前状态继续调用 `SSL_do_handshake()` / `SSL_read_ex()` / `SSL_shutdown()`，直到 OpenSSL 消耗完 `rbio` 中剩余的完整 TLS record 并自然返回结果：
      - 若尾随字节包含合法 `close_notify`，将得到 `SSL_ERROR_ZERO_RETURN`（或 `SSL_shutdown() == 1`）；
      - 若无 `close_notify` 而提前触达 `rbio` 空读 `0`，将得到 `SSL_ERROR_SSL` + `SSL_R_UNEXPECTED_EOF_WHILE_READING`，按致命错误/异常断链路径清理关闭（禁止再调 `SSL_shutdown()`）。
   - **漏掉第 2 步的后果**：`rbio` 读空后仍返回 `-1` 并置位 retry，OpenSSL 会持续返回 `SSL_ERROR_WANT_READ`，连接在无后续网络事件的情况下**只能等待超时回收**。
   - **与报告 01 §4.1 对齐**：确认 `recv() == 0` 后，同时从 `epoll` 摘除 `EPOLLIN` 和 `EPOLLRDHUP`。
4. **每次 TLS 调用后必须排空 `wbio`**：
   - 无论调用的是 `SSL_do_handshake()`、`SSL_read_ex()`、`SSL_write_ex()` 还是 `SSL_shutdown()`，也无论返回值是成功还是 `WANT_READ` / `WANT_WRITE`，**都必须将 `wbio` 中产生的数据排空至发送队列 `outputBuffer_`**（[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/) `Caveat`、[`SSL_read_ex(3)`](https://docs.openssl.org/man3/SSL_read_ex/)、[`SSL_key_update(3)`](https://docs.openssl.org/man3/SSL_key_update/)、[`SSL_CTX_set_num_tickets(3)`](https://docs.openssl.org/man3/SSL_CTX_set_num_tickets/)）：
     - 握手阶段产生 `ServerHello`、`Finished` 与 TLS 1.3 `NewSessionTicket`；
     - 读阶段可能透明触发 TLS 1.3 `KeyUpdate` 响应、TLS 1.2 重协商记录或 Alert；
     - 关闭阶段产生 `close_notify` Alert。
   - 排空循环单次缓冲建议取 `16 * 1024` 字节（匹配 TLS 最大 record 载荷 16 KiB），循环读取 `BIO_ctrl_pending(wbio) > 0`；每搬运一批到 `outputBuffer_` 均检查出站硬上限（§2.2）。
   - **注意调用顺序**：**若本次 TLS 调用失败，必须先在同一线程紧接着调用 `SSL_get_error(ssl, ret)`，之后再执行 `drainWriteBio()`**（详见 §2.3）。

### 2.2 缓冲硬上限与固定小块发送（保留 OpenSSL 默认写模式）

#### A. 每连接缓冲硬上限（首版超限直接关闭连接）

内存 BIO 底层 `BUF_MEM` 默认可无限增长（[`BIO_s_mem(3)`](https://docs.openssl.org/man3/BIO_s_mem/)），仅限制 TCP `outputBuffer_` 不足以防止恶意或慢客户端耗尽内存。首版必须对进出两方向设置**明确硬上限**，一旦超过直接关闭连接（不调用 `SSL_shutdown()`）：

- **进站密文总量上限**：
  `inputBuffer_.readableBytes() + BIO_ctrl_pending(rbio) <= kMaxTlsInboundBytes`
- **每连接待发总量上限**（对齐报告 01 §1.3 背压硬上限）：
  `pendingPlaintextBytes + BIO_ctrl_pending(wbio) + outputBuffer_.readableBytes() <= kMaxTlsOutboundBytes`

（具体数值由连接配置注入，例如按业务最大请求/响应体规模与并发预算确定。）

#### B. 固定小块发送 + 保留 OpenSSL 默认写模式

首版**不开启** `SSL_MODE_ENABLE_PARTIAL_WRITE` 和 `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`（**保留 OpenSSL 默认写模式**），以换取最简单、无歧义的重试契约（[`SSL_CTX_set_mode(3)`](https://docs.openssl.org/man3/SSL_CTX_set_mode/)、[`SSL_write_ex(3)`](https://docs.openssl.org/man3/SSL_write_ex/)）：

1. **优先使用 `SSL_write_ex(ssl, ptr, len, &written)`**：支持 `size_t` 长度且允许 `len == 0`（[`SSL_write_ex(3)`](https://docs.openssl.org/man3/SSL_write_ex/)）。
2. **固定小块切分**：应用待发响应按固定小块推进——例如**每块最多 `16 KiB` 明文**（匹配单条 TLS record 上限），由当前连接对象固定持有该在途分块（如 `inFlightPlainChunk_` 成员及其指针与长度，期间不扩容、不移动、不修改）。
3. **默认写模式下的重试规则**：
   - 仅当 `outputBuffer_` 未触及出站上限、且没有挂起的在途分块时，才取出下一块（≤16 KiB）调用 `SSL_write_ex(ssl, chunkPtr, chunkLen, &written)`。
   - 若返回 `0` 且（先调用的）`SSL_get_error(ssl, 0)` 为 **`SSL_ERROR_WANT_READ`** 或 **`SSL_ERROR_WANT_WRITE`**：
     - **保留该在途分块的原指针地址、原内容和原长度**；
     - 随后排空 `wbio`（若有数据）并推进底层发送；
     - 待新密文到达或发送队列释放空间后，**用完全相同的 `(chunkPtr, chunkLen)` 重试 `SSL_write_ex()`**。
   - 依据 [`SSL_write_ex(3)`](https://docs.openssl.org/man3/SSL_write_ex/) `WARNINGS`：在默认写模式下，因 `WANT_READ`/`WANT_WRITE` 重试时必须传入完全相同的参数（指针、内容与长度均不得改变），否则可能触发写入重试错误。
   - **只有 `SSL_write_ex()` 返回 `1`（成功）后**，才释放该在途分块并推进待发明文偏移，继续处理下一块。

### 2.3 严格失败处理顺序与 `SSL_get_error` 判定矩阵

每次 TLS 调用必须遵循严格顺序（[`ERR_clear_error(3)`](https://docs.openssl.org/man3/ERR_clear_error/)、[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)）：

1. 调用前执行 **`ERR_clear_error()`**，清空当前线程错误队列。
2. 执行 TLS 调用（`SSL_do_handshake` / `SSL_read_ex` / `SSL_write_ex` / `SSL_shutdown`；注意 `SSL_shutdown() == 0` **例外，不得调 `SSL_get_error()`**，见 §2.4）。
3. **失败时先在同一线程紧接着调用 `SSL_get_error(ssl, ret)`**，中间**严禁**穿插任何 `BIO_read` / `BIO_write` / `BIO_ctrl_pending` 或其他 OpenSSL 调用。
4. 依据 `SSL_get_error()` 的结果，**再处理 BIO 与状态迁移**：
   - `WANT_READ` / `WANT_WRITE` → **排空 `wbio`** 到 `outputBuffer_`，注册/保持按需 `EPOLLOUT`，等待重试；
   - `ZERO_RETURN` → **排空 `wbio`**，停止继续读，按 §2.4 回复 `close_notify`（若本端尚未发送）；
   - `SYSCALL` / `SSL` → **严禁调用 `SSL_shutdown()`**，循环排空 **`ERR_get_error()`** 记录日志后直接关闭 TCP。

| `SSL_get_error` 返回值 | 精确含义 | 处理动作（内存 BIO） |
| --- | --- | --- |
| `SSL_ERROR_NONE` | 仅当 `ret > 0`（`*_ex` 返回 `1`） | 操作成功；排空 `wbio`；读路径交付 `readBytes` 并继续循环读；写路径推进在途分块偏移。 |
| `SSL_ERROR_WANT_READ` | `rbio` 缺密文或非应用记录需继续读取 | 非错误。先记下重试状态 → 排空 `wbio` → 等待 `EPOLLIN` 喂入新密文（或 EOF 切换）后原参数重试。 |
| `SSL_ERROR_WANT_WRITE` | `wbio` 当前无法接纳全部待写数据 | 非错误。先记下重试状态 → 彻底排空 `wbio` 至 `outputBuffer_` 并触发 `EPOLLOUT` → 释放空间后原参数重试。 |
| `SSL_ERROR_ZERO_RETURN` | 收到对端正常 `close_notify`（默认关闭 `SSL_OP_IGNORE_UNEXPECTED_EOF`） | 排空 `wbio`，停止读取；若本端尚未发 `close_notify` 且非致命错误状态，则调用 `SSL_shutdown()` 并排空 `wbio` 至发送队列。 |
| `SSL_ERROR_SYSCALL` | 不可恢复的底层 I/O 致命错误 | **禁止调用 `SSL_shutdown()`**；循环 `ERR_get_error()` 记录并排空错误栈（及必要的 `errno`），直接关闭 TCP。 |
| `SSL_ERROR_SSL` | 不可恢复的 TLS 协议库致命错误（含 OpenSSL 3.x 默认报出的 `SSL_R_UNEXPECTED_EOF_WHILE_READING`） | **禁止调用 `SSL_shutdown()`**；循环 `ERR_get_error()` 记录并排空错误栈（可按 `ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING` 区分裸 TCP 断开），直接关闭 TCP。 |

### 2.4 `SSL_shutdown` 返回值、严格关闭顺序与超时截止时间

#### A. `SSL_shutdown(ssl)` 返回值精确语义

依据 [`SSL_shutdown(3)`](https://docs.openssl.org/man3/SSL_shutdown/) **`RETURN VALUES`** 规范：

| 返回值 | 精确含义 | 是否调用 `SSL_get_error()` |
| --- | --- | --- |
| **`1`** | 双向关闭完成（本端已发 `close_notify` 且已收到对端 `close_notify`）。 | **否**（已完成）。 |
| **`0`** | **正常的关闭中间态**（本端 `close_notify` 已写入 `wbio`，尚未收到对端 `close_notify`）。**返回 `0` 不表示错误**。 | **严禁调用**！官方明确警告：对 `0` 调用 `SSL_get_error()` 可能误报错误。 |
| **`< 0`** | 关闭未完成或出错（非阻塞需要继续操作，或发生致命错误）。 | **是**（且仅在 `< 0` 时），紧接着在同一线程调用 `SSL_get_error(ssl, ret)`，然后再排空 `wbio` 或按致命错误退出。 |

> 补充：[`SSL_shutdown(3)`](https://docs.openssl.org/man3/SSL_shutdown/) 正文不同小节曾出现过“0 可配合 `SSL_get_error` 得到 `WANT_*`”的旧描述，但 `RETURN VALUES` 明确要求**不得对 `0` 调用 `SSL_get_error()`**。本项目严格遵守 `RETURN VALUES` 规范：见到 `0` 直接当作正常中间态，立即排空 `wbio`，并按需要等待对端 `close_notify`。

#### B. 本地主动关闭的严格顺序

1. **先完成 HTTP 响应加密**：通过固定小块 `SSL_write_ex()` 将完整 HTTP 响应加密，并把产生的密文全部排空 `wbio` 写入连接的 `outputBuffer_`；
2. **再发送 `close_notify` 入同一条队列**：调用 `ERR_clear_error()` + `SSL_shutdown(ssl)`；
   - 若返回 `0` 或 `1`：立即将 `wbio` 中的 `close_notify` 排空进**同一条 `outputBuffer_` 发送队列**，确保它严格排在最后一段 HTTP 响应之后（不插队、不丢弃）；
   - 若返回 `< 0`：先在同一线程调 `SSL_get_error(ssl, ret)`，若为 `WANT_READ`/`WANT_WRITE` 则排空 `wbio` 并等待继续推进；若为 `SYSCALL`/`SSL` 则按下方致命错误分支直接关闭。
3. **靠 `EPOLLOUT` 彻底发完再关闭 TCP**：底层统一使用 **`send()` / `sendmsg()` + `MSG_NOSIGNAL`** 推进 `outputBuffer_`；遇短写或 `EAGAIN` / `EWOULDBLOCK` 时保留余量并保持 **`EPOLLOUT`**，**直到发送队列真正全部交给内核（`outputBuffer_` 清空）后**，才执行关闭 TCP（或按需要执行 `shutdown(SHUT_WR)`）。
4. **明确警示**：**把数据从 `wbio` 搬到用户态 `outputBuffer_` 后立即调用 `shutdown(SHUT_WR)` 或 `close(fd)`，可能直接截断尚未交给内核的最后一段 HTTP 响应或 `close_notify`！**

#### C. 超时截止时间（复用报告 01 定时器）

- **等待对端 `close_notify`** 与 **排空发送队列 `outputBuffer_`**，**都必须通过报告 01 的 `std::multimap<Deadline, ConnId>` 定时器设置绝对截止时间**（`std::chrono::steady_clock`）。
- 任一截止时间到达仍未完成，或底层 `send()` 返回致命错误（如 `EPIPE`、`ECONNRESET`），立即按报告 01 §4.3 四步顺序（失效 ID → 删定时项 → `EPOLL_CTL_DEL(nullptr)` → `close(fd)`）回收连接。

#### D. 致命错误分支

- 一旦先前任意 TLS 调用失败且 `SSL_get_error()` 返回 **`SSL_ERROR_SYSCALL`** 或 **`SSL_ERROR_SSL`**（含未发 `close_notify` 的 `SSL_R_UNEXPECTED_EOF_WHILE_READING`）：
  - **严禁调用 `SSL_shutdown()`**（[`SSL_shutdown(3)`](https://docs.openssl.org/man3/SSL_shutdown/)、[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)）；
  - 循环调用 `while (unsigned long e = ERR_get_error())` 排空整个线程错误栈，并使用线程安全的 `ERR_error_string_n()` 记录日志；
  - 直接按报告 01 §4.3 顺序关闭 TCP。

---

## 3. 多线程契约、首版配置基线与目标 Linux 验证清单

### 3.1 多线程安全契约与错误栈清理铁律

1. **自动初始化与内置锁**：OpenSSL 3.x 默认使用原生平台线程原语自动完成初始化与内部加锁，无需旧版锁回调（[`OPENSSL_init_ssl(3)`](https://docs.openssl.org/man3/OPENSSL_init_ssl/)、[`openssl-threads(7)`](https://docs.openssl.org/man7/openssl-threads/)）。
2. **`SSL_CTX*` 冻结后多线程只读共享**：在首次 `SSL_new(ctx)` 之前完成全部配置（协议版本、证书链、私钥校验等）；之后视为**只读工厂对象**，可安全地被多个 Sub-Reactor I/O 线程并发调用 `SSL_new(ctx)`（[`openssl-threads(7)`](https://docs.openssl.org/man7/openssl-threads/)）。
3. **每连接 `SSL*` / `BIO*` 单 I/O 线程独占**：`SSL*` 与其拥有的 `rbio`/`wbio` 非线程安全，随连接绑定并严格限定在所属唯一 I/O 线程操作；业务线程回写明文响应必须按报告 01 §2.3 通过互斥队列 + `eventfd`（携带 `connId`）投递回所属 Loop 再执行 `SSL_write_ex()` 与排空 `wbio`。
4. **线程局部错误栈清理铁律**：
   - 错误栈为**线程局部（per-thread）**（[`ERR_get_error(3)`](https://docs.openssl.org/man3/ERR_get_error/)）。
   - 每次 TLS 调用前**必须**执行 `ERR_clear_error()`，防止同线程前一个连接残留的错误码污染当前连接的 `SSL_get_error()` 判定（[`SSL_get_error(3)`](https://docs.openssl.org/man3/SSL_get_error/)）。
   - 致命错误记录时**必须**用 `while (unsigned long e = ERR_get_error())` 完全排空，格式化使用线程安全的 `ERR_error_string_n(e, buf, sizeof(buf))`（避免 `ERR_error_string(e, nullptr)` 静态缓冲风险）。

### 3.2 首版 TLS 配置基线（最小可用、失败即终止）

1. **协议方法与最低版本**：
   - 使用 `SSL_CTX_new(TLS_server_method())`（[`SSL_CTX_new(3)`](https://docs.openssl.org/man3/SSL_CTX_new/)）。
   - 调用 **`SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)`** 并检查返回值 `== 1`（[`SSL_CTX_set_min_proto_version(3)`](https://docs.openssl.org/man3/SSL_CTX_set_min_proto_version/)），替代易反转的 `SSL_OP_NO_*` 位掩码；不设 max 则默认支持到库最高版本 TLS 1.3。
   - 按需关闭压缩与重协商（如 `SSL_OP_NO_COMPRESSION`、`SSL_OP_NO_RENEGOTIATION`）；**保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认关闭**（§1.2）。
   - **保留 OpenSSL 默认写模式**（不设 `SSL_MODE_ENABLE_PARTIAL_WRITE` / `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`，§2.2）。
2. **默认密码套件**：
   - **首版直接使用目标 Linux 环境链接的 OpenSSL 3.x 默认密码套件**，不手写自定义 `SSL_CTX_set_cipher_list` / `SSL_CTX_set_ciphersuites` 字符串（避开静默忽略拼写错误的风险，也不提前引入策略维护负担）。
3. **启动证书与私钥加载 + Fail-Fast**：
   - 按顺序执行以下三步，**任一步失败（返回值 `<= 0` 或 `!= 1`）立即排空错误栈、记录日志并终止 HTTPS 初始化**：
     1. `SSL_CTX_use_certificate_chain_file(ctx, chainPath)`（PEM 格式，叶子证书在前、中间证书在后，[`SSL_CTX_use_certificate(3)`](https://docs.openssl.org/man3/SSL_CTX_use_certificate/)）；
     2. `SSL_CTX_use_PrivateKey_file(ctx, keyPath, SSL_FILETYPE_PEM)`（[`SSL_CTX_use_certificate(3)`](https://docs.openssl.org/man3/SSL_CTX_use_certificate/)）；
     3. **`SSL_CTX_check_private_key(ctx)`**（校验当前证书公钥与私钥一致性，返回 `1` 方为成功，[`SSL_CTX_use_certificate(3)`](https://docs.openssl.org/man3/SSL_CTX_use_certificate/)）。

### 3.3 目标 Linux 部署环境验证清单（待实测记录）

实施与部署前，必须在**目标 Linux 容器/服务器实际链接的 OpenSSL 3.x 环境**上完成并记录以下 3 项验证：

1. **实际版本与编译选项**：记录 `openssl version -a` 与实际动态链接的 `libssl.so.3` / `libcrypto.so.3` 版本、系统默认配置及 TLS 1.2/1.3 可用性。
2. **默认 TLS 1.2 / 1.3 握手**：分别用 TLS 1.2 与 TLS 1.3 客户端验证与服务端默认配置的完整握手、大响应（>16 KiB 分块）传输、正常 `close_notify` 关闭及裸 TCP 断开（确认报 `SSL_R_UNEXPECTED_EOF_WHILE_READING`）。
3. **证书与私钥不匹配 fail-fast**：传入不匹配的证书链与私钥文件，验证 `SSL_CTX_check_private_key()` 失败时进程/模块立即终止 HTTPS 初始化并完整打印错误栈。

### 3.4 留作后续评估与移交项

- **后续评估项**：
  - **kTLS**（内核 TLS 卸载，如后续有极致吞吐或 `SSL_sendfile` 诉求再评估）；
  - **BIO pair（`BIO_s_bio`）**（仅当性能剖析证明 `BIO_s_mem` 的 `BUF_MEM` 扩容/搬移成为热点时评估）；
  - **手写密码套件列表**（仅当安全合规有显式白名单要求时引入，届时需区分 `SSL_CTX_set_cipher_list` 与 `SSL_CTX_set_ciphersuites` 并加单测防止拼写静默忽略）。
- **移交项**：
  - **`RAND_bytes` / `RAND_priv_bytes` 与 Session ID 随机数生成细节**：已从本报告移出，统一移交至 Session 管理调研（**Ticket `07`**）覆盖。

---

## 4. `Kama-HTTPServer` 已知 SSL 缺陷逐项核查表

对照 [`../../../docs/reference/kama-pitfalls.md`](../../../docs/reference/kama-pitfalls.md) 第 5 节与只读参考源码（绝不修改 `Kama-HTTPServer/`）：

| 参考源码位置 | 实际缺陷现象 | 违反的 OpenSSL 3.x 规范 / 风险 | 自研框架对策（对齐 §1–§3） |
| --- | --- | --- | --- |
| `HttpServer.h:142`、`HttpServer.cpp:72-73,81,97` | 多线程 I/O 下无锁读写全局 `std::map<TcpConnectionPtr, unique_ptr<SslConnection>> sslConns_` | 容器数据竞争、UB / 崩溃 | 每连接 `SSL*`/`BIO*` 随连接绑定，严格由所属单一 I/O 线程独占；跨线程操作按 `connId` 投递回所属 Loop |
| `HttpServer.cpp:161` | `HttpServer::onRequest()` 直接调用 `conn->send(&buf)` | 绕过 TLS 加密路径，HTTPS 响应明文发送 | 统一走连接发送入口；TLS 密文与明文共用底层 `send()`/`sendmsg()` + `MSG_NOSIGNAL` |
| `SslConnection.cpp:54-56`、`HttpServer.cpp:112` | `SslConnection` 覆盖 `setMessageCallback` 并传递局部栈缓冲，而 `HttpServer.cpp:112` 又读取空的 `getDecryptedBuffer()` | 嵌套回调错乱、解密路径断裂 | 明确单向数据流：`recv` 密文 → 喂 `rbio` → `SSL_read_ex` → 连接明文缓冲 → HTTP 解析器 |
| `SslContext.cpp:101-118` | `setupProtocol()` 配置 `TLS_1_2` / `TLS_1_3` 时反而设置了 `SSL_OP_NO_TLSv1_2` / `SSL_OP_NO_TLSv1_3` | **协议选项完全反转**，禁用目标版本 | 改用 `SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)` 并检查返回值 `== 1` |
| `SslContext.cpp:38-41`、`SslConfig.cpp:7`、`SslContext.cpp:122-130` | 默认手写 `"HIGH:!aNULL:!MDS"`（`"MDS"` 疑似 `"MD5"` 拼写错误）；未校验弱套件剔除结果；硬编码 `SSL_OP_CIPHER_SERVER_PREFERENCE` | 拼写错误会被 OpenSSL 静默忽略 | **首版使用目标 Linux 环境默认密码套件**，不手写套件列表；手写列表留待合规需要时再引入 |
| `SslContext.cpp:62-97` | 先调 `SSL_CTX_use_certificate_file` + `SSL_CTX_use_PrivateKey_file` + `SSL_CTX_check_private_key`，之后才调 `SSL_CTX_use_certificate_chain_file` 且未再校验私钥 | 最终生效的证书链未重新做私钥匹配校验 | 统一按 `SSL_CTX_use_certificate_chain_file` → `SSL_CTX_use_PrivateKey_file` → `SSL_CTX_check_private_key` 顺序执行，任一步失败即终止 HTTPS 初始化 |
| `SslConnection.cpp:45` | 使用 `SSL_set_bio(ssl_, readBio_, writeBio_)`，且未显式调用 `BIO_set_mem_eof_return(readBio_, -1)` | 依赖易误用的 `SSL_set_bio` 分支语义与默认 EOF 行为 | 改用 `SSL_set0_rbio` / `SSL_set0_wbio`（失败路径正确释放）+ 初始化显式 `BIO_set_mem_eof_return(rbio, -1)` |
| `SslConnection.cpp:102-119` | `onRead()` 在 `ESTABLISHED` **未把新收密文写入 `readBio_`**；仅单次读 4096B；不调 `SSL_get_error()`；不排空 `writeBio_`；未处理 `recv() == 0` EOF 传递 | 后续密文丢失、多 record 滞留、TLS 1.3 `KeyUpdate`/重协商卡死、对端 TCP EOF 后卡死等超时 | 先喂密文（受入站硬上限约束）→ 循环 `SSL_read_ex` 至 `WANT_READ`/`ZERO_RETURN`/致命错误 → 每次调用后排空 `wbio`；**收到 `recv() == 0` 时先喂完遗留密文、再调用 `BIO_set_mem_eof_return(rbio, 0)`、再继续推进 TLS** |
| `SslConnection.cpp:122-155` | `handleHandshake()` 未排空 `writeBio_`；失败仅调一次 `ERR_get_error()`；出错直接 `conn_->shutdown()` | 握手响应发不出导致必挂死；错误栈残留污染后续连接；未区分致命错误 | 握手返回 `1` 或 `WANT_*` 均须排空 `wbio`（成功时顺带尝试 `SSL_read_ex`）；失败先同线程 `SSL_get_error()`，致命错误禁调 `SSL_shutdown()` 并循环排空 `ERR_get_error()` 后直接关闭 TCP |
| `SslConnection.cpp:49-51, 74-96` | 开启了 `ENABLE_PARTIAL_WRITE \| ACCEPT_MOVING_WRITE_BUFFER` 却未实现重试队列；用 `SSL_write()`；**第 82 行把 `SSL_get_error()` 枚举值传给 `ERR_error_string()`**；4096B 栈缓冲无上限控制 | 大报文丢失数据、违背重试契约、错误日志输出垃圾文本、缓冲无上限可耗尽内存 | **保留 OpenSSL 默认写模式**（不开启上述两个 mode）+ **固定 ≤16 KiB 在途明文分块** + `SSL_write_ex()`；`WANT_*` 保留原地址/内容/长度重试，成功才推进偏移；施加进站与出站硬上限，超限直接关闭 |
| `SslConnection.cpp` 全局 | 每次 TLS 调用前**未调用 `ERR_clear_error()`**；无 `SSL_shutdown()` 状态机与关闭/排空超时 | 线程局部旧错误码污染 `SSL_get_error()`；缺少 `close_notify` 有序排空与超时兜底 | 调用前必 `ERR_clear_error()`；失败紧接着同线程 `SSL_get_error()` 再处理 BIO；`SSL_shutdown() == 0` 为正常中间态**禁调 `SSL_get_error()`**；`close_notify` 排进同一条 `outputBuffer_` 经 `EPOLLOUT` 发完再关 TCP，并以 `std::multimap<Deadline, ConnId>` 设截止时间 |
| `SslConnection.cpp:9-16, 159-244` | 存在 `createCustomBioMethod()`、`bioWrite`/`bioRead`/`bioCtrl`、`onEncrypted`/`onDecrypted` 等未接入死代码 | 增加维护负担并掩盖真实数据流 | 完全移除无用自定义 BIO 与冗余回调/缓冲 |

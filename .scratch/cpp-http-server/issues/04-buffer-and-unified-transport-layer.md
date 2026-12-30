# 用户态 Buffer 设计与明文 TCP / TLS 统一传输层抽象

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 02, 03
Blocking-Links: [OpenSSL 3 非阻塞内存 BIO 握手、加解密循环与关闭状态机调研](./02-openssl3-nonblocking-memory-bio.md), [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md)

## Question

结合 [OpenSSL 3 非阻塞内存 BIO 握手、加解密循环与关闭状态机调研](./02-openssl3-nonblocking-memory-bio.md) 与 [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md)，敲定字节流缓冲与传输层安全封装，根除参考项目 `sslConns_` 全局无锁 map 与 `HttpServer::onRequest()` 绕过加密发包的架构缺陷：

1. **用户态 `Buffer` 内存模型与零拷贝视图边界**：选用连续动态数组（`readerIndex` / `writerIndex` + `readv` 栈上 `extrabuf` 聚散读）还是分块缓冲？`Buffer` 如何向 HTTP 解析层安全暴露 `std::string_view`，以及何时可以腾挪/扩容内存而不使视图悬空？慢客户端导致发送缓冲堆积时的**高水位背压 / 上限断连策略**如何设定？
2. **明文 TCP 与 TLS 的统一接入形态**：是在单连接内部组合可选的协议编解码/传输层策略（如 `TransportStream`：Plain vs OpenSSL 3 TLS），还是在连接类层级做多态？在 OpenSSL 3 下最终采用**内存 BIO** 还是**非阻塞 Socket BIO**？
3. **单连接线程内无锁收发与关闭流程**：TLS 握手阶段、加密数据分片接收（含 `recv()==0` 时先喂完密文再切换 `BIO_set_mem_eof_return(rbio, 0)` 推进 TLS）、固定 ≤16 KiB 分块默认写模式重试与缓冲硬上限（进站密文总量；出站 = 待加密明文 + `wbio` + `outputBuffer_`），以及主动关闭时将 `close_notify` 排入同一发送队列经 `EPOLLOUT` 彻底交给内核后再关 TCP（并由 `std::multimap<Deadline, ConnId>` 定时限时），如何统一收敛到单连接所属 I/O 线程的状态机中而无需任何全局连接锁？

## Answer

经两轮访谈与四项关键边界复核，用户态 `Buffer` 与明文 TCP / OpenSSL 3 TLS 统一传输层架构契约收敛如下（核心分层与 Memory BIO 权衡详见 [ADR-0003](../../../docs/adr/0003-socket-free-transport-and-memory-bio-tls.md)）：

1. **`Buffer` 内存布局、`readv()` 零预算守卫与 `std::string_view` 借用契约**：
   - 采用单段连续 `std::vector<char>` + `readerIndex_`/`writerIndex_` 游标（去掉 Muduo 式固定 8 字节 prepend 预留），**严格区分 `vector::size()` 与 `vector::capacity()`**：`writableBytes() == storage_.size() - writerIndex_`，绝不越过 `size()` 写入未初始化的 `capacity()` 区域；空间不足时优先前移可读区复用已消费前端空间，不够再 `resize()`。
   - 空载缩容：默认初始容量 `4 KiB`；当 `readableBytes() == 0 && storage_.capacity() > shrinkThreshold`（默认 `64 KiB`）时，通过 `std::vector<char>(kInitialSize).swap(storage_)` 强制归还多余堆容量（不依赖非强制的 `shrink_to_fit()`），并重置 `readerIndex_ = writerIndex_ = 0`。
   - `readv()` 栈上 `64 KiB` `extrabuf` 聚散读护栏：
     - **`remainingReadBudget == 0` 时立即结束本轮读取**，严禁调用 `readv()` 后将返回 `0` 误判为 TCP EOF；
     - 保证单次 `stepBudget = min(remainingReadBudget, sizeof(extrabuf))`（且不超过目的缓冲剩余可用额度），确保两个 `iovec` 长度之和绝不超过 `stepBudget`；
     - 若第一段 `vec0 = min(writableBytes(), stepBudget)` 为 `0`，直接使用单个 `iovec` 指向 `extrabuf` 前 `stepBudget` 字节。
   - `Buffer::readableView()` 返回**严格临时只读借用 `std::string_view`**，对该 `Buffer` 的任何修改操作（`retrieve`/`append`/`compact`/`shrink`）均立即使其失效。

2. **`Connection` 与无 socket 依赖的 `Transport` 架构边界**：
   - **`Connection`**（归属单一 I/O 线程独占）统一持有 `UniqueFd`、`wireOutputBuffer_`、`appInputBuffer_`、每轮收发预算、超时定时器与 `epoll` 事件维护；对外仅暴露统一的 `send()` 与 `closeGracefully()`，彻底根除上层绕过 TLS 直写 socket 或全局无锁 `sslConns_` map 的可能。
   - 传输编解码抽为无 socket 依赖的策略接口 **`Transport`**（`Connection` 内部组合 `std::unique_ptr<Transport>`：`PlainTransport` / `TlsTransport`），只负责“线缆字节 ↔ 应用明文字节”的协议推进与关闭状态机：`PlainTransport` 直通且不承担 `SSL*` 内存体积；`TlsTransport` 独占 `SSL*`、`rbio`/`wbio` 与固定在途块缓冲，支持在 GoogleTest 中脱离真实 socket 用纯内存喂字节做确定性单测。

3. **入站可观测水位、保活推进路径与独立应用层硬上限**：
   - 入站未消费水位统计：明文为 `appInputBuffer_.readableBytes()`；TLS 为 **`totalInboundPending = appInputBuffer_.readableBytes() + BIO_ctrl_pending(rbio) + SSL_pending(ssl)`**（明确该和仅覆盖可观测积压，部分未处理的半条记录可能已进入 OpenSSL 内部缓冲，参考 [OpenSSL `SSL_pending`](https://docs.openssl.org/3.0/man3/SSL_pending/)）。
   - **高水位暂停必须保留推进路径**：默认 `readHighWaterMark = 256 KiB`、`readLowWaterMark = 128 KiB`。**绝不无条件在触达高水位时摘除 `EPOLLIN`**——每当当前合法请求或必要的 TLS 协议操作（`Handshaking`、`WANT_READ`、`Closing`，或当前请求头/体仍需更多输入才能前进，例如“合法请求头缺最后一字节 + 半条 TLS record 将总水位推到高水位”的交错场景）确实需要更多输入时，必须在本轮预算、目的缓冲剩余额度与硬上限内继续读取；仅当消费端暂停解析（如单飞卸载）且无待推进 TLS 读需求时才暂停 `EPOLLIN`，回落至 `readLowWaterMark` 以下再恢复并主动推进已有缓冲。
   - **独立硬上限保护**：增设独立的应用层入站硬上限 **`maxAppInputBytes`**（默认 `1 MiB`，且 `>= readHighWaterMark`）与 TLS 进站密文硬上限 **`maxTlsInputBytes`**（默认 `256 KiB`）。因协议推进保持/恢复 `EPOLLIN` 绝不意味着允许应用缓冲或密文缓冲无界增长，任一硬上限触发即直接走异常关闭（禁调 `SSL_shutdown()`）。
   - **向协议票据 `05` 移交约束**：配置须满足 `readHighWaterMark >= maxHeaderBytes`，且解析器必须支持对合法大请求体的**增量消费**。

4. **出站统一统计、防溢出先校验再搬运、写节拍与 `writeStallTimeout` 统一监测**：
   - 首版面向非流式 HTTP/1.1，仅保留 `4 MiB` 应用出站硬上限，不引入 Muduo 式软 `HighWaterMarkCallback`。
   - 统一出站待发量：明文 `wireOutputBuffer_.readableBytes()`；TLS **`pendingPlaintext_.readableBytes() + inflightLen_ + BIO_ctrl_pending(wbio) + wireOutputBuffer_.readableBytes()`**（完整计入在途 `inflightChunk_` 数据，零遗漏）。
   - **防整数溢出校验与协议预留余量**：应用层 `Connection::send()` 准入采用防溢出减法比较（`total <= maxWriteBufferBytes && newBytes <= maxWriteBufferBytes - total`，默认 `maxWriteBufferBytes = 4 MiB`）；内部为 TLS record 封装开销与 `close_notify` 预留 **`tlsWriteHeadroom`**（默认 `64 KiB`），各项求和及 `maxWriteBufferBytes + tlsWriteHeadroom` 内部保护上限均采用防溢出算术。
   - **默认写模式固定 `16 KiB` 在途分块与写重试优先权**：`TlsTransport` 仅在首次需要写入时懒分配一次 `16 KiB` `inflightChunk_`，至连接销毁永不重分配；TLS 握手完成前禁止调用 `send()`；`SSL_write_ex()` 返回 `SSL_ERROR_WANT_WRITE` / `SSL_ERROR_WANT_READ` 后锁定原地址/内容/长度并优先重试原写操作，绝不随意插入 `SSL_shutdown()`、新写块或其他可能触发 TLS I/O 的操作。
   - **全路径先校验再搬运 `wbio`、加密节拍与预算耗尽续推**：
     - **任何**可能产生 TLS 输出的 SSL I/O（握手/读/写/关闭），只要未进入立即销毁路径（失败时须先同线程调用 `SSL_get_error()`），都必须先把 `BIO_ctrl_pending(wbio)` 计入总待发量并确认未超内部保护阈值，**校验通过后再搬运至 `wireOutputBuffer_`**（超限直接异常关闭）；
     - 开始下一块 `≤ 16 KiB` 加密前检查剩余保护空间；当 `wireOutputBuffer_` 密文积压较大（默认达到 `64 KiB` 节拍水位）时优先发送已有密文而非继续提前加密；
     - 明文与 TLS 在 `wireOutputBuffer_` 原空时均保留受 `64 KiB` 预算约束的队空直写 Fast Path；普通 `BIO_s_mem` 写侧自动扩容，慢 socket 的 `EAGAIN` 由线缆发送队列 `wireOutputBuffer_` 与按需 `EPOLLOUT` 承接；
     - **若本轮因发送预算用尽而停止、`wireOutputBuffer_` 恰好清空（按需摘除 `EPOLLOUT`）但仍有可加密明文（`pendingPlaintext_` / `inflightLen_` 非空），必须主动向归属 `EventLoop` 安排下一轮推进**，避免再无事件触发导致剩余明文停滞。
   - **`writeStallTimeout` 统一状态监测**：覆盖握手、读触发控制消息、`Connection::send()`、`SSL_shutdown()` 等**所有**出站密文/明文来源——仅当 `totalOutboundPending()` 由 `0 → >0`（且直写 Fast Path 后仍 `> 0`）时启动；**仅当底层 socket `send()` 实际写出 `> 0` 字节时**滑动刷新（追加数据或用户态搬运绝不刷新）；总量归 `0` 时清除。

5. **全局关闭期限、显式 `DrainingOutput` → `Closing` 与明文 / TLS 1.2 / TLS 1.3 差异化关闭**：
   - **关闭期限从首次决定关闭起算**：`closeDeadline = min(closeStartedAt + shutdownTimeout, drainDeadline)` 统一覆盖等待已接纳响应（TLS 1.3）、`DrainingOutput` 与 `Closing` 全过程，防止慢客户端靠零星发送不断刷新 `writeStallTimeout` 无限拖延关闭。
   - **显式区分 `DrainingOutput`（尾响应与 `close_notify` 排空期）与 `Closing`（TCP 半关闭读弃期）**：`SSL_SENT_SHUTDOWN` 在尝试发送时即可能置位（参考 [OpenSSL `SSL_shutdown`](https://docs.openssl.org/3.0/man3/SSL_shutdown/)），不得单凭它或 `totalOutboundPending() == 0` 直接半关闭；必须同时确认处于 `DrainingOutput`、全部已准入明文与在途分块加密完成、TLS 本端 `close_notify` 已实际生成并排入有序队列、且整条有序发送队列已彻底交给内核 TCP（`totalOutboundPending() == 0`），才调用 `shutdown(fd, SHUT_WR)`、清空废弃 `appInputBuffer_` 并迁入 `Closing`。
   - **TCP 半关闭统一，读弃逻辑按明文与 TLS 区分**：
     - **明文 `Closing`**：绕过协议层，在剩余 `closeDeadline` 内按每轮读预算循环 `recv()` 读入栈丢弃缓冲，直至 `recv() == 0`（TCP EOF，参考 [RFC 9112 §9.6](https://www.rfc-editor.org/rfc/rfc9112.html#section-9.6)）、致命错误或超时后执行四步销毁；
     - **TLS 主动 `Closing`**：喂入 `rbio` 并循环 `SSL_read_ex()` 读入栈丢弃缓冲（不用第二次裸 `SSL_shutdown()`，防流水线应用数据导致失败）；**收到对端 `close_notify`（`SSL_ERROR_ZERO_RETURN`）后，仍在剩余 `closeDeadline` 内继续有界读弃至实际 TCP EOF（`recv() == 0`）**（避免单次 `recv()` 仅读到部分字节或遇 `EAGAIN`），或遇致命错误/超时后四步销毁；若先收到 `recv() == 0` 则执行三步法（喂完遗留密文 → `BIO_set_mem_eof_return(rbio, 0)` → 跑完 `SSL_read_ex()` 区分合法 `close_notify` 与 `SSL_R_UNEXPECTED_EOF_WHILE_READING`）后四步销毁。
   - **对端先发 `close_notify`（被动关闭）的 TLS 1.2 vs TLS 1.3 写约束**：
     - **TLS 1.2**（[RFC 5246 §7.2.1](https://www.rfc-editor.org/rfc/rfc5246.html#section-7.2.1)）：丢弃尚未交给 TLS 的 `pendingPlaintext_`，不等待 Worker 完成新响应，尽快回复 `close_notify` 并关闭；若已有未发完的密文记录或未完成的 TLS 写重试（`inflightLen_ > 0` / `pendingWriteNeed_ != None`）导致无法安全回告，**绝不破坏 OpenSSL 重试约束或在截断记录后拼接 alert**，直接走异常关闭（禁调 `SSL_shutdown()`）；
     - **TLS 1.3**（[RFC 8446 §6.1](https://www.rfc-editor.org/rfc/rfc8446.html#section-6.1)）：冻结新请求接纳，进入受 `closeDeadline` 约束的半关闭等待子态，**仅允许此前已完整接收并按策略接纳、且序号匹配的响应（含在途 Worker 任务）在期限内登记**，随后迁入拒绝应用写入的 `DrainingOutput` 回复本端 `close_notify` 并排空关闭；
     - **共同红线**：两者均立即禁止接纳新的不完整请求，并对 Worker 迟到结果校验连接状态与请求序号，不可投递时安全丢弃并归还 **Offload Quota**。

6. **`TlsContext` 首版安全基线与目标环境验证**：
   - 使用 `SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)` 明确将 **`TLS1_2_VERSION` 设为最低协议版本**并严格检查返回值 `== 1`（参考 [OpenSSL `SSL_CTX_set_min_proto_version`](https://docs.openssl.org/3.0/man3/SSL_CTX_set_min_proto_version/)）；默认密码套件以目标 Linux 环境实际链接的 OpenSSL 3.x 及其部署配置为准（不手写列表）。
   - 启动期依次加载证书链、私钥并校验 `SSL_CTX_check_private_key()`（任一步失败即 fail-fast），冻结为多线程只读共享 `SSL_CTX*`；显式开启 `SSL_OP_NO_COMPRESSION` 与 `SSL_OP_NO_RENEGOTIATION`，保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认关闭。
   - 首版单个 `Server` 实例监听单端点（`ServerConfig` 含 `std::optional<TlsConfig>`），不做 SNI、证书热重载与 ALPN 协商；目标 Linux 环境须**分别实测验证 TLS 1.2 与 TLS 1.3** 的握手、分块传输、对端先关行为与异常断链。

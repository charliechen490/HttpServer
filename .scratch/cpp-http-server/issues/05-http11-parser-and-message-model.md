# HTTP/1.1 增量解析状态机、报文零拷贝边界与协议安全防御

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 04
Blocking-Links: [用户态 Buffer 设计与明文 TCP / TLS 统一传输层抽象](./04-buffer-and-unified-transport-layer.md)

## Question

基于 [用户态 Buffer 设计与明文 TCP / TLS 统一传输层抽象](./04-buffer-and-unified-transport-layer.md) 确定的 `Buffer` 与连接模型，并逐条对照 `docs/reference/kama-pitfalls.md` 第 1 节，敲定 HTTP/1.1 协议核心设计：

1. **报文对象所有权与 `std::string_view` 使用边界**：解析过程中如何利用 `std::string_view` 实现零拷贝切片，而进入 `HttpRequest` 对象后各字段（Method、Path、Query、Headers、Body）是持有独立存储、共享切片缓冲还是分阶段物化（需确保即使 Handler 被派发到工作线程池或同一 Keep-Alive 连接继续接收后续字节也绝对安全）？Header 大小写不敏感比较/查找采用何种容器与归一化方案？
2. **HTTP/1.1 特性覆盖与恶意报文防御**：除完整覆盖常用 HTTP 方法（含 `HEAD`、`PUT`、`DELETE`、`OPTIONS`）与严格无异常整数解析（如 `std::from_chars` 校验 `Content-Length`）外，是否支持 `Transfer-Encoding: chunked` 与单次读取多请求粘包/Pipelining？请求行最大长度、Header 最大数量与总字节数、最大请求体大小的防御阈值与对应 HTTP 错误响应策略是什么？（并落实传输层契约：校验 `readHighWaterMark >= maxHeaderBytes`，且确保合法大请求体可由解析器增量消费而不触发 `maxAppInputBytes` 硬上限）
3. **`HttpResponse` 序列化契约与连接复用重置**：如何从类型设计上杜绝空版本号/缺失状态短语/漏算 `Content-Length`（尤其注意 `HEAD` 与 `204`/`304` 的特殊规则），并保证 Keep-Alive 复用 `reset()` 时不遗漏任何字段？静态文件响应与防路径穿越（`..`）在框架层提供到什么粒度？

## Answer

经两轮访谈与 RFC 9110 / RFC 9112 及 Linux 系统调用边界复核，HTTP/1.1 增量解析状态机、报文对象模型与协议安全防御契约收敛如下（本票据不新增 `GLOSSARY.md` 条目与 ADR）：

1. **`HttpRequest` 所有权边界、增量消费与 `HeaderMap` 抽象**：
   - 解析期使用 `Buffer::readableView()`（`std::string_view`）做零拷贝扫描与语法校验，解析完成后物化为 `HttpRequest` 自有存储（`enum class HttpMethod`、`enum class HttpVersion`、`std::string` 字段与 `HeaderMap`），与 **Connection** 的 `appInputBuffer_` 零生命周期耦合，可安全 `std::move` 至 **Worker Pool** 或经 Keep-Alive 复用。
   - **请求体增量消费与防内存放大**：`Content-Length` 与 `chunked` 请求体均随字节到达增量搬运进 `HttpRequest::body_` 并即时 `retrieve()`，兑现传输层契约（合法大请求体不触碰 `maxAppInputBytes = 1 MiB` 硬上限）；**禁止按 `Content-Length` 盲目 `body_.reserve(cl)`**，初始预留封顶为 `min(cl, 64 KiB)` 后渐进追加，防慢速大声明放大内存。
   - **卸载期保留序列化上下文**：`std::move(request)` 交给 **Worker Pool** 后，归属 Loop（或任务上下文）须独立保留 `method`（如 `HEAD`）、`HttpVersion` 与连接关闭/复用判定，避免结果回投序列化时丢失上下文。
   - **共享 `HeaderMap` 与严格入/出站校验**：请求与响应共享扁平 `std::vector<std::pair<std::string, std::string>>` 存储的 `HeaderMap`，键名归一化为 **ASCII 小写**（大小写不敏感查找、保序、零哈希节点堆分配、原生支持多值头如 `Set-Cookie`/`Cookie`），提供 `get()` / `getAll()` / `set()` / `add()` / `remove()` / `has()`；对外 `set()` / `add()` 采用无异常控流并返回 `[[nodiscard]] bool`（校验 `name` 非空且全为 RFC 9110 `tchar`，`value` 不含 `\r`/`\n`/`\0` 及除 HTAB 外的控制字符，非法则拒绝修改）；入站解析严格按 RFC 9110 §5.5 / §5.6.2 与 RFC 9112 §5.1 校验 `tchar`、禁止冒号前空白、拒绝除 HTAB 外控制字符，通过后走内部受控插入路径避免重复扫描。

2. **HTTP/1.1 协议覆盖、Request-Target 分层、`chunked` 与 Request Smuggling 防御**：
   - **方法与版本**：单一映射表覆盖 `GET`、`HEAD`、`POST`、`PUT`、`DELETE`、`OPTIONS`、`PATCH`（杜绝映射遗漏 `HEAD`），未识别方法返回 `501 Not Implemented`（已知方法不被目标路由支持由路由层返回 `405 Method Not Allowed`）；支持 `HTTP/1.1`（默认 Keep-Alive，强制恰好 1 个非空 `Host` 头，缺失或重复返 `400`）与 `HTTP/1.0`（默认 close，遇 `Connection: keep-alive` 保活）；其余 `HTTP/x.y` 返 `505 HTTP Version Not Supported`，非法格式返 `400`。
   - **Request-Target 形态与未解码分层**：严格拒绝请求行前导空行（0 个 `\r\n` 容忍 → `400`）；首版刻意缩窄范围，支持标准 **origin-form**（以 `/` 开头，拒空格/控制字符/`\0`/`#`）与仅限 `OPTIONS` 的 **asterisk-form**（`OPTIONS *`），代理形态（`absolute-form`、`authority-form`）统一拒为 `400`（注明为相对于 RFC 9112 §3.2.2 的首版有意收敛）。解析层保留未解码的 `rawTarget_`、`rawPath_`、`rawQuery_`，不做提前百分号解码或路径归一化；Query 提供按需懒解析（支持多值与 `application/x-www-form-urlencoded` 将 `+` 转空格），**严禁与路径纯百分号解码共用同一函数**（路径中的 `+` 必须原样保留）。
   - **Body Framing、`chunked` 与走私红线**：帧界定完全由 `Content-Length`/`Transfer-Encoding` 决定（不限于 `POST`/`PUT`）；首版支持完整增量 `Transfer-Encoding: chunked` 解码。无异常数值解析使用 `std::from_chars` 并同时校验非空切片上的 **`ec == std::errc{} && ptr == end`**（解析 chunk-size 前先按 `;` 切离 chunk-ext）；`Transfer-Encoding` 与 `Connection` 均遍历 `getAll(...)` 拆分逗号列表并大小写不敏感解析（`Transfer-Encoding` 仅当总计恰好单个 `chunked` 时放行，否则 `501 + close`；`Connection` 含冲突 token 如 `keep-alive, close` 时保守按 `close` 处理）。以下情况一律 `400 + close`：同时含 `Transfer-Encoding` 与 `Content-Length`、多个或逗号分隔的 `Content-Length`、字段名与 `:` 间含空白、裸 `\n` 或 `obs-fold` 折行头。
   - **`chunked` trailer 首版语义**：严格校验 CRLF 语法（拒裸 `\n` 与 `obs-fold`）并将字节数与行数计入 `maxHeaderBytes`/`maxHeaderCount` 后丢弃，**不合并进 `HttpRequest::headers_`**。

3. **串行 Pipelining、`Expect: 100-continue`、超时切换与 `Draining` 统一口径**：
   - **串行单飞 Pipelining**：解析器每次仅消费当前单条请求精确字节，后续请求 B 留在 `appInputBuffer_`；卸载单飞期间暂停解析，响应按序入队解除单飞后主动安排有预算的本地推进（处理 `appInputBuffer_` 与 TLS/BIO 已有缓冲）。
   - **`Expect: 100-continue`**：首版按单值大小写不敏感匹配 `100-continue`（多值或未知值返 `417 + close`）；HTTP/1.0 禁止发送 `100 Continue`（忽略该头继续处理）；无体、`Content-Length: 0` 或体字节已在缓冲时省略；需发送时须在请求头校验通过（含 `Content-Length <= maxBodyBytes`）后将 `HTTP/1.1 100 Continue\r\n\r\n` 排入 **Connection** 同一 FIFO 发送队列（防插队打乱前序响应字节序），再启动 `bodyTimeout`。
   - **超时阶段精确切换**：
     - **`idleTimeout`（`60s`）**：仅在**出站待发总量归零（`totalOutboundPending() == 0`）且无残留入站请求字节**时启用（绝不在大响应尚在慢发时误触发，出站停滞由 `writeStallTimeout` 保障），到期静默关闭；
     - **`headerTimeout`（`10s`）**：收到新请求首个字节时切入，覆盖请求行与全部请求头；
     - **`bodyTimeout`（`30s`）**：请求头通过且需收体（及 `100 Continue` 入队/跳过）后切入，覆盖全部请求体与 `chunked` trailer；
     - `headerTimeout`/`bodyTimeout` 到期复用 `sendErrorAndClose(408)`（不新增连接状态；撞 `4 MiB` 出站硬上限则直走四步关闭）。
   - **`Draining` 统一口径**：进入全局 **Drain Window** 后，所有尚未准入/派发的请求（无论是否带 `Expect`）一律不再解析/派发且绝不发 `100 Continue`——对空载或未开始解析的缓冲流水线请求等待已准入响应排空后关闭，对已开始解析但未派发的半截请求统一调用 `sendErrorAndClose(503)`（受 `4 MiB` 硬上限与 `drainDeadline` 约束）。

4. **防御阈值、启动期跨层校验与错误关闭优先级**：
   - 默认阈值（可配）：`maxRequestLineBytes = 8 KiB`（URI 过长 `414`，其余行错 `400`）、`maxHeaderCount = 100`、`maxHeaderBytes = 64 KiB`（请求行 + 请求头 + `chunked` trailer，超限 `431`）、`maxBodyBytes = 10 MiB`（`Content-Length` 或 `chunked` 累计超限 `413`）。
   - **启动期 fail-fast 跨层校验**：`maxRequestLineBytes < maxHeaderBytes`，且为 TLS 预留记录开销满足 **`maxHeaderBytes + tlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`**（明文下 `tlsRecordHeadroom = 0`），同时坚守传输层契约：当前合法头/trailer 仍缺字节且未达硬上限时不被软高水位死锁。
   - **出站硬上限优先与 OOM 边界**：协议错误统一经 `sendErrorAndClose()` 附 `Connection: close` 入 FIFO 队列排空后优雅关闭（明文 `SHUT_WR` + 有界弃读 / TLS `close_notify`，受 `shutdownTimeout = 5s` 封顶）；若入队错误响应将突破 `maxWriteBufferBytes = 4 MiB` 硬上限，硬上限优先直接执行四步关闭。文档化明确单连接 `maxBodyBytes` 不等价于全局防 OOM（**Worker Pool** 并发在途大请求体内存占用受并发度约束，后续按需补全局字节配额）。

5. **`HttpResponse` 序列化不变量与 Keep-Alive 值语义重置**：
   - 构造默认 `HttpVersion::Http11`、强类型 `enum class HttpStatus` + 内置标准 reason phrase 查表，彻底消除空版本号与空状态短语。
   - **框架托管帧头与四级 `Content-Length` 优先级**：
     1. 非流式首版在序列化期剥离业务误设的 `Transfer-Encoding`；
     2. `Connection` 由连接层统一托管，并提供 **`HttpResponse::setCloseConnection(bool)`** 允许业务**单向降级为 `close`**（绝不反向覆盖为 `keep-alive`）；
     3. **`Content-Length` 与 Body 四级优先级**：(a) `1xx` / `204` 绝不输出 body 且强制剥离/不写 `Content-Length`；(b) `304` 绝不输出 body，保留业务显式 `Content-Length` 但**绝不自动补写 `0`**；(c) `HEAD`（非 `1xx`/`204`/`304`）抑制 body 字节输出，保留显式 `Content-Length` 或按 `body.size()` 自动补齐；(d) 其余响应始终以 `body.size()` 覆写唯一 `Content-Length` 防业务误填破坏 Keep-Alive 帧同步。
   - **值语义防漏重置**：废弃手写逐字段 `swap()`/`reset()`，Keep-Alive 复用直接执行 `request_ = HttpRequest{};`（同步释放大请求体堆容量）与 `state_ = ParseState{};`（所有解析计数、chunked 状态与 `100 Continue` 标记统一收口于聚合体内）。

6. **独立 `StaticFileHandler` 与 Linux 全链路防符号链接 TOCTOU**：
   - 保持 `HttpResponse` 为纯粹内存响应（删除无用 `isFile_`），首版不引入 `sendfile()` 以维持明文与 OpenSSL 3 Memory BIO 统一 **Transport** 抽象；框架提供无业务耦合的独立 `StaticFileHandler`（支持 `GET`/`HEAD` 与内置轻量 MIME 映射回退 `application/octet-stream`，首版不做目录默认 `index.html`、`ETag`/`304` 与 `Range`；首页 `/` → `/index.html` 交由路由层映射）。
   - **并发与容量约束**：正式运行与压测路径中以 **`ExecMode::WorkerPool`** 挂载（避免阻塞磁盘 I/O 卡死 **Sub Loop**）；默认 `maxStaticFileBytes <= 2 MiB`，启动校验 **`maxStaticFileBytes + headerHeadroom <= maxWriteBufferBytes`**。
   - **逐段 `openat` + `O_NONBLOCK` 防全链路符号链接 TOCTOU 与 FIFO 挂起**：仅做单次路径百分号解码（保留 `+`，拒非法 `%XX`/`%00`/`\`/`%2f`/`%5c`）并按 `/` 拆段（拒空段、`.`、`..`）→ 持有根目录 `rootFd`，中间目录逐段 `openat(curDirFd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)` → 末段 **`openat(curDirFd, lastSeg, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)`**（加 `O_NONBLOCK` 防命中命名管道 FIFO 或特殊设备节点时内核阻塞）→ 对已打开 `fd` 做 `fstat()` 校验 `S_ISREG` 与 `st_size <= maxStaticFileBytes`，并用同一 `fd` 按 `maxStaticFileBytes` 封顶读完内容；非法编码/越界返 `400`，不存在/`ELOOP`/非常规文件统一返 `404`（隐匿目录结构），超限返 `500` 并记告警日志。

7. **向路由票据 `06` 移交约束**：
   - 路由层消费未解码的 `rawPath()` 并自行对路径参数做单次纯百分号解码（绝不把 `+` 转为空格），负责区分已知方法不匹配的 `405 Method Not Allowed` 与解析层未知方法 `501`，承接 `OPTIONS *` 分发及按需将 `/` 路由至 `/index.html`。

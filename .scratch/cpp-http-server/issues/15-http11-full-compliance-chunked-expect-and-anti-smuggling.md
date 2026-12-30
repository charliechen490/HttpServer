# 15: HTTP/1.1 完整协议合规、增量 chunked、100-continue 与防走私

**What to build:** 将 HTTP/1.1 增量解析与响应序列化强化至完整 RFC 9110/9112 合规级别，交付增量请求体与 `chunked` 解码、`Expect: 100-continue`、请求走私红线防护、跨层阈值启动校验与四级 `Content-Length` 托管。

**Blocked by:** 13: 多 Sub Loop 主从 Reactor、多维超时与背压半关闭

**Status:** ready-for-agent

- [ ] 单一映射表完整覆盖 `GET`、`HEAD`、`POST`、`PUT`、`DELETE`、`OPTIONS`、`PATCH`（未知方法返 `501`）；`HTTP/1.1` 强制恰好 `1` 个非空 `Host` 头，兼容 `HTTP/1.0` 保活，不支持的 `HTTP/x.y` 返 `505`；拒绝请求行前导空行（`0` 容忍），首版仅支持 `origin-form` 与 `OPTIONS *`（代理形态返 `400`）；保留未解码 `rawTarget`/`rawPath`/`rawQuery`，Query 按需懒解析（`+` 转空格）且与路径纯百分号解码完全分离。
- [ ] 完整支持增量 `Transfer-Encoding: chunked` 解码，chunk-size 先按 `;` 剥离 chunk-ext 再用 `std::from_chars` 在非空切片上做无错全消费校验；trailer 严检 CRLF 并计入头上限与 `bodyTimeout` 后丢弃不合并进请求头；`Content-Length` 与 `chunked` 请求体均随到达增量搬运进 `HttpRequest` 并即时消费缓冲，初始预留封顶 `min(cl, 64 KiB)`。
- [ ] 严格执行请求走私 `400 + close` 红线：`TE` 与 `CL` 共存、多个或逗号分隔 `CL`、冒号前空白、裸 `\n`、`obs-fold` 折行头；多行逗号解析 `Transfer-Encoding`（仅允许恰好单个 `chunked`，否则 `501 + close`）与 `Connection`（冲突 token 保守按 `close` 处理）。
- [ ] 支持 `Expect: 100-continue`（单值大小写不敏感匹配，多值或未知返 `417 + close`，HTTP/1.0 忽略，无体或体已在缓冲时省略，需要时在头校验通过后将 `100 Continue` 排入统一 FIFO 发送队列再启动 `bodyTimeout`）；`idleTimeout` 仅在出站待发总量归零且无残留入站请求字节时激活；`headerTimeout`/`bodyTimeout` 到期复用 `sendErrorAndClose(408)`，若错误响应将突破 `4 MiB` 出站硬上限则硬上限优先直接四步关闭。
- [ ] 启动期 fail-fast 跨层校验 `maxRequestLineBytes (8 KiB) < maxHeaderBytes (64 KiB)`（URI 过长 `414`、行错 `400`、头/trailer 超限 `431`）、`maxHeaderCount (100)`、`maxBodyBytes (10 MiB)`（超限 `413`）及 `maxHeaderBytes + tlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`。
- [ ] `HttpResponse` 序列化期剥离误设的 `Transfer-Encoding`，托管 `Connection` 并提供 `setCloseConnection(bool)` 单向降级关闭，严格遵循四级 `Content-Length` 与 body 优先级（`1xx`/`204` 禁体并剥离长度 → `304` 禁体、保留显式长度绝不补 `0` → `HEAD` 抑体并保留或补齐长度 → 其余以 body 长度覆写唯一长度）。
- [ ] 完备的 `unit` 测试与真实 loopback `integration` 测试（覆盖大请求体增量消费、分片 `chunked`、走私载荷、`100-continue`、超时与四级响应头）通过 `asan-ubsan` 与 `tsan`。

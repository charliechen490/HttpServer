# 3. Buffer、无 socket Transport 与 TLS 1.2/1.3

<a id="user-space-buffer"></a>
## 用户态 Buffer、单轮预算与背压

### 问题

在默认的 `epoll` 水平触发（LT）模式下，如果不对单次读写字节数设限，一条大流量连接会独占整个 [Sub Loop](01-overview-and-reactor.md#main-loop-and-sub-loop) 的事件循环，饿死同线程上的其他 [Connection](01-overview-and-reactor.md#connection-and-connid)。如果不区分读缓冲的高低水位与出站硬上限，慢客户端或突发大报文还会把进程内存撑爆，甚至让空闲大缓冲长期占着堆内存不归还。

### 概念：连续 Buffer 与分层流控

- **[`Buffer`](../api/net.md#buffer)**：维护读写游标的连续字节缓冲区，严格区分可写边界 `size()` 与底层分配容量 `capacity()`，默认构造采用惰性分配（零堆占用，首次读写到数据时按 `kInitialSize` 分配），并通过 `writableData()` / `commitWrite()` 支持零中转拷贝直写。写空间不足时优先将可读数据前移复用；当缓冲读空且容量超过 `kShrinkThreshold`（64 KiB）时通过 `swap` 强制归还堆内存。
- **聚散读与预算守恒**：`readFd()` 借助栈上 64 KiB 临时块执行 `readv()`，严格将双 `iovec` 总长度封顶在 `maxBytes` 内。当剩余预算为 `0` 时直接返回 [`ReadFdResult`](../api/net.md#readfdresult) 且 `budgetZero == true`，不调用 `readv()`，避免把零长读取误判为对端 EOF。
- **读写预算与高低水位**：[`ServerConfig`](../api/net.md#serverconfig) 为每条 Connection 提供 `perRoundReadBudget`、`perRoundWriteBudget`、入站软高低水位（`readHighWaterMark` / `readLowWaterMark`）以及应用输入与出站写缓冲硬上限（`maxAppInputBytes`、`maxWriteBufferBytes`）。当当前报文或 TLS 状态机仍需更多入站字节才能前进时，软高水位不会死锁式暂停读事件，而是依赖硬上限兜底。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/buffer.h"

bool bufferRoundTrip() {
```

</details>

```cpp
    httpserver::Buffer buf;
    buf.append("HTTP/1.1 200 OK\r\n");
    const std::size_t n = buf.readableBytes();
    const std::string_view view = buf.readableView();
    (void)view;

    // 任意修改操作会使此前借用的 readableView() 立即失效
    buf.retrieve(n);
    return buf.empty();
}
```

有了统一的用户态字节缓冲后，下一步将明文 TCP 与加密 TLS 统一收口在无 socket 依赖的协议适配器后：[无 socket Transport 与 TransportStep 契约](#socket-free-transport)。

---

<a id="socket-free-transport"></a>
## 无 socket Transport 与 TransportStep 契约

### 问题

如果上层连接代码既直接写 socket 又在分支里判断加密状态，就极易出现“某条错误响应绕过加密直接发明文”的严重漏洞，同时 TLS 状态机与真实 socket 强耦合后无法做毫秒级确定性单元测试。

### 概念：Transport 与正交 TransportStep

- **Transport**（[`Transport`](../api/transport.md#transport)）：每条 [Connection](01-overview-and-reactor.md#connection-and-connid) 独占的无 socket 协议适配器，只负责在 `wireInput`、`appInput` 与 `wireOutput` 三个 [`Buffer`](../api/net.md#buffer) 之间转换字节，不持有 socket 描述符，也不直接操作 `epoll`。明文连接装配零 `SSL*` 开销的 [`PlainTransport`](../api/transport.md#plaintransport)，加密连接装配内部 OpenSSL 3 Memory BIO 适配器。
- **[`TransportStep`](../api/transport.md#transportstep)**：[`Transport`](../api/transport.md#transport) 的 7 个步进方法与 `state()` 快照统一返回的正交指令结构，包含五个字段：
  - `status`（[`TransportStatus`](../api/transport.md#transportstatus)）：`kOk`、`kClosed` 或 `kError`。
  - `phase`（[`TransportPhase`](../api/transport.md#transportphase)）：`kHandshaking`、`kOpen`、`kPeerClosedWritable`、`kPeerClosedReadOnly` 或 `kLocalShutdownQueued`。
  - `wireReadNeed`（[`WireReadNeed`](../api/transport.md#wirereadneed)）：`kNone`、`kForProgress` 或 `kForWrite`。
  - `needsClosingWireDiscard`：关闭态入站字节是否仍需经由 [`Transport`](../api/transport.md#transport) 识别协议关闭帧。
  - `needsOutboundFlush`：是否存在待继续刷出的内部出站数据。硬不变量：当 `wireReadNeed == WireReadNeed::kForWrite` 时，`needsOutboundFlush` 必为 `false`。

Connection 完全依赖 [`TransportStep`](../api/transport.md#transportstep) 调度 `epoll` 关注集与下一轮续跑，对明文、TLS 1.2 与 TLS 1.3 的内部差异保持盲视。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/buffer.h"
#include "httpserver/transport/transport.h"

bool stepPlainTransport() {
```

</details>

```cpp
    httpserver::PlainTransport transport;
    httpserver::Buffer wireIn;
    httpserver::Buffer appIn;
    httpserver::Buffer wireOut;

    wireIn.append("PING");
    const httpserver::TransportStep inStep = transport.onWireInput(wireIn, appIn, wireOut);
    if (inStep.status != httpserver::TransportStatus::kOk || appIn.readableView() != "PING") {
        return false;
    }

    const httpserver::TransportStep outStep = transport.writePlaintext("PONG", wireOut);
    if (outStep.status != httpserver::TransportStatus::kOk || wireOut.readableView() != "PONG") {
        return false;
    }

    const httpserver::TransportStep closeStep = transport.initiateShutdown(wireOut);
    return closeStep.phase == httpserver::TransportPhase::kLocalShutdownQueued;
}
```

明文与加密共享同一套步进接口后，下一节介绍不可变 TLS 上下文与 OpenSSL 3 Memory BIO 分层：[Memory BIO TLS 1.2/1.3 与关闭语义](#memory-bio-tls)。

---

<a id="memory-bio-tls"></a>
## Memory BIO TLS 1.2/1.3 与关闭语义

### 问题

TLS 在非阻塞场景下有两类经典陷阱：一是 `SSL_write` 在部分写失败后若下次传入不同的缓冲地址或长度，会触发 `SSL_R_BAD_WRITE_RETRY` 协议错误；二是对端先发 `close_notify` 时，TLS 1.2（RFC 5246）禁止继续发送应用明文，而 TLS 1.3（RFC 8446）允许半关闭后把已受理响应发完再发送本端 `close_notify`。

### 概念：不可变 TlsContext 与 Memory BIO 分层

- **[`TlsContext`](../api/transport.md#tlscontext)**：由 [`TlsConfig`](../api/transport.md#tlsconfig) 创建的不可变、线程安全共享 TLS 上下文，通过不透明指针隔离 OpenSSL 头文件。最低协议版本强制锁定为 [`TlsVersion::kTls1_2`](../api/transport.md#tlsversion)，默认使用目标 Linux 系统密码套件，安装非交互空口令回调立即拒绝带口令加密的 PEM 私钥（绝不阻塞等待终端口令输入），并校验完整证书链与私钥匹配性。任一步失败即返回空指针终止初始化。
- **固定在途块与出站上限记账**：每条加密连接通过 [`TlsContext::createTransport()`](../api/transport.md#tlscontext) 按 [`TlsTransportLimits`](../api/transport.md#tlstransportlimits) 创建独立传输实例。内部使用 OpenSSL 3 Memory BIO 默认写模式与懒分配的固定 16 KiB 在途分块，确保写重试地址与长度不变。出站总量完整计入待加密明文、固定在途块、`wbio` 与线缆发送缓冲，并预留 `tlsWriteHeadroom` 供 TLS 记录封装与 `close_notify` 使用。
- **协议感知关闭语义**：收到对端 `close_notify` 后，TLS 1.2 切入 [`TransportPhase::kPeerClosedReadOnly`](../api/transport.md#transportphase)，TLS 1.3 切入 [`TransportPhase::kPeerClosedWritable`](../api/transport.md#transportphase)；本端主动优雅关闭时将 `close_notify` 排入与响应相同的有序发送队列，待全部密文交给内核后再 `shutdown(SHUT_WR)`。收到真实 TCP EOF 时保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 关闭，精确区分合法 `close_notify` 与异常截断。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/transport/tls_context.h"
#include "httpserver/transport/transport.h"

#include <string>

bool initTlsContext(const std::string& certPath, const std::string& keyPath) {
```

</details>

```cpp
    httpserver::TlsConfig tlsCfg;
    tlsCfg.certChainFile = certPath;
    tlsCfg.privateKeyFile = keyPath;
    tlsCfg.maxProtocolVersion = httpserver::TlsVersion::kTls1_3;

    std::string err;
    auto ctx = httpserver::TlsContext::create(tlsCfg, &err);
    if (!ctx) {
        return false;
    }

    httpserver::TlsTransportLimits limits;
    auto transport = ctx->createTransport(limits);
    return transport != nullptr;
}
```

<details>
<summary>深入细节：跨层阈值校验与 kTlsRecordHeadroom</summary>

- [`kTlsRecordHeadroom`](../api/transport.md#ktlsrecordheadroom) 固定为 `16 KiB`（单个 TLS 记录载荷上限）。
- [`Server::start()`](../api/net.md#server) 启动期会自动校验读水位不变量：明文模式校验 `maxHeaderBytes <= readHighWaterMark <= maxAppInputBytes`，启用 TLS 时校验 `maxHeaderBytes + kTlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`，防止解密单帧后触发死锁。
- 需要为服务开启 HTTPS 并生成本地自签证书时，参考指南[为服务启用 HTTPS 与本地自签证书](../guides/enable-https.md)。

</details>

### 下一步

当单条连接既需要服务快路径请求，又需要执行磁盘 I/O 或慢计算且能安全优雅停机时，继续阅读：[4. 混合卸载与三阶段优雅停机](04-concurrency-and-shutdown.md)。

# Reference：传输层与 TLS 配置

本页记录无 socket `Transport` 抽象、`TransportStep` 指令契约、`PlainTransport` 与 OpenSSL 3 TLS 配置/上下文的全部公开导出。

---

## TlsVersion

```cpp signature
#include "httpserver/transport/tls_config.h"

enum class TlsVersion : std::uint16_t {
    kTls1_2 = 0x0303,
    kTls1_3 = 0x0304,
};
```

受支持的 TLS 协议版本枚举。框架强制最低版本为 `kTls1_2`，该枚举用于指定 `TlsConfig::maxProtocolVersion`。

相关概念：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

---

## TlsConfig

```cpp signature
#include "httpserver/transport/tls_config.h"

struct TlsConfig {
    std::string certChainFile;
    std::string privateKeyFile;
    std::optional<TlsVersion> maxProtocolVersion;
    std::size_t maxTlsInputBytes = 256 * 1024;
    std::size_t tlsWriteHeadroom = 64 * 1024;
    std::size_t ciphertextPacingWaterMark = 64 * 1024;
};
```

创建共享 `TlsContext` 与开启 HTTPS 服务所需的配置。

- `certChainFile` / `privateKeyFile`：PEM 证书链与未加密私钥路径，两者均必填且必须匹配；不支持带口令加密的 PEM 私钥（初始化时会立即非阻塞失败）。
- `maxProtocolVersion`：可选最高 TLS 版本；未设置时沿用系统 OpenSSL 3 默认上限。
- `maxTlsInputBytes`：单连接待解密 TLS 密文缓冲硬上限（默认 256 KiB）。
- `tlsWriteHeadroom`：为 TLS 记录封装与 `close_notify` 预留的出站字节余量（默认 64 KiB）。
- `ciphertextPacingWaterMark`：密文生成节流高水位（默认 64 KiB），避免一次性把大响应全部加密进内存。

相关概念：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

---

## TlsTransportLimits

```cpp signature
#include "httpserver/transport/tls_config.h"

struct TlsTransportLimits {
    std::size_t maxTlsInputBytes = 256 * 1024;
    std::size_t maxWriteBufferBytes = 4 * 1024 * 1024;
    std::size_t tlsWriteHeadroom = 64 * 1024;
    std::size_t ciphertextPacingWaterMark = 64 * 1024;
};
```

传递给 `TlsContext::createTransport()` 的单连接内存上限参数集合。`maxWriteBufferBytes` 约束待加密明文、固定在途分块、`wbio` 与线缆发送缓冲的总字节数。

相关概念：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

---

## kTlsRecordHeadroom

```cpp signature
#include "httpserver/transport/tls_config.h"

inline constexpr std::size_t kTlsRecordHeadroom = 16 * 1024;
```

单个 TLS 记录最大明文载荷余量（16 KiB），用于 `Server::start()` 校验 `maxHeaderBytes + kTlsRecordHeadroom <= readHighWaterMark`。

相关概念：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

---

## TlsContext

```cpp signature
#include "httpserver/transport/tls_context.h"

class TlsContext {
public:
    static std::shared_ptr<const TlsContext> create(const TlsConfig& config,
                                                    std::string* errorOut = nullptr);

    ~TlsContext();

    std::unique_ptr<Transport> createTransport(const TlsTransportLimits& limits = {}) const;
    const TlsConfig& config() const noexcept;
};
```

不可变、线程安全的共享 TLS 上下文，隐藏全部 OpenSSL 内部类型，不可拷贝、不可移动。

- **`create(config, errorOut)`**：强制设置最低版本 TLS 1.2、安装非交互空口令回调（拒绝带口令保护的加密 PEM 私钥而不阻塞等待 `/dev/tty`）、加载完整证书链与私钥并校验证书与私钥匹配；任一步失败返回空指针，并将诊断信息写入 `errorOut`。
- **`createTransport(limits)`**：为单条 Connection 构造独立的 OpenSSL 3 Memory BIO `Transport` 实例；可从多个 Sub Loop 并发调用。

相关概念：[Memory BIO TLS 1.2/1.3 与关闭语义](../learn/03-transport-and-tls.md#memory-bio-tls)。

---

## TransportStatus

```cpp signature
#include "httpserver/transport/transport.h"

enum class TransportStatus : std::uint8_t {
    kOk,
    kClosed,
    kError,
};
```

单次 `Transport` 步进操作的执行状态：`kOk` 表示正常推进或等待条件，`kClosed` 表示当前方向已关闭不再接受操作，`kError` 表示协议致命错误或超出安全上限，调用方应立即关闭 Connection。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

---

## TransportPhase

```cpp signature
#include "httpserver/transport/transport.h"

enum class TransportPhase : std::uint8_t {
    kHandshaking,
    kOpen,
    kPeerClosedWritable,
    kPeerClosedReadOnly,
    kLocalShutdownQueued,
};
```

协议无关的传输阶段枚举：

- `kHandshaking`：握手进行中（TLS 握手阶段）。
- `kOpen`：双向正常收发应用数据。
- `kPeerClosedWritable`：已收到对端优雅关闭，但协议允许写完已受理响应（明文半关闭与 TLS 1.3）。
- `kPeerClosedReadOnly`：已收到对端关闭且协议禁止继续写入应用数据（TLS 1.2）。
- `kLocalShutdownQueued`：本端优雅关闭信号已进入有序出站队列。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

---

## WireReadNeed

```cpp signature
#include "httpserver/transport/transport.h"

enum class WireReadNeed : std::uint8_t {
    kNone,
    kForProgress,
    kForWrite,
};
```

指示 `Transport` 对入站线缆字节的依赖类型：`kNone` 无需新增入站字节；`kForProgress` 握手或解码需要更多入站字节；`kForWrite` 写路径或关闭告警发包因底层协议状态（如 TLS `WANT_READ`）受入站字节阻塞，需待新入站字节到达后再驱动出站。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

---

## TransportStep

```cpp signature
#include "httpserver/transport/transport.h"

struct TransportStep {
    TransportStatus status = TransportStatus::kOk;
    TransportPhase phase = TransportPhase::kOpen;
    WireReadNeed wireReadNeed = WireReadNeed::kNone;
    bool needsClosingWireDiscard = false;
    bool needsOutboundFlush = false;
};
```

每次 `Transport` 步进与 `state()` 快照统一返回的正交指令对象。

- `needsClosingWireDiscard`：关闭态入站字节是否仍需经由 `Transport::discardWireInput()` 识别协议关闭帧；为 `false` 时调用方可走零拷贝栈缓冲丢弃快路径。
- `needsOutboundFlush`：是否存在尚未刷完的内部待发数据需要后续调用 `flushOutbound()`。硬不变量：当 `wireReadNeed == WireReadNeed::kForWrite` 时，`needsOutboundFlush` 恒为 `false`。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

---

## Transport

```cpp signature
#include "httpserver/transport/transport.h"

class Transport {
public:
    virtual ~Transport() = default;

    virtual TransportStep onWireInput(Buffer& wireInput,
                                      Buffer& appInput,
                                      Buffer& wireOutput) = 0;
    virtual TransportStep onWireEof(Buffer& wireInput,
                                    Buffer& appInput,
                                    Buffer& wireOutput) = 0;
    virtual TransportStep discardWireInput(Buffer& wireInput) = 0;
    virtual TransportStep discardWireEof(Buffer& wireInput) = 0;
    virtual TransportStep writePlaintext(std::string_view plaintext, Buffer& wireOutput) = 0;
    virtual TransportStep flushOutbound(Buffer& wireOutput) = 0;
    virtual TransportStep initiateShutdown(Buffer& wireOutput) = 0;

    virtual TransportStep state() const noexcept = 0;
    virtual std::size_t pendingInboundBytes() const noexcept = 0;
    virtual std::size_t pendingOutboundBytes() const noexcept = 0;
    virtual bool supportsDirectWireWrite() const noexcept;
};
```

每条 Connection 独占的无 socket 传输层抽象基类，仅在归属事件循环线程调用。

- `onWireInput()` / `onWireEof()`：消费入站线缆字节或处理真实 TCP EOF，产出应用明文至 `appInput` 并可将握手/协议帧写入 `wireOutput`。
- `discardWireInput()` / `discardWireEof()`：连接进入关闭丢弃态后消费入站字节以识别对端协议关闭帧。
- `writePlaintext()` / `flushOutbound()`：写入应用明文并向 `wireOutput` 推进加密/输出。
- `initiateShutdown()`：将本端优雅关闭信号排入有序出站流。
- `state()` / `pendingInboundBytes()` / `pendingOutboundBytes()`：无副作用只读快照与待处理字节记账，供背压水位与写上限校验使用。
- `supportsDirectWireWrite()`：仅当传输层无需字节变换且尚未排入本端关闭时返回 `true`（默认返回 `false`，TLS 恒为 `false`），允许 Connection 在出站队列为空时将明文响应直接写出至套接字并仅将未写完尾字节入队。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

---

## PlainTransport

```cpp signature
#include "httpserver/transport/transport.h"

class PlainTransport final : public Transport {
public:
    TransportStep onWireInput(Buffer& wireInput,
                              Buffer& appInput,
                              Buffer& wireOutput) override;
    TransportStep onWireEof(Buffer& wireInput,
                            Buffer& appInput,
                            Buffer& wireOutput) override;
    TransportStep discardWireInput(Buffer& wireInput) override;
    TransportStep discardWireEof(Buffer& wireInput) override;
    TransportStep writePlaintext(std::string_view plaintext, Buffer& wireOutput) override;
    TransportStep flushOutbound(Buffer& wireOutput) override;
    TransportStep initiateShutdown(Buffer& wireOutput) override;

    TransportStep state() const noexcept override;
    std::size_t pendingInboundBytes() const noexcept override;
    std::size_t pendingOutboundBytes() const noexcept override;
    bool supportsDirectWireWrite() const noexcept override;
};
```

明文 TCP 直通 `Transport` 实现，零 OpenSSL 内存开销。`onWireInput()` 将 `wireInput` 字节直接移入 `appInput`，`writePlaintext()` 直接追加至 `wireOutput`，`needsClosingWireDiscard` 恒为 `false`；在未调用 `initiateShutdown()` 前 `supportsDirectWireWrite()` 返回 `true`。

相关概念：[无 socket Transport 与 TransportStep 契约](../learn/03-transport-and-tls.md#socket-free-transport)。

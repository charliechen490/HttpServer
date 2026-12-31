#pragma once

#include "httpserver/transport/tls_config.h"
#include "httpserver/transport/tls_context.h"
#include "httpserver/transport/transport.h"
#include "httpserver/net/buffer.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include <openssl/bio.h>
#include <openssl/ssl.h>

namespace httpserver::detail {

struct SslCtxDeleter {
    void operator()(SSL_CTX* ctx) const noexcept { SSL_CTX_free(ctx); }
};

struct SslDeleter {
    void operator()(SSL* ssl) const noexcept { SSL_free(ssl); }
};

struct BioDeleter {
    void operator()(BIO* bio) const noexcept { BIO_free(bio); }
};

using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;
using UniqueBio = std::unique_ptr<BIO, BioDeleter>;

// Socket-free OpenSSL 3 Memory BIO TLS transport adapter.
// Exclusively owned by a single Connection (single EventLoop thread).
// Keeps OpenSSL's default write mode (no SSL_MODE_ENABLE_PARTIAL_WRITE or
// SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER) backed by a lazily allocated,
// fixed-address 16 KiB in-flight staging chunk.
class TlsTransport final : public Transport {
public:
    static constexpr std::size_t kInflightChunkSize = 16 * 1024;

    TlsTransport(std::shared_ptr<const TlsContext::Impl> ctxImpl,
                 UniqueSsl ssl,
                 BIO* rbio,
                 BIO* wbio,
                 TlsTransportLimits limits);
    ~TlsTransport() override = default;

    TlsTransport(const TlsTransport&) = delete;
    TlsTransport& operator=(const TlsTransport&) = delete;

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

    // Internal inspection accessors for deterministic unit tests.
    bool hadUnexpectedEof() const noexcept { return unexpectedEof_; }
    bool hasFatalError() const noexcept { return fatalError_; }
    bool hasInflightChunkAllocated() const noexcept { return inflightChunk_ != nullptr; }
    const char* inflightChunkDataForTest() const noexcept { return inflightChunk_.get(); }
    std::size_t inflightLenForTest() const noexcept { return inflightLen_; }
    int negotiatedVersionForTest() const noexcept { return negotiatedVersion_; }
    SSL* nativeSslForTest() noexcept { return ssl_.get(); }
    BIO* nativeRbioForTest() noexcept { return rbio_; }
    BIO* nativeWbioForTest() noexcept { return wbio_; }

private:
    enum class IoResult : std::uint8_t {
        kOk,
        kBlocked,
        kClosed,
        kError,
    };

    enum class BlockedInputAction : std::uint8_t {
        kContinue,
        kReturnOk,
        kReturnError,
    };

    enum class PendingWriteNeed : std::uint8_t {
        kNone,
        kWantRead,
        kWantWrite,
    };

    bool isBidirectionalShutdownComplete() const noexcept {
        return localCloseNotifyQueued_ && peerCloseNotifyReceived_;
    }
    BlockedInputAction resolveBlockedWireInput(const Buffer& wireInput,
                                               bool hitCap,
                                               bool madeProgress) noexcept;
    TransportPhase currentPhase() const noexcept;
    WireReadNeed currentWireReadNeed() const noexcept;
    bool currentNeedsClosingWireDiscard() const noexcept;
    bool currentNeedsOutboundFlush(WireReadNeed readNeed) const noexcept;
    TransportStep makeStep(TransportStatus status) const noexcept;

    bool feedRbio(Buffer& wireInput, std::size_t& fedBytes, bool& hitCap);
    bool drainWbio(Buffer& wireOutput);
    IoResult advanceHandshake(Buffer& wireOutput);
    IoResult submitInflightChunk(Buffer& wireOutput);
    IoResult retryPendingWriteIfNeeded(Buffer& wireOutput, bool onWireRead);
    IoResult encryptPendingPlaintext(Buffer& wireOutput);
    IoResult readAppData(Buffer& appInput, Buffer& wireOutput, bool fromEof);
    IoResult discardDecryptedData(bool fromEof);
    IoResult handlePeerCloseNotify(Buffer& wireOutput);
    IoResult tryEmitCloseNotify(Buffer& wireOutput);
    void markFatalError(bool checkUnexpectedEof) noexcept;
    void switchRbioToEof() noexcept;

    std::size_t pendingRbioBytes() const noexcept;
    std::size_t pendingWbioBytes() const noexcept;
    std::size_t computeOutboundTotal(const Buffer& wireOutput,
                                     std::size_t extraWbio = 0) const noexcept;
    bool isWithinInternalLimit(std::size_t wireOutputBytes,
                               std::size_t wbioPending,
                               std::size_t extra = 0) const noexcept;

    // Retains SSL_CTX* for at least the lifetime of ssl_.
    std::shared_ptr<const TlsContext::Impl> ctxImpl_;
    UniqueSsl ssl_;
    // Non-owning pointers managed by ssl_ via SSL_set0_rbio / SSL_set0_wbio.
    BIO* rbio_ = nullptr;
    BIO* wbio_ = nullptr;
    TlsTransportLimits limits_;

    // Lazily allocated once on first outbound write; never moved or reallocated.
    std::unique_ptr<char[]> inflightChunk_;
    std::size_t inflightLen_ = 0;
    PendingWriteNeed pendingWriteNeed_ = PendingWriteNeed::kNone;
    Buffer pendingPlaintext_;

    int negotiatedVersion_ = 0;
    bool handshakeComplete_ = false;
    bool handshakeWantsRead_ = true;
    bool lastReadWantedMoreWire_ = false;
    bool rbioEofSet_ = false;
    bool shutdownInitiated_ = false;
    bool shutdownWantsRead_ = false;
    bool localCloseNotifyQueued_ = false;
    bool peerCloseNotifyReceived_ = false;
    bool unexpectedEof_ = false;
    bool fatalError_ = false;
};

} // namespace httpserver::detail

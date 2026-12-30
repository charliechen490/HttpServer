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

    TransportStatus onWireInput(Buffer& wireInput,
                                Buffer& appInput,
                                Buffer& wireOutput) override;
    TransportStatus onWireEof(Buffer& wireInput,
                              Buffer& appInput,
                              Buffer& wireOutput) override;
    TransportStatus discardWireInput(Buffer& wireInput) override;
    TransportStatus discardWireEof(Buffer& wireInput) override;
    TransportStatus writePlaintext(std::string_view plaintext, Buffer& wireOutput) override;
    TransportStatus flushOutbound(Buffer& wireOutput) override;
    TransportStatus initiateShutdown(Buffer& wireOutput) override;

    bool isEncrypted() const noexcept override { return true; }
    bool isHandshakeComplete() const noexcept override { return handshakeComplete_; }
    bool isLocalShutdownQueued() const noexcept override { return localCloseNotifyQueued_; }
    bool isShutdownComplete() const noexcept override { return shutdownComplete_; }
    bool peerCloseReceived() const noexcept override { return peerCloseNotifyReceived_; }
    bool allowsWriteAfterPeerClose() const noexcept override;
    bool needsWireInput() const noexcept override;
    bool needsWireInputForWrite() const noexcept override;
    bool needsOutboundContinuation() const noexcept override;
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
    enum class PendingWriteNeed : std::uint8_t {
        kNone,
        kWantRead,
        kWantWrite,
    };

    bool feedRbio(Buffer& wireInput, std::size_t& fedBytes, bool& hitCap);
    bool drainWbio(Buffer& wireOutput);
    TransportStatus advanceHandshake(Buffer& wireOutput);
    TransportStatus submitInflightChunk(Buffer& wireOutput);
    TransportStatus retryPendingWriteIfNeeded(Buffer& wireOutput, bool onWireRead);
    TransportStatus encryptPendingPlaintext(Buffer& wireOutput);
    TransportStatus readAppData(Buffer& appInput, Buffer& wireOutput, bool fromEof);
    TransportStatus discardDecryptedData(bool fromEof);
    TransportStatus handlePeerCloseNotify(Buffer& wireOutput);
    TransportStatus tryEmitCloseNotify(Buffer& wireOutput);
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
    bool localCloseNotifyQueued_ = false;
    bool peerCloseNotifyReceived_ = false;
    bool shutdownComplete_ = false;
    bool unexpectedEof_ = false;
    bool fatalError_ = false;
};

} // namespace httpserver::detail

#include "transport/tls_transport.h"

#include <openssl/err.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace httpserver::detail {
namespace {

constexpr std::size_t kTlsRecordExpansionAllowance = 512;
constexpr std::size_t kMaxBioIoChunk =
    static_cast<std::size_t>(std::numeric_limits<int>::max());
constexpr std::size_t kReadScratchSize = 16 * 1024;
constexpr std::size_t kDiscardScratchSize = 8 * 1024;

bool tryAdd(std::size_t a, std::size_t b, std::size_t& out) noexcept {
    if (a > std::numeric_limits<std::size_t>::max() - b) {
        return false;
    }
    out = a + b;
    return true;
}

std::size_t saturatingAdd(std::size_t a, std::size_t b) noexcept {
    std::size_t out = 0;
    return tryAdd(a, b, out) ? out : std::numeric_limits<std::size_t>::max();
}

std::size_t sslPendingNonNeg(const SSL* ssl) noexcept {
    if (ssl == nullptr) {
        return 0;
    }
    const int n = SSL_pending(ssl);
    return n > 0 ? static_cast<std::size_t>(n) : 0;
}

} // namespace

TlsTransport::TlsTransport(std::shared_ptr<const TlsContext::Impl> ctxImpl,
                           UniqueSsl ssl,
                           BIO* rbio,
                           BIO* wbio,
                           TlsTransportLimits limits)
    : ctxImpl_(std::move(ctxImpl)),
      ssl_(std::move(ssl)),
      rbio_(rbio),
      wbio_(wbio),
      limits_(limits) {}

bool TlsTransport::allowsWriteAfterPeerClose() const noexcept {
    if (fatalError_ || shutdownInitiated_ || localCloseNotifyQueued_) {
        return false;
    }
    if (!peerCloseNotifyReceived_) {
        return handshakeComplete_;
    }
    // RFC 8446 §6.1: TLS 1.3 allows completing already-admitted writes after peer close_notify.
    // RFC 5246 §7.2.1: TLS 1.2 does not.
    return negotiatedVersion_ >= TLS1_3_VERSION;
}

bool TlsTransport::needsWireInput() const noexcept {
    if (fatalError_) {
        return false;
    }
    if (!handshakeComplete_) {
        return handshakeWantsRead_;
    }
    if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
        return true;
    }
    if (lastReadWantedMoreWire_ && !peerCloseNotifyReceived_) {
        return true;
    }
    return false;
}

bool TlsTransport::needsOutboundContinuation() const noexcept {
    if (fatalError_) {
        return false;
    }
    if (pendingWbioBytes() > 0) {
        return true;
    }
    if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
        return true;
    }
    if (shutdownInitiated_ && !localCloseNotifyQueued_) {
        return true;
    }
    return false;
}

std::size_t TlsTransport::pendingRbioBytes() const noexcept {
    return rbio_ != nullptr ? BIO_ctrl_pending(rbio_) : 0;
}

std::size_t TlsTransport::pendingWbioBytes() const noexcept {
    return wbio_ != nullptr ? BIO_ctrl_pending(wbio_) : 0;
}

std::size_t TlsTransport::pendingInboundBytes() const noexcept {
    return saturatingAdd(pendingRbioBytes(), sslPendingNonNeg(ssl_.get()));
}

std::size_t TlsTransport::pendingOutboundBytes() const noexcept {
    std::size_t total = saturatingAdd(pendingPlaintext_.readableBytes(), inflightLen_);
    total = saturatingAdd(total, pendingWbioBytes());
    return total;
}

std::size_t TlsTransport::computeOutboundTotal(const Buffer& wireOutput,
                                               std::size_t extraWbio) const noexcept {
    std::size_t total = saturatingAdd(pendingPlaintext_.readableBytes(), inflightLen_);
    total = saturatingAdd(total, extraWbio);
    total = saturatingAdd(total, wireOutput.readableBytes());
    return total;
}

bool TlsTransport::isWithinInternalLimit(std::size_t wireOutputBytes,
                                         std::size_t wbioPending,
                                         std::size_t extra) const noexcept {
    std::size_t internalLimit = 0;
    if (!tryAdd(limits_.maxWriteBufferBytes, limits_.tlsWriteHeadroom, internalLimit)) {
        return false;
    }
    std::size_t total = 0;
    if (!tryAdd(pendingPlaintext_.readableBytes(), inflightLen_, total) ||
        !tryAdd(total, wbioPending, total) ||
        !tryAdd(total, wireOutputBytes, total) ||
        !tryAdd(total, extra, total)) {
        return false;
    }
    return total <= internalLimit;
}

void TlsTransport::markFatalError(bool checkUnexpectedEof) noexcept {
    if (checkUnexpectedEof) {
        const unsigned long peekErr = ERR_peek_error();
        if (peekErr != 0 && ERR_GET_REASON(peekErr) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
            unexpectedEof_ = true;
        }
        unsigned long err = 0;
        while ((err = ERR_get_error()) != 0) {
            if (ERR_GET_REASON(err) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                unexpectedEof_ = true;
            }
        }
    } else {
        ERR_clear_error();
    }
    fatalError_ = true;
    handshakeWantsRead_ = false;
    lastReadWantedMoreWire_ = false;
    pendingWriteNeed_ = PendingWriteNeed::kNone;
    pendingPlaintext_.retrieveAll();
}

void TlsTransport::switchRbioToEof() noexcept {
    if (!rbioEofSet_ && rbio_ != nullptr) {
        (void)BIO_set_mem_eof_return(rbio_, 0);
        rbioEofSet_ = true;
    }
}

bool TlsTransport::feedRbio(Buffer& wireInput, std::size_t& fedBytes, bool& hitCap) {
    fedBytes = 0;
    hitCap = false;
    if (fatalError_ || wireInput.empty()) {
        return !fatalError_;
    }

    const std::size_t inbound = pendingInboundBytes();
    if (inbound > limits_.maxTlsInputBytes) {
        hitCap = true;
        markFatalError(false);
        return false;
    }

    const std::size_t available = limits_.maxTlsInputBytes - inbound;
    if (available == 0) {
        hitCap = true;
        return true;
    }

    const std::string_view view = wireInput.readableView();
    const std::size_t toFeed = std::min({view.size(), available, kMaxBioIoChunk});
    if (toFeed == 0) {
        hitCap = true;
        return true;
    }

    const int written = BIO_write(rbio_, view.data(), static_cast<int>(toFeed));
    if (written <= 0) {
        markFatalError(false);
        return false;
    }

    fedBytes = static_cast<std::size_t>(written);
    wireInput.retrieve(fedBytes);

    if (pendingInboundBytes() > limits_.maxTlsInputBytes) {
        hitCap = true;
        markFatalError(false);
        return false;
    }
    return true;
}

bool TlsTransport::drainWbio(Buffer& wireOutput) {
    const std::size_t wbioPending = pendingWbioBytes();
    if (wbioPending == 0) {
        return true;
    }

    // Check internal overflow-safe limit BEFORE draining wbio into wireOutput.
    if (!isWithinInternalLimit(wireOutput.readableBytes(), wbioPending)) {
        markFatalError(false);
        return false;
    }

    char scratch[kReadScratchSize];
    std::size_t remaining = wbioPending;
    while (remaining > 0) {
        const std::size_t chunk = std::min({remaining, sizeof(scratch), kMaxBioIoChunk});
        const int n = BIO_read(wbio_, scratch, static_cast<int>(chunk));
        if (n <= 0) {
            break;
        }
        wireOutput.append(scratch, static_cast<std::size_t>(n));
        remaining -= static_cast<std::size_t>(n);
    }
    return true;
}

TransportStatus TlsTransport::advanceHandshake(Buffer& wireOutput) {
    ERR_clear_error();
    const int ret = SSL_do_handshake(ssl_.get());
    if (ret == 1) {
        handshakeComplete_ = true;
        handshakeWantsRead_ = false;
        negotiatedVersion_ = SSL_version(ssl_.get());
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kOk;
    }

    // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_READ) {
        handshakeWantsRead_ = true;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantRead;
    }
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        handshakeWantsRead_ = false;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantWrite;
    }

    markFatalError(true);
    return TransportStatus::kError;
}

TransportStatus TlsTransport::retryPendingWriteIfNeeded(Buffer& wireOutput, bool onWireRead) {
    if (pendingWriteNeed_ == PendingWriteNeed::kNone) {
        return TransportStatus::kOk;
    }
    if (onWireRead && pendingWriteNeed_ != PendingWriteNeed::kWantRead) {
        return TransportStatus::kOk;
    }
    if (inflightLen_ == 0 || inflightChunk_ == nullptr) {
        pendingWriteNeed_ = PendingWriteNeed::kNone;
        return TransportStatus::kOk;
    }

    ERR_clear_error();
    std::size_t written = 0;
    const int ret = SSL_write_ex(ssl_.get(), inflightChunk_.get(), inflightLen_, &written);
    if (ret == 1) {
        if (written != inflightLen_) {
            markFatalError(false);
            return TransportStatus::kError;
        }
        inflightLen_ = 0;
        pendingWriteNeed_ = PendingWriteNeed::kNone;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kOk;
    }

    // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        pendingWriteNeed_ = PendingWriteNeed::kWantWrite;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantWrite;
    }
    if (sslErr == SSL_ERROR_WANT_READ) {
        pendingWriteNeed_ = PendingWriteNeed::kWantRead;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantRead;
    }

    markFatalError(true);
    return TransportStatus::kError;
}

TransportStatus TlsTransport::encryptPendingPlaintext(Buffer& wireOutput) {
    while (!fatalError_ && (inflightLen_ > 0 || !pendingPlaintext_.empty())) {
        if (pendingWriteNeed_ != PendingWriteNeed::kNone) {
            const TransportStatus retry = retryPendingWriteIfNeeded(wireOutput, false);
            if (retry != TransportStatus::kOk) {
                return retry;
            }
            continue;
        }

        // Ciphertext pacing watermark: prioritize flushing existing wire ciphertext
        // rather than encrypting further plaintext ahead of slow socket drains.
        if (wireOutput.readableBytes() >= limits_.ciphertextPacingWaterMark) {
            return TransportStatus::kWantWrite;
        }

        if (inflightLen_ == 0) {
            // Check remaining internal protection space before staging next <=16 KiB chunk.
            if (!isWithinInternalLimit(wireOutput.readableBytes(),
                                       pendingWbioBytes(),
                                       kTlsRecordExpansionAllowance)) {
                markFatalError(false);
                return TransportStatus::kError;
            }

            if (!inflightChunk_) {
                inflightChunk_ = std::make_unique<char[]>(kInflightChunkSize);
            }
            const std::string_view pending = pendingPlaintext_.readableView();
            const std::size_t chunkLen = std::min(pending.size(), kInflightChunkSize);
            std::memcpy(inflightChunk_.get(), pending.data(), chunkLen);
            pendingPlaintext_.retrieve(chunkLen);
            inflightLen_ = chunkLen;
        }

        ERR_clear_error();
        std::size_t written = 0;
        const int ret = SSL_write_ex(ssl_.get(), inflightChunk_.get(), inflightLen_, &written);
        if (ret == 1) {
            if (written != inflightLen_) {
                markFatalError(false);
                return TransportStatus::kError;
            }
            inflightLen_ = 0;
            pendingWriteNeed_ = PendingWriteNeed::kNone;
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            continue;
        }

        // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
        const int sslErr = SSL_get_error(ssl_.get(), ret);
        if (sslErr == SSL_ERROR_WANT_WRITE) {
            pendingWriteNeed_ = PendingWriteNeed::kWantWrite;
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            return TransportStatus::kWantWrite;
        }
        if (sslErr == SSL_ERROR_WANT_READ) {
            pendingWriteNeed_ = PendingWriteNeed::kWantRead;
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            return TransportStatus::kWantRead;
        }

        markFatalError(true);
        return TransportStatus::kError;
    }

    return fatalError_ ? TransportStatus::kError : TransportStatus::kOk;
}

TransportStatus TlsTransport::tryEmitCloseNotify(Buffer& wireOutput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }
    if (localCloseNotifyQueued_) {
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return shutdownComplete_ ? TransportStatus::kClosed : TransportStatus::kOk;
    }

    ERR_clear_error();
    const int ret = SSL_shutdown(ssl_.get());
    if (ret == 1) {
        localCloseNotifyQueued_ = true;
        peerCloseNotifyReceived_ = true;
        shutdownComplete_ = true;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kClosed;
    }
    if (ret == 0) {
        // Normal intermediate state: close_notify written to wbio.
        // MUST NOT call SSL_get_error(ssl, 0).
        localCloseNotifyQueued_ = true;
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return peerCloseNotifyReceived_ ? TransportStatus::kClosed : TransportStatus::kOk;
    }

    // Only ret < 0 calls SSL_get_error().
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantWrite;
    }
    if (sslErr == SSL_ERROR_WANT_READ) {
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return TransportStatus::kWantRead;
    }

    markFatalError(true);
    return TransportStatus::kError;
}

TransportStatus TlsTransport::handlePeerCloseNotify(Buffer& wireOutput) {
    peerCloseNotifyReceived_ = true;
    lastReadWantedMoreWire_ = false;

    if (negotiatedVersion_ < TLS1_3_VERSION) {
        // TLS 1.2 (RFC 5246 §7.2.1):
        // If there is unsent ciphertext or an active write retry, do NOT splice
        // close_notify or violate OpenSSL's write retry invariant: close abnormally.
        if (inflightLen_ > 0 || pendingWriteNeed_ != PendingWriteNeed::kNone ||
            pendingWbioBytes() > 0 || !wireOutput.empty()) {
            markFatalError(false);
            return TransportStatus::kError;
        }

        // Discard unencrypted plaintext and reply close_notify promptly.
        pendingPlaintext_.retrieveAll();
        shutdownInitiated_ = true;
        const TransportStatus shutStatus = tryEmitCloseNotify(wireOutput);
        if (shutStatus == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        return TransportStatus::kClosed;
    }

    // TLS 1.3 (RFC 8446 §6.1): keep pendingPlaintext_ and let Connection finish
    // admitted responses before calling initiateShutdown().
    if (localCloseNotifyQueued_) {
        shutdownComplete_ = true;
    }
    return TransportStatus::kClosed;
}

TransportStatus TlsTransport::readAppData(Buffer& appInput, Buffer& wireOutput, bool fromEof) {
    char scratch[kReadScratchSize];
    for (;;) {
        ERR_clear_error();
        std::size_t readBytes = 0;
        const int ret = SSL_read_ex(ssl_.get(), scratch, sizeof(scratch), &readBytes);
        if (ret == 1) {
            lastReadWantedMoreWire_ = false;
            if (readBytes > 0) {
                appInput.append(scratch, readBytes);
            }
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            continue;
        }

        // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
        const int sslErr = SSL_get_error(ssl_.get(), ret);
        if (sslErr == SSL_ERROR_ZERO_RETURN) {
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            return handlePeerCloseNotify(wireOutput);
        }
        if (sslErr == SSL_ERROR_WANT_READ) {
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            if (fromEof) {
                // Unexpected EOF without close_notify after switching rbio to EOF=0.
                lastReadWantedMoreWire_ = false;
                unexpectedEof_ = true;
                markFatalError(false);
                return TransportStatus::kError;
            }
            lastReadWantedMoreWire_ = true;
            return TransportStatus::kWantRead;
        }
        if (sslErr == SSL_ERROR_WANT_WRITE) {
            if (!drainWbio(wireOutput)) {
                return TransportStatus::kError;
            }
            lastReadWantedMoreWire_ = false;
            return TransportStatus::kWantWrite;
        }

        markFatalError(true);
        return TransportStatus::kError;
    }
}

TransportStatus TlsTransport::discardDecryptedData(bool fromEof) {
    char scratch[kDiscardScratchSize];
    for (;;) {
        ERR_clear_error();
        std::size_t readBytes = 0;
        const int ret = SSL_read_ex(ssl_.get(), scratch, sizeof(scratch), &readBytes);
        if (ret == 1) {
            lastReadWantedMoreWire_ = false;
            ERR_clear_error();
            continue;
        }

        const int sslErr = SSL_get_error(ssl_.get(), ret);
        if (sslErr == SSL_ERROR_ZERO_RETURN) {
            peerCloseNotifyReceived_ = true;
            lastReadWantedMoreWire_ = false;
            if (localCloseNotifyQueued_) {
                shutdownComplete_ = true;
            }
            return TransportStatus::kClosed;
        }
        if (sslErr == SSL_ERROR_WANT_READ) {
            if (fromEof) {
                lastReadWantedMoreWire_ = false;
                unexpectedEof_ = true;
                markFatalError(false);
                return TransportStatus::kError;
            }
            lastReadWantedMoreWire_ = true;
            return TransportStatus::kWantRead;
        }
        if (sslErr == SSL_ERROR_WANT_WRITE) {
            lastReadWantedMoreWire_ = false;
            return TransportStatus::kWantWrite;
        }

        markFatalError(true);
        return TransportStatus::kError;
    }
}

TransportStatus TlsTransport::onWireInput(Buffer& wireInput,
                                          Buffer& appInput,
                                          Buffer& wireOutput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }

    bool madeProgress = true;
    while (madeProgress && !fatalError_) {
        madeProgress = false;
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return TransportStatus::kError;
        }
        if (fedBytes > 0) {
            madeProgress = true;
        }

        if (!handshakeComplete_) {
            const TransportStatus hs = advanceHandshake(wireOutput);
            if (hs == TransportStatus::kError) {
                return TransportStatus::kError;
            }
            if (hs == TransportStatus::kOk) {
                madeProgress = true;
                // Continue loop to process any application data bundled after Finished.
            } else {
                if (hitCap && !madeProgress) {
                    markFatalError(false);
                    return TransportStatus::kError;
                }
                if (!wireInput.empty() && pendingInboundBytes() < limits_.maxTlsInputBytes) {
                    madeProgress = true;
                    continue;
                }
                return hs;
            }
        }

        if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
            const TransportStatus retry = retryPendingWriteIfNeeded(wireOutput, true);
            if (retry == TransportStatus::kError) {
                return TransportStatus::kError;
            }
            if (retry == TransportStatus::kOk) {
                madeProgress = true;
                const TransportStatus enc = encryptPendingPlaintext(wireOutput);
                if (enc == TransportStatus::kError) {
                    return TransportStatus::kError;
                }
                if (shutdownInitiated_ && !localCloseNotifyQueued_ &&
                    pendingPlaintext_.empty() && inflightLen_ == 0) {
                    const TransportStatus shut = tryEmitCloseNotify(wireOutput);
                    if (shut == TransportStatus::kError) {
                        return TransportStatus::kError;
                    }
                }
            } else if (!wireInput.empty() && pendingInboundBytes() < limits_.maxTlsInputBytes) {
                madeProgress = true;
                continue;
            } else {
                if (hitCap && !madeProgress) {
                    markFatalError(false);
                    return TransportStatus::kError;
                }
                return retry;
            }
        }

        if (!peerCloseNotifyReceived_) {
            const std::size_t beforeInbound = pendingInboundBytes();
            const std::size_t beforeApp = appInput.readableBytes();
            const TransportStatus rd = readAppData(appInput, wireOutput, false);
            if (rd == TransportStatus::kError) {
                return TransportStatus::kError;
            }
            if (rd == TransportStatus::kClosed) {
                return TransportStatus::kClosed;
            }
            if (pendingInboundBytes() < beforeInbound || appInput.readableBytes() > beforeApp) {
                madeProgress = true;
            }
            if (hitCap && !madeProgress && !wireInput.empty()) {
                markFatalError(false);
                return TransportStatus::kError;
            }
            if (wireInput.empty()) {
                return rd;
            }
        } else {
            if (hitCap && !wireInput.empty()) {
                markFatalError(false);
                return TransportStatus::kError;
            }
            return TransportStatus::kClosed;
        }
    }

    if (fatalError_) {
        return TransportStatus::kError;
    }
    return TransportStatus::kOk;
}

TransportStatus TlsTransport::onWireEof(Buffer& wireInput,
                                        Buffer& appInput,
                                        Buffer& wireOutput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }

    // Step 1: Drain any leftover wire ciphertext into rbio first.
    while (!wireInput.empty() && !fatalError_) {
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return TransportStatus::kError;
        }
        if (hitCap && fedBytes == 0) {
            markFatalError(false);
            return TransportStatus::kError;
        }
        if (!handshakeComplete_) {
            const TransportStatus hs = advanceHandshake(wireOutput);
            if (hs == TransportStatus::kError) {
                return TransportStatus::kError;
            }
        } else if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
            const TransportStatus retry = retryPendingWriteIfNeeded(wireOutput, true);
            if (retry == TransportStatus::kError) {
                return TransportStatus::kError;
            }
        } else if (!peerCloseNotifyReceived_) {
            const TransportStatus rd = readAppData(appInput, wireOutput, false);
            if (rd == TransportStatus::kError) {
                return TransportStatus::kError;
            }
            if (rd == TransportStatus::kClosed) {
                // Step 2: Still switch rbio to EOF=0 so state reflects true TCP EOF.
                switchRbioToEof();
                return TransportStatus::kClosed;
            }
        } else {
            break;
        }
    }

    // Step 2: Switch rbio memory EOF return from -1 to 0.
    switchRbioToEof();

    // Step 3: Advance TLS state machine to distinguish clean close_notify vs UNEXPECTED_EOF.
    if (!handshakeComplete_) {
        const TransportStatus hs = advanceHandshake(wireOutput);
        if (hs == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (!handshakeComplete_) {
            unexpectedEof_ = true;
            markFatalError(false);
            return TransportStatus::kError;
        }
    }

    if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
        const TransportStatus retry = retryPendingWriteIfNeeded(wireOutput, true);
        if (retry == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
            unexpectedEof_ = true;
            markFatalError(false);
            return TransportStatus::kError;
        }
    }

    if (peerCloseNotifyReceived_) {
        return TransportStatus::kClosed;
    }

    const TransportStatus rd = readAppData(appInput, wireOutput, true);
    if (rd == TransportStatus::kError) {
        return TransportStatus::kError;
    }
    return TransportStatus::kClosed;
}

TransportStatus TlsTransport::discardWireInput(Buffer& wireInput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }
    if (peerCloseNotifyReceived_) {
        wireInput.retrieveAll();
        return TransportStatus::kClosed;
    }

    bool madeProgress = true;
    while (madeProgress && !fatalError_) {
        madeProgress = false;
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return TransportStatus::kError;
        }
        if (fedBytes > 0) {
            madeProgress = true;
        }

        const std::size_t beforeInbound = pendingInboundBytes();
        const TransportStatus rd = discardDecryptedData(false);
        if (rd == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (rd == TransportStatus::kClosed) {
            wireInput.retrieveAll();
            return TransportStatus::kClosed;
        }
        if (pendingInboundBytes() < beforeInbound) {
            madeProgress = true;
        }
        if (hitCap && !madeProgress && !wireInput.empty()) {
            markFatalError(false);
            return TransportStatus::kError;
        }
        if (wireInput.empty()) {
            return rd;
        }
    }

    return fatalError_ ? TransportStatus::kError : TransportStatus::kOk;
}

TransportStatus TlsTransport::discardWireEof(Buffer& wireInput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }
    if (peerCloseNotifyReceived_) {
        wireInput.retrieveAll();
        switchRbioToEof();
        return TransportStatus::kClosed;
    }

    // Step 1: Feed any leftover ciphertext before EOF.
    while (!wireInput.empty() && !fatalError_) {
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return TransportStatus::kError;
        }
        if (hitCap && fedBytes == 0) {
            markFatalError(false);
            return TransportStatus::kError;
        }
        const TransportStatus rd = discardDecryptedData(false);
        if (rd == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (rd == TransportStatus::kClosed) {
            wireInput.retrieveAll();
            switchRbioToEof();
            return TransportStatus::kClosed;
        }
    }

    // Step 2: Switch rbio to EOF=0.
    switchRbioToEof();

    // Step 3: Run SSL_read_ex to distinguish clean close_notify vs UNEXPECTED_EOF.
    return discardDecryptedData(true);
}

TransportStatus TlsTransport::writePlaintext(std::string_view plaintext, Buffer& wireOutput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }
    if (!handshakeComplete_) {
        return TransportStatus::kError;
    }
    if (shutdownInitiated_ || localCloseNotifyQueued_) {
        return TransportStatus::kClosed;
    }
    if (peerCloseNotifyReceived_ && !allowsWriteAfterPeerClose()) {
        return TransportStatus::kClosed;
    }
    if (plaintext.empty()) {
        return TransportStatus::kOk;
    }

    // Overflow-safe admission check against maxWriteBufferBytes.
    const std::size_t currentTotal = computeOutboundTotal(wireOutput, pendingWbioBytes());
    if (currentTotal > limits_.maxWriteBufferBytes ||
        plaintext.size() > limits_.maxWriteBufferBytes - currentTotal) {
        return TransportStatus::kError;
    }

    pendingPlaintext_.append(plaintext);
    return encryptPendingPlaintext(wireOutput);
}

TransportStatus TlsTransport::flushOutbound(Buffer& wireOutput) {
    if (fatalError_) {
        return TransportStatus::kError;
    }

    if (!drainWbio(wireOutput)) {
        return TransportStatus::kError;
    }

    if (!handshakeComplete_) {
        return TransportStatus::kOk;
    }

    if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
        const TransportStatus enc = encryptPendingPlaintext(wireOutput);
        if (enc == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (enc != TransportStatus::kOk) {
            return enc;
        }
    }

    if (shutdownInitiated_ && !localCloseNotifyQueued_ && pendingPlaintext_.empty() &&
        inflightLen_ == 0) {
        return tryEmitCloseNotify(wireOutput);
    }

    return TransportStatus::kOk;
}

TransportStatus TlsTransport::initiateShutdown(Buffer& wireOutput) {
    if (fatalError_ || !handshakeComplete_) {
        // Fatal error or incomplete handshake MUST NOT call SSL_shutdown().
        return TransportStatus::kError;
    }

    shutdownInitiated_ = true;

    if (localCloseNotifyQueued_) {
        if (!drainWbio(wireOutput)) {
            return TransportStatus::kError;
        }
        return shutdownComplete_ ? TransportStatus::kClosed : TransportStatus::kOk;
    }

    if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
        const TransportStatus enc = encryptPendingPlaintext(wireOutput);
        if (enc == TransportStatus::kError) {
            return TransportStatus::kError;
        }
        if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
            return enc;
        }
    }

    return tryEmitCloseNotify(wireOutput);
}

} // namespace httpserver::detail

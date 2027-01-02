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
constexpr std::size_t kMaxReadChunkSize = 16 * 1024;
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

TransportPhase TlsTransport::currentPhase() const noexcept {
    if (!handshakeComplete_) {
        return TransportPhase::kHandshaking;
    }
    if (localCloseNotifyQueued_) {
        return TransportPhase::kLocalShutdownQueued;
    }
    if (peerCloseNotifyReceived_) {
        // RFC 8446 §6.1: TLS 1.3 allows completing already-admitted writes after peer close_notify.
        // RFC 5246 §7.2.1: TLS 1.2 forbids further application writes after peer close_notify.
        return negotiatedVersion_ >= TLS1_3_VERSION ? TransportPhase::kPeerClosedWritable
                                                    : TransportPhase::kPeerClosedReadOnly;
    }
    return TransportPhase::kOpen;
}

WireReadNeed TlsTransport::currentWireReadNeed() const noexcept {
    if (fatalError_) {
        return WireReadNeed::kNone;
    }
    if (!handshakeComplete_) {
        return handshakeWantsRead_ ? WireReadNeed::kForProgress : WireReadNeed::kNone;
    }
    if (pendingWriteNeed_ == PendingWriteNeed::kWantRead || shutdownWantsRead_) {
        return WireReadNeed::kForWrite;
    }
    if (lastReadWantedMoreWire_ && !peerCloseNotifyReceived_) {
        return WireReadNeed::kForProgress;
    }
    return WireReadNeed::kNone;
}

bool TlsTransport::currentNeedsClosingWireDiscard() const noexcept {
    return !fatalError_ && !peerCloseNotifyReceived_;
}

bool TlsTransport::currentNeedsOutboundFlush(WireReadNeed readNeed) const noexcept {
    // Hard invariant: when wireReadNeed == kForWrite, needsOutboundFlush MUST be false.
    if (fatalError_ || readNeed == WireReadNeed::kForWrite) {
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

TransportStep TlsTransport::makeStep(TransportStatus status) const noexcept {
    TransportStep step;
    step.status = status;
    step.phase = currentPhase();
    step.wireReadNeed = currentWireReadNeed();
    step.needsClosingWireDiscard = currentNeedsClosingWireDiscard();
    step.needsOutboundFlush = currentNeedsOutboundFlush(step.wireReadNeed);
    return step;
}

TransportStep TlsTransport::state() const noexcept {
    return makeStep(fatalError_ ? TransportStatus::kError : TransportStatus::kOk);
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
    shutdownWantsRead_ = false;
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

    wireOutput.ensureWritableBytes(wbioPending);
    std::size_t remaining = wbioPending;
    while (remaining > 0) {
        const std::size_t chunk =
            std::min({remaining, wireOutput.writableBytes(), kMaxBioIoChunk});
        if (chunk == 0) {
            break;
        }
        const int n = BIO_read(wbio_, wireOutput.writableData(), static_cast<int>(chunk));
        if (n <= 0) {
            break;
        }
        const std::size_t bytes = static_cast<std::size_t>(n);
        wireOutput.commitWrite(bytes);
        remaining -= bytes;
    }
    return true;
}

TlsTransport::BlockedInputAction TlsTransport::resolveBlockedWireInput(
    const Buffer& wireInput, bool hitCap, bool madeProgress) noexcept {
    if (!wireInput.empty()) {
        if (pendingInboundBytes() >= limits_.maxTlsInputBytes) {
            markFatalError(false);
            return BlockedInputAction::kReturnError;
        }
        return BlockedInputAction::kContinue;
    }
    if (hitCap && !madeProgress) {
        markFatalError(false);
        return BlockedInputAction::kReturnError;
    }
    return BlockedInputAction::kReturnOk;
}

TlsTransport::IoResult TlsTransport::advanceHandshake(Buffer& wireOutput) {
    ERR_clear_error();
    const int ret = SSL_do_handshake(ssl_.get());
    if (ret == 1) {
        handshakeComplete_ = true;
        handshakeWantsRead_ = false;
        negotiatedVersion_ = SSL_version(ssl_.get());
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kOk;
    }

    // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_READ) {
        handshakeWantsRead_ = true;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        handshakeWantsRead_ = false;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }

    markFatalError(true);
    return IoResult::kError;
}

TlsTransport::IoResult TlsTransport::submitInflightChunk(Buffer& wireOutput) {
    ERR_clear_error();
    std::size_t written = 0;
    const int ret = SSL_write_ex(ssl_.get(), inflightChunk_.get(), inflightLen_, &written);
    if (ret == 1) {
        if (written != inflightLen_) {
            markFatalError(false);
            return IoResult::kError;
        }
        inflightLen_ = 0;
        pendingWriteNeed_ = PendingWriteNeed::kNone;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kOk;
    }

    // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        pendingWriteNeed_ = PendingWriteNeed::kWantWrite;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }
    if (sslErr == SSL_ERROR_WANT_READ) {
        pendingWriteNeed_ = PendingWriteNeed::kWantRead;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }

    markFatalError(true);
    return IoResult::kError;
}

TlsTransport::IoResult TlsTransport::retryPendingWriteIfNeeded(Buffer& wireOutput,
                                                               bool onWireRead) {
    if (pendingWriteNeed_ == PendingWriteNeed::kNone) {
        return IoResult::kOk;
    }
    if (onWireRead && pendingWriteNeed_ != PendingWriteNeed::kWantRead) {
        return IoResult::kOk;
    }
    if (inflightLen_ == 0 || inflightChunk_ == nullptr) {
        pendingWriteNeed_ = PendingWriteNeed::kNone;
        return IoResult::kOk;
    }
    return submitInflightChunk(wireOutput);
}

TlsTransport::IoResult TlsTransport::encryptPendingPlaintext(Buffer& wireOutput) {
    while (!fatalError_ && (inflightLen_ > 0 || !pendingPlaintext_.empty())) {
        if (pendingWriteNeed_ != PendingWriteNeed::kNone) {
            const IoResult retry = retryPendingWriteIfNeeded(wireOutput, false);
            if (retry != IoResult::kOk) {
                return retry;
            }
            continue;
        }

        // Ciphertext pacing watermark: prioritize flushing existing wire ciphertext
        // rather than encrypting further plaintext ahead of slow socket drains.
        if (wireOutput.readableBytes() >= limits_.ciphertextPacingWaterMark) {
            return IoResult::kBlocked;
        }

        if (inflightLen_ == 0) {
            // Check remaining internal protection space before staging next <=16 KiB chunk.
            if (!isWithinInternalLimit(wireOutput.readableBytes(),
                                       pendingWbioBytes(),
                                       kTlsRecordExpansionAllowance)) {
                markFatalError(false);
                return IoResult::kError;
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

        const IoResult wr = submitInflightChunk(wireOutput);
        if (wr != IoResult::kOk) {
            return wr;
        }
    }

    return fatalError_ ? IoResult::kError : IoResult::kOk;
}

TlsTransport::IoResult TlsTransport::tryEmitCloseNotify(Buffer& wireOutput) {
    if (fatalError_) {
        return IoResult::kError;
    }
    if (localCloseNotifyQueued_) {
        shutdownWantsRead_ = false;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return isBidirectionalShutdownComplete() ? IoResult::kClosed : IoResult::kOk;
    }

    ERR_clear_error();
    const int ret = SSL_shutdown(ssl_.get());
    if (ret == 1) {
        shutdownWantsRead_ = false;
        localCloseNotifyQueued_ = true;
        peerCloseNotifyReceived_ = true;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kClosed;
    }
    if (ret == 0) {
        // Normal intermediate state: close_notify written to wbio.
        // MUST NOT call SSL_get_error(ssl, 0).
        shutdownWantsRead_ = false;
        localCloseNotifyQueued_ = true;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return isBidirectionalShutdownComplete() ? IoResult::kClosed : IoResult::kOk;
    }

    // Only ret < 0 calls SSL_get_error().
    const int sslErr = SSL_get_error(ssl_.get(), ret);
    if (sslErr == SSL_ERROR_WANT_WRITE) {
        shutdownWantsRead_ = false;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }
    if (sslErr == SSL_ERROR_WANT_READ) {
        shutdownWantsRead_ = true;
        if (!drainWbio(wireOutput)) {
            return IoResult::kError;
        }
        return IoResult::kBlocked;
    }

    markFatalError(true);
    return IoResult::kError;
}

TlsTransport::IoResult TlsTransport::handlePeerCloseNotify(Buffer& wireOutput) {
    peerCloseNotifyReceived_ = true;
    lastReadWantedMoreWire_ = false;

    if (negotiatedVersion_ < TLS1_3_VERSION) {
        // Once local close_notify is already queued, any remaining bytes in wireOutput
        // belong to our already-terminated outbound stream and may finish draining.
        if (localCloseNotifyQueued_) {
            return IoResult::kClosed;
        }
        // TLS 1.2 (RFC 5246 §7.2.1):
        // If there is unsent ciphertext or an active write retry before local close_notify
        // has been queued, do NOT splice close_notify or violate OpenSSL's write retry
        // invariant: close abnormally.
        if (inflightLen_ > 0 || pendingWriteNeed_ != PendingWriteNeed::kNone ||
            pendingWbioBytes() > 0 || !wireOutput.empty()) {
            markFatalError(false);
            return IoResult::kError;
        }

        // Discard unencrypted plaintext and transition to kPeerClosedReadOnly.
        // Caller finishes shutdown by invoking initiateShutdown().
        pendingPlaintext_.retrieveAll();
        return IoResult::kClosed;
    }

    // TLS 1.3 (RFC 8446 §6.1): keep pendingPlaintext_ and let Connection finish
    // admitted responses before calling initiateShutdown().
    return IoResult::kClosed;
}

TlsTransport::IoResult TlsTransport::readAppData(Buffer& appInput,
                                                 Buffer& wireOutput,
                                                 bool fromEof) {
    for (;;) {
        if (!fromEof && pendingRbioBytes() == 0 && SSL_has_pending(ssl_.get()) == 0 &&
            (SSL_get_shutdown(ssl_.get()) & SSL_RECEIVED_SHUTDOWN) == 0) {
            if (!drainWbio(wireOutput)) {
                return IoResult::kError;
            }
            lastReadWantedMoreWire_ = true;
            return IoResult::kBlocked;
        }

        const std::size_t sslPending = sslPendingNonNeg(ssl_.get());
        if (sslPending > 0) {
            appInput.ensureWritableBytes(sslPending);
        } else if (appInput.writableBytes() == 0) {
            appInput.ensureWritableBytes(Buffer::kInitialSize);
        } else if (appInput.prependableBytes() > 0 &&
                   appInput.writableBytes() < Buffer::kInitialSize &&
                   appInput.prependableBytes() + appInput.writableBytes() >=
                       Buffer::kInitialSize) {
            appInput.ensureWritableBytes(Buffer::kInitialSize);
        }

        const std::size_t readCap =
            sslPending > 0 ? sslPending : std::min(appInput.writableBytes(), kMaxReadChunkSize);

        ERR_clear_error();
        std::size_t readBytes = 0;
        const int ret = SSL_read_ex(ssl_.get(), appInput.writableData(), readCap, &readBytes);
        if (ret == 1) {
            lastReadWantedMoreWire_ = false;
            if (readBytes > 0) {
                appInput.commitWrite(readBytes);
            }
            if (!drainWbio(wireOutput)) {
                return IoResult::kError;
            }
            continue;
        }

        // Failure: query SSL_get_error() on the same thread BEFORE touching wbio_.
        const int sslErr = SSL_get_error(ssl_.get(), ret);
        if (sslErr == SSL_ERROR_ZERO_RETURN) {
            if (!drainWbio(wireOutput)) {
                return IoResult::kError;
            }
            return handlePeerCloseNotify(wireOutput);
        }
        if (sslErr == SSL_ERROR_WANT_READ) {
            if (!drainWbio(wireOutput)) {
                return IoResult::kError;
            }
            if (fromEof) {
                // Unexpected EOF without close_notify after switching rbio to EOF=0.
                lastReadWantedMoreWire_ = false;
                unexpectedEof_ = true;
                markFatalError(false);
                return IoResult::kError;
            }
            lastReadWantedMoreWire_ = true;
            return IoResult::kBlocked;
        }
        if (sslErr == SSL_ERROR_WANT_WRITE) {
            if (!drainWbio(wireOutput)) {
                return IoResult::kError;
            }
            lastReadWantedMoreWire_ = false;
            return IoResult::kBlocked;
        }

        markFatalError(true);
        return IoResult::kError;
    }
}

TlsTransport::IoResult TlsTransport::discardDecryptedData(bool fromEof) {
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
            return IoResult::kClosed;
        }
        if (sslErr == SSL_ERROR_WANT_READ) {
            if (fromEof) {
                lastReadWantedMoreWire_ = false;
                unexpectedEof_ = true;
                markFatalError(false);
                return IoResult::kError;
            }
            lastReadWantedMoreWire_ = true;
            return IoResult::kBlocked;
        }
        if (sslErr == SSL_ERROR_WANT_WRITE) {
            lastReadWantedMoreWire_ = false;
            return IoResult::kBlocked;
        }

        markFatalError(true);
        return IoResult::kError;
    }
}

TransportStep TlsTransport::onWireInput(Buffer& wireInput,
                                        Buffer& appInput,
                                        Buffer& wireOutput) {
    if (fatalError_) {
        return makeStep(TransportStatus::kError);
    }

    bool madeProgress = true;
    while (madeProgress && !fatalError_) {
        madeProgress = false;
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return makeStep(TransportStatus::kError);
        }
        if (fedBytes > 0) {
            madeProgress = true;
        }

        auto handleBlockedInput = [&](TransportStep& outStep) -> bool {
            const BlockedInputAction action =
                resolveBlockedWireInput(wireInput, hitCap, madeProgress);
            if (action == BlockedInputAction::kContinue) {
                madeProgress = true;
                return true;
            }
            outStep = makeStep(action == BlockedInputAction::kReturnError
                                   ? TransportStatus::kError
                                   : TransportStatus::kOk);
            return false;
        };

        if (!handshakeComplete_) {
            const IoResult hs = advanceHandshake(wireOutput);
            if (hs == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
            if (hs == IoResult::kOk) {
                madeProgress = true;
                // Continue loop to process any application data bundled after Finished.
            } else {
                TransportStep blockedStep{};
                if (handleBlockedInput(blockedStep)) {
                    continue;
                }
                return blockedStep;
            }
        }

        if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
            const IoResult retry = retryPendingWriteIfNeeded(wireOutput, true);
            if (retry == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
            if (retry == IoResult::kOk) {
                madeProgress = true;
                const IoResult enc = encryptPendingPlaintext(wireOutput);
                if (enc == IoResult::kError) {
                    return makeStep(TransportStatus::kError);
                }
                if (shutdownInitiated_ && !localCloseNotifyQueued_ &&
                    pendingPlaintext_.empty() && inflightLen_ == 0) {
                    const IoResult shut = tryEmitCloseNotify(wireOutput);
                    if (shut == IoResult::kError) {
                        return makeStep(TransportStatus::kError);
                    }
                    if (shutdownWantsRead_) {
                        TransportStep blockedStep{};
                        if (handleBlockedInput(blockedStep)) {
                            continue;
                        }
                        return blockedStep;
                    }
                }
            } else {
                TransportStep blockedStep{};
                if (handleBlockedInput(blockedStep)) {
                    continue;
                }
                return blockedStep;
            }
        } else if (shutdownWantsRead_) {
            const IoResult shut = tryEmitCloseNotify(wireOutput);
            if (shut == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
            if (shut == IoResult::kOk || shut == IoResult::kClosed) {
                madeProgress = true;
            } else {
                TransportStep blockedStep{};
                if (handleBlockedInput(blockedStep)) {
                    continue;
                }
                return blockedStep;
            }
        }

        if (!peerCloseNotifyReceived_) {
            const std::size_t beforeInbound = pendingInboundBytes();
            const std::size_t beforeApp = appInput.readableBytes();
            const IoResult rd = readAppData(appInput, wireOutput, false);
            if (rd == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
            if (rd == IoResult::kClosed) {
                return makeStep(TransportStatus::kClosed);
            }
            if (pendingInboundBytes() < beforeInbound || appInput.readableBytes() > beforeApp) {
                madeProgress = true;
            }
            if (hitCap && !madeProgress && !wireInput.empty()) {
                markFatalError(false);
                return makeStep(TransportStatus::kError);
            }
            if (wireInput.empty()) {
                return makeStep(TransportStatus::kOk);
            }
        } else {
            if (hitCap && !wireInput.empty()) {
                markFatalError(false);
                return makeStep(TransportStatus::kError);
            }
            return makeStep(TransportStatus::kClosed);
        }
    }

    return makeStep(fatalError_ ? TransportStatus::kError : TransportStatus::kOk);
}

TransportStep TlsTransport::onWireEof(Buffer& wireInput,
                                      Buffer& appInput,
                                      Buffer& wireOutput) {
    if (fatalError_) {
        return makeStep(TransportStatus::kError);
    }

    // Step 1: Drain any leftover wire ciphertext into rbio first.
    while (!wireInput.empty() && !fatalError_) {
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return makeStep(TransportStatus::kError);
        }
        if (hitCap && fedBytes == 0) {
            markFatalError(false);
            return makeStep(TransportStatus::kError);
        }
        if (!handshakeComplete_) {
            if (advanceHandshake(wireOutput) == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
        } else if (pendingWriteNeed_ == PendingWriteNeed::kWantRead) {
            if (retryPendingWriteIfNeeded(wireOutput, true) == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
        } else if (shutdownWantsRead_) {
            if (tryEmitCloseNotify(wireOutput) == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
        } else if (!peerCloseNotifyReceived_) {
            const IoResult rd = readAppData(appInput, wireOutput, false);
            if (rd == IoResult::kError) {
                return makeStep(TransportStatus::kError);
            }
            if (rd == IoResult::kClosed) {
                // Step 2: Still switch rbio to EOF=0 so state reflects true TCP EOF.
                switchRbioToEof();
                return makeStep(TransportStatus::kClosed);
            }
        } else {
            break;
        }
    }

    // Step 2: Switch rbio memory EOF return from -1 to 0.
    switchRbioToEof();

    // Step 3: Advance TLS state machine to distinguish clean close_notify vs UNEXPECTED_EOF.
    auto completePendingOnEof = [&](auto&& stepFn, auto&& stillPendingFn) -> bool {
        if (stepFn() == IoResult::kError) {
            return false;
        }
        if (stillPendingFn()) {
            unexpectedEof_ = true;
            markFatalError(false);
            return false;
        }
        return true;
    };

    if (!handshakeComplete_ &&
        !completePendingOnEof([&] { return advanceHandshake(wireOutput); },
                              [&] { return !handshakeComplete_; })) {
        return makeStep(TransportStatus::kError);
    }

    if (pendingWriteNeed_ == PendingWriteNeed::kWantRead &&
        !completePendingOnEof([&] { return retryPendingWriteIfNeeded(wireOutput, true); },
                              [&] { return pendingWriteNeed_ == PendingWriteNeed::kWantRead; })) {
        return makeStep(TransportStatus::kError);
    }

    if (shutdownWantsRead_ &&
        !completePendingOnEof([&] { return tryEmitCloseNotify(wireOutput); },
                              [&] { return shutdownWantsRead_; })) {
        return makeStep(TransportStatus::kError);
    }

    if (peerCloseNotifyReceived_) {
        return makeStep(TransportStatus::kClosed);
    }

    const IoResult rd = readAppData(appInput, wireOutput, true);
    if (rd == IoResult::kError) {
        return makeStep(TransportStatus::kError);
    }
    return makeStep(TransportStatus::kClosed);
}

TransportStep TlsTransport::discardWireInput(Buffer& wireInput) {
    if (fatalError_) {
        return makeStep(TransportStatus::kError);
    }
    if (peerCloseNotifyReceived_) {
        wireInput.retrieveAll();
        return makeStep(TransportStatus::kClosed);
    }

    bool madeProgress = true;
    while (madeProgress && !fatalError_) {
        madeProgress = false;
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return makeStep(TransportStatus::kError);
        }
        if (fedBytes > 0) {
            madeProgress = true;
        }

        const std::size_t beforeInbound = pendingInboundBytes();
        const IoResult rd = discardDecryptedData(false);
        if (rd == IoResult::kError) {
            return makeStep(TransportStatus::kError);
        }
        if (rd == IoResult::kClosed) {
            wireInput.retrieveAll();
            return makeStep(TransportStatus::kClosed);
        }
        if (pendingInboundBytes() < beforeInbound) {
            madeProgress = true;
        }
        if (hitCap && !madeProgress && !wireInput.empty()) {
            markFatalError(false);
            return makeStep(TransportStatus::kError);
        }
        if (wireInput.empty()) {
            return makeStep(TransportStatus::kOk);
        }
    }

    return makeStep(fatalError_ ? TransportStatus::kError : TransportStatus::kOk);
}

TransportStep TlsTransport::discardWireEof(Buffer& wireInput) {
    if (fatalError_) {
        return makeStep(TransportStatus::kError);
    }
    if (peerCloseNotifyReceived_) {
        wireInput.retrieveAll();
        switchRbioToEof();
        return makeStep(TransportStatus::kClosed);
    }

    // Step 1: Feed any leftover ciphertext before EOF.
    while (!wireInput.empty() && !fatalError_) {
        std::size_t fedBytes = 0;
        bool hitCap = false;
        if (!feedRbio(wireInput, fedBytes, hitCap)) {
            return makeStep(TransportStatus::kError);
        }
        if (hitCap && fedBytes == 0) {
            markFatalError(false);
            return makeStep(TransportStatus::kError);
        }
        const IoResult rd = discardDecryptedData(false);
        if (rd == IoResult::kError) {
            return makeStep(TransportStatus::kError);
        }
        if (rd == IoResult::kClosed) {
            wireInput.retrieveAll();
            switchRbioToEof();
            return makeStep(TransportStatus::kClosed);
        }
    }

    // Step 2: Switch rbio to EOF=0.
    switchRbioToEof();

    // Step 3: Run SSL_read_ex to distinguish clean close_notify vs UNEXPECTED_EOF.
    const IoResult rd = discardDecryptedData(true);
    return makeStep(rd == IoResult::kError ? TransportStatus::kError : TransportStatus::kClosed);
}

TransportStep TlsTransport::writePlaintext(std::string_view plaintext, Buffer& wireOutput) {
    if (fatalError_ || !handshakeComplete_) {
        return makeStep(TransportStatus::kError);
    }
    if (shutdownInitiated_ || localCloseNotifyQueued_) {
        return makeStep(TransportStatus::kClosed);
    }
    if (peerCloseNotifyReceived_ && negotiatedVersion_ < TLS1_3_VERSION) {
        return makeStep(TransportStatus::kClosed);
    }
    if (plaintext.empty()) {
        return makeStep(TransportStatus::kOk);
    }

    // Overflow-safe admission check against maxWriteBufferBytes.
    const std::size_t currentTotal = computeOutboundTotal(wireOutput, pendingWbioBytes());
    if (currentTotal > limits_.maxWriteBufferBytes ||
        plaintext.size() > limits_.maxWriteBufferBytes - currentTotal) {
        return makeStep(TransportStatus::kError);
    }

    pendingPlaintext_.append(plaintext);
    const IoResult enc = encryptPendingPlaintext(wireOutput);
    return makeStep(enc == IoResult::kError ? TransportStatus::kError : TransportStatus::kOk);
}

TransportStep TlsTransport::flushOutbound(Buffer& wireOutput) {
    if (fatalError_) {
        return makeStep(TransportStatus::kError);
    }

    if (!drainWbio(wireOutput)) {
        return makeStep(TransportStatus::kError);
    }

    if (!handshakeComplete_) {
        return makeStep(TransportStatus::kOk);
    }

    if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
        const IoResult enc = encryptPendingPlaintext(wireOutput);
        if (enc == IoResult::kError) {
            return makeStep(TransportStatus::kError);
        }
        if (enc != IoResult::kOk) {
            return makeStep(TransportStatus::kOk);
        }
    }

    if (shutdownInitiated_ && !localCloseNotifyQueued_ && pendingPlaintext_.empty() &&
        inflightLen_ == 0) {
        const IoResult shut = tryEmitCloseNotify(wireOutput);
        if (shut == IoResult::kError) {
            return makeStep(TransportStatus::kError);
        }
        if (shut == IoResult::kClosed) {
            return makeStep(TransportStatus::kClosed);
        }
        return makeStep(TransportStatus::kOk);
    }

    return makeStep(TransportStatus::kOk);
}

TransportStep TlsTransport::initiateShutdown(Buffer& wireOutput) {
    if (fatalError_ || !handshakeComplete_) {
        // Fatal error or incomplete handshake MUST NOT call SSL_shutdown().
        return makeStep(TransportStatus::kError);
    }

    shutdownInitiated_ = true;

    if (localCloseNotifyQueued_) {
        if (!drainWbio(wireOutput)) {
            return makeStep(TransportStatus::kError);
        }
        return makeStep(isBidirectionalShutdownComplete() ? TransportStatus::kClosed
                                                          : TransportStatus::kOk);
    }

    if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
        const IoResult enc = encryptPendingPlaintext(wireOutput);
        if (enc == IoResult::kError) {
            return makeStep(TransportStatus::kError);
        }
        if (inflightLen_ > 0 || !pendingPlaintext_.empty()) {
            return makeStep(TransportStatus::kOk);
        }
    }

    const IoResult shut = tryEmitCloseNotify(wireOutput);
    if (shut == IoResult::kError) {
        return makeStep(TransportStatus::kError);
    }
    return makeStep(shut == IoResult::kClosed ? TransportStatus::kClosed : TransportStatus::kOk);
}

} // namespace httpserver::detail

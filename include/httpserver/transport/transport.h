#pragma once

#include <cstddef>
#include <string_view>

namespace httpserver {

class Buffer;

enum class TransportStatus {
    kOk,
    kWantRead,
    kWantWrite,
    kClosed,
    kError,
};

// Socket-free per-connection transport adapter exclusively owned by Connection.
// Translates between wire bytes and application plaintext bytes without owning
// a socket descriptor or scheduling epoll events.
class Transport {
public:
    virtual ~Transport() = default;

    virtual TransportStatus onWireInput(Buffer& wireInput,
                                        Buffer& appInput,
                                        Buffer& wireOutput) = 0;
    virtual TransportStatus onWireEof(Buffer& wireInput,
                                      Buffer& appInput,
                                      Buffer& wireOutput) = 0;
    virtual TransportStatus discardWireInput(Buffer& wireInput) = 0;
    virtual TransportStatus discardWireEof(Buffer& wireInput) = 0;
    virtual TransportStatus writePlaintext(std::string_view plaintext, Buffer& wireOutput) = 0;
    virtual TransportStatus flushOutbound(Buffer& wireOutput) = 0;
    virtual TransportStatus initiateShutdown(Buffer& wireOutput) = 0;

    virtual bool isEncrypted() const noexcept = 0;
    virtual bool isHandshakeComplete() const noexcept = 0;
    virtual bool isLocalShutdownQueued() const noexcept = 0;
    virtual bool isShutdownComplete() const noexcept = 0;
    virtual bool peerCloseReceived() const noexcept = 0;
    virtual bool allowsWriteAfterPeerClose() const noexcept = 0;
    virtual bool needsWireInput() const noexcept = 0;
    virtual bool needsWireInputForWrite() const noexcept { return false; }
    virtual bool needsOutboundContinuation() const noexcept = 0;
    virtual std::size_t pendingInboundBytes() const noexcept = 0;
    virtual std::size_t pendingOutboundBytes() const noexcept = 0;
};

class PlainTransport final : public Transport {
public:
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

    bool isEncrypted() const noexcept override { return false; }
    bool isHandshakeComplete() const noexcept override { return true; }
    bool isLocalShutdownQueued() const noexcept override { return localShutdownQueued_; }
    bool isShutdownComplete() const noexcept override { return localShutdownQueued_; }
    bool peerCloseReceived() const noexcept override { return peerClosed_; }
    bool allowsWriteAfterPeerClose() const noexcept override { return !localShutdownQueued_; }
    bool needsWireInput() const noexcept override { return false; }
    bool needsOutboundContinuation() const noexcept override { return false; }
    std::size_t pendingInboundBytes() const noexcept override { return 0; }
    std::size_t pendingOutboundBytes() const noexcept override { return 0; }

private:
    bool localShutdownQueued_ = false;
    bool peerClosed_ = false;
};

} // namespace httpserver

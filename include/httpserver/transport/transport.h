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

    virtual TransportStatus onWireInput(Buffer& wireInput, Buffer& appInput) = 0;
    virtual TransportStatus onWireEof(Buffer& appInput) = 0;
    virtual TransportStatus writePlaintext(std::string_view plaintext, Buffer& wireOutput) = 0;
    virtual TransportStatus flushOutbound(Buffer& wireOutput) = 0;
    virtual TransportStatus initiateShutdown(Buffer& wireOutput) = 0;

    virtual bool isHandshakeComplete() const noexcept = 0;
    virtual bool isShutdownComplete() const noexcept = 0;
    virtual std::size_t pendingInboundBytes() const noexcept = 0;
    virtual std::size_t pendingOutboundBytes() const noexcept = 0;
};

class PlainTransport final : public Transport {
public:
    TransportStatus onWireInput(Buffer& wireInput, Buffer& appInput) override;
    TransportStatus onWireEof(Buffer& appInput) override;
    TransportStatus writePlaintext(std::string_view plaintext, Buffer& wireOutput) override;
    TransportStatus flushOutbound(Buffer& wireOutput) override;
    TransportStatus initiateShutdown(Buffer& wireOutput) override;

    bool isHandshakeComplete() const noexcept override { return true; }
    bool isShutdownComplete() const noexcept override { return shutdownComplete_; }
    std::size_t pendingInboundBytes() const noexcept override { return 0; }
    std::size_t pendingOutboundBytes() const noexcept override { return 0; }

private:
    bool shutdownComplete_ = false;
};

} // namespace httpserver

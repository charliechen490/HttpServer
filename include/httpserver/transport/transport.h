#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace httpserver {

class Buffer;

enum class TransportStatus : std::uint8_t {
    kOk,
    kClosed,
    kError,
};

enum class TransportPhase : std::uint8_t {
    kHandshaking,
    kOpen,
    kPeerClosedWritable,
    kPeerClosedReadOnly,
    kLocalShutdownQueued,
};

enum class WireReadNeed : std::uint8_t {
    kNone,
    kForProgress,
    kForWrite,
};

// Orthogonal directive returned by every Transport step and state() snapshot.
// Hard invariant: when wireReadNeed == WireReadNeed::kForWrite,
// needsOutboundFlush MUST be false.
struct TransportStep {
    TransportStatus status = TransportStatus::kOk;
    TransportPhase phase = TransportPhase::kOpen;
    WireReadNeed wireReadNeed = WireReadNeed::kNone;
    bool needsClosingWireDiscard = false;
    bool needsOutboundFlush = false;
};

// Socket-free per-connection transport adapter exclusively owned by Connection.
// Translates between wire bytes and application plaintext bytes without owning
// a socket descriptor or scheduling epoll events.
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
    // Returns true only when plaintext bytes may be written directly to the wire
    // socket without transport-layer transformation (never true for TLS).
    virtual bool supportsDirectWireWrite() const noexcept { return false; }
};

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
    std::size_t pendingInboundBytes() const noexcept override { return 0; }
    std::size_t pendingOutboundBytes() const noexcept override { return 0; }
    bool supportsDirectWireWrite() const noexcept override { return !localShutdownQueued_; }

private:
    TransportStep makeStep(TransportStatus status) const noexcept;

    bool localShutdownQueued_ = false;
    bool peerClosed_ = false;
};

} // namespace httpserver

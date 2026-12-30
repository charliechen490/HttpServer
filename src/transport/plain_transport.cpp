#include "httpserver/transport/transport.h"

#include "httpserver/net/buffer.h"

namespace httpserver {

TransportStatus PlainTransport::onWireInput(Buffer& wireInput,
                                             Buffer& appInput,
                                             Buffer& /*wireOutput*/) {
    if (wireInput.empty()) {
        return TransportStatus::kOk;
    }
    if (appInput.empty()) {
        appInput.swap(wireInput);
    } else {
        appInput.append(wireInput.readableView());
        wireInput.retrieveAll();
    }
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::onWireEof(Buffer& wireInput,
                                           Buffer& appInput,
                                           Buffer& wireOutput) {
    (void)onWireInput(wireInput, appInput, wireOutput);
    peerClosed_ = true;
    return TransportStatus::kClosed;
}

TransportStatus PlainTransport::discardWireInput(Buffer& wireInput) {
    wireInput.retrieveAll();
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::discardWireEof(Buffer& wireInput) {
    wireInput.retrieveAll();
    peerClosed_ = true;
    return TransportStatus::kClosed;
}

TransportStatus PlainTransport::writePlaintext(std::string_view plaintext, Buffer& wireOutput) {
    if (localShutdownQueued_) {
        return TransportStatus::kClosed;
    }
    wireOutput.append(plaintext);
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::flushOutbound(Buffer& /*wireOutput*/) {
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::initiateShutdown(Buffer& /*wireOutput*/) {
    localShutdownQueued_ = true;
    return TransportStatus::kClosed;
}

} // namespace httpserver

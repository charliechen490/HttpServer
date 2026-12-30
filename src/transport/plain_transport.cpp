#include "httpserver/transport/transport.h"

#include "httpserver/net/buffer.h"

namespace httpserver {

TransportStatus PlainTransport::onWireInput(Buffer& wireInput, Buffer& appInput) {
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

TransportStatus PlainTransport::onWireEof(Buffer& /*appInput*/) {
    shutdownComplete_ = true;
    return TransportStatus::kClosed;
}

TransportStatus PlainTransport::writePlaintext(std::string_view plaintext, Buffer& wireOutput) {
    wireOutput.append(plaintext);
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::flushOutbound(Buffer& /*wireOutput*/) {
    return TransportStatus::kOk;
}

TransportStatus PlainTransport::initiateShutdown(Buffer& /*wireOutput*/) {
    shutdownComplete_ = true;
    return TransportStatus::kClosed;
}

} // namespace httpserver

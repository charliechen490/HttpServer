#include "httpserver/net/buffer.h"
#include "httpserver/transport/transport.h"

#include <gtest/gtest.h>

namespace {

TEST(PlainTransportTest, PassesInboundBytesThroughViaSwapAndAppend) {
    httpserver::PlainTransport transport;
    EXPECT_TRUE(transport.isHandshakeComplete());
    EXPECT_FALSE(transport.isShutdownComplete());
    EXPECT_EQ(transport.pendingInboundBytes(), 0U);
    EXPECT_EQ(transport.pendingOutboundBytes(), 0U);

    httpserver::Buffer wireIn;
    httpserver::Buffer appIn;
    wireIn.append("GET /ping ");
    ASSERT_EQ(transport.onWireInput(wireIn, appIn), httpserver::TransportStatus::kOk);
    EXPECT_TRUE(wireIn.empty());
    EXPECT_EQ(appIn.readableView(), "GET /ping ");

    // Non-empty appIn takes append path.
    wireIn.append("HTTP/1.1\r\n\r\n");
    ASSERT_EQ(transport.onWireInput(wireIn, appIn), httpserver::TransportStatus::kOk);
    EXPECT_TRUE(wireIn.empty());
    EXPECT_EQ(appIn.readableView(), "GET /ping HTTP/1.1\r\n\r\n");
}

TEST(PlainTransportTest, WritesPlaintextAndHandlesEofAndShutdown) {
    httpserver::PlainTransport transport;
    httpserver::Buffer wireOut;
    ASSERT_EQ(transport.writePlaintext("HTTP/1.1 200 OK\r\n\r\n", wireOut),
              httpserver::TransportStatus::kOk);
    EXPECT_EQ(wireOut.readableView(), "HTTP/1.1 200 OK\r\n\r\n");
    EXPECT_EQ(transport.flushOutbound(wireOut), httpserver::TransportStatus::kOk);

    httpserver::Buffer appIn;
    EXPECT_EQ(transport.initiateShutdown(wireOut), httpserver::TransportStatus::kClosed);
    EXPECT_TRUE(transport.isShutdownComplete());
    EXPECT_EQ(transport.onWireEof(appIn), httpserver::TransportStatus::kClosed);
}

} // namespace

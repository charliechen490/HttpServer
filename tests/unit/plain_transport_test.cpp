#include "httpserver/net/buffer.h"
#include "httpserver/transport/transport.h"

#include <gtest/gtest.h>

namespace {

using httpserver::Buffer;
using httpserver::PlainTransport;
using httpserver::TransportPhase;
using httpserver::TransportStatus;
using httpserver::TransportStep;
using httpserver::WireReadNeed;

TEST(PlainTransportTest, PassesInboundBytesThroughViaSwapAndAppend) {
    PlainTransport transport;
    const TransportStep initial = transport.state();
    EXPECT_EQ(initial.status, TransportStatus::kOk);
    EXPECT_EQ(initial.phase, TransportPhase::kOpen);
    EXPECT_EQ(initial.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(initial.needsClosingWireDiscard);
    EXPECT_FALSE(initial.needsOutboundFlush);
    EXPECT_EQ(transport.pendingInboundBytes(), 0U);
    EXPECT_EQ(transport.pendingOutboundBytes(), 0U);
    EXPECT_TRUE(transport.supportsDirectWireWrite());

    Buffer wireIn;
    Buffer appIn;
    Buffer wireOut;
    wireIn.append("GET /ping ");
    const TransportStep s1 = transport.onWireInput(wireIn, appIn, wireOut);
    EXPECT_EQ(s1.status, TransportStatus::kOk);
    EXPECT_EQ(s1.phase, TransportPhase::kOpen);
    EXPECT_EQ(s1.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(s1.needsClosingWireDiscard);
    EXPECT_FALSE(s1.needsOutboundFlush);
    EXPECT_TRUE(wireIn.empty());
    EXPECT_TRUE(wireOut.empty());
    EXPECT_EQ(appIn.readableView(), "GET /ping ");

    // Non-empty appIn takes append path.
    wireIn.append("HTTP/1.1\r\n\r\n");
    const TransportStep s2 = transport.onWireInput(wireIn, appIn, wireOut);
    EXPECT_EQ(s2.status, TransportStatus::kOk);
    EXPECT_EQ(s2.phase, TransportPhase::kOpen);
    EXPECT_EQ(s2.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(s2.needsClosingWireDiscard);
    EXPECT_FALSE(s2.needsOutboundFlush);
    EXPECT_TRUE(wireIn.empty());
    EXPECT_EQ(appIn.readableView(), "GET /ping HTTP/1.1\r\n\r\n");
}

TEST(PlainTransportTest, WritesPlaintextAndTransitionsPhaseOnEofAndShutdown) {
    PlainTransport transport;
    Buffer wireOut;
    const TransportStep ws = transport.writePlaintext("HTTP/1.1 200 OK\r\n\r\n", wireOut);
    EXPECT_EQ(ws.status, TransportStatus::kOk);
    EXPECT_EQ(ws.phase, TransportPhase::kOpen);
    EXPECT_EQ(ws.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(ws.needsClosingWireDiscard);
    EXPECT_FALSE(ws.needsOutboundFlush);
    EXPECT_EQ(wireOut.readableView(), "HTTP/1.1 200 OK\r\n\r\n");

    const TransportStep fl = transport.flushOutbound(wireOut);
    EXPECT_EQ(fl.status, TransportStatus::kOk);
    EXPECT_EQ(fl.phase, TransportPhase::kOpen);
    EXPECT_FALSE(fl.needsOutboundFlush);

    Buffer wireIn;
    Buffer appIn;
    wireIn.append("trailing");
    const TransportStep eof = transport.onWireEof(wireIn, appIn, wireOut);
    EXPECT_EQ(eof.status, TransportStatus::kClosed);
    EXPECT_EQ(eof.phase, TransportPhase::kPeerClosedWritable);
    EXPECT_EQ(eof.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(eof.needsClosingWireDiscard);
    EXPECT_FALSE(eof.needsOutboundFlush);
    EXPECT_EQ(appIn.readableView(), "trailing");

    // Plaintext still permits writing after peer EOF before local shutdown.
    const TransportStep postEofWrite = transport.writePlaintext("still-writable", wireOut);
    EXPECT_EQ(postEofWrite.status, TransportStatus::kOk);
    EXPECT_EQ(postEofWrite.phase, TransportPhase::kPeerClosedWritable);
    EXPECT_TRUE(transport.supportsDirectWireWrite());

    wireIn.append("discard-me");
    const TransportStep d1 = transport.discardWireInput(wireIn);
    EXPECT_EQ(d1.status, TransportStatus::kOk);
    EXPECT_EQ(d1.phase, TransportPhase::kPeerClosedWritable);
    EXPECT_FALSE(d1.needsClosingWireDiscard);
    EXPECT_TRUE(wireIn.empty());

    wireIn.append("discard-eof");
    const TransportStep d2 = transport.discardWireEof(wireIn);
    EXPECT_EQ(d2.status, TransportStatus::kClosed);
    EXPECT_EQ(d2.phase, TransportPhase::kPeerClosedWritable);
    EXPECT_FALSE(d2.needsClosingWireDiscard);
    EXPECT_TRUE(wireIn.empty());

    const TransportStep shut = transport.initiateShutdown(wireOut);
    EXPECT_EQ(shut.status, TransportStatus::kClosed);
    EXPECT_EQ(shut.phase, TransportPhase::kLocalShutdownQueued);
    EXPECT_EQ(shut.wireReadNeed, WireReadNeed::kNone);
    EXPECT_FALSE(shut.needsClosingWireDiscard);
    EXPECT_FALSE(shut.needsOutboundFlush);

    const TransportStep snap = transport.state();
    EXPECT_EQ(snap.status, TransportStatus::kOk);
    EXPECT_EQ(snap.phase, TransportPhase::kLocalShutdownQueued);
    EXPECT_FALSE(snap.needsClosingWireDiscard);
    EXPECT_FALSE(snap.needsOutboundFlush);

    const TransportStep rejected = transport.writePlaintext("nope", wireOut);
    EXPECT_EQ(rejected.status, TransportStatus::kClosed);
    EXPECT_EQ(rejected.phase, TransportPhase::kLocalShutdownQueued);
    EXPECT_FALSE(transport.supportsDirectWireWrite());
}

} // namespace

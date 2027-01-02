#include "httpserver/net/buffer.h"
#include "httpserver/transport/tls_context.h"
#include "tls_test_helpers.h"
#include "transport/tls_transport.h"

#include <gtest/gtest.h>

#include <openssl/bio.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

namespace {

using httpserver::Buffer;
using httpserver::TlsConfig;
using httpserver::TlsContext;
using httpserver::TlsTransportLimits;
using httpserver::TlsVersion;
using httpserver::Transport;
using httpserver::TransportPhase;
using httpserver::TransportStatus;
using httpserver::TransportStep;
using httpserver::WireReadNeed;
using httpserver::detail::TlsTransport;
using httpserver::test_util::MemoryBioTlsClient;
using httpserver::test_util::TempTlsCertFiles;

struct TlsTestPair {
    std::shared_ptr<const TlsContext> serverCtx;
    std::unique_ptr<Transport> serverBase;
    TlsTransport* server = nullptr;
    std::unique_ptr<MemoryBioTlsClient> client;
    Buffer serverWireIn;
    Buffer serverAppIn;
    Buffer serverWireOut;
    std::string clientAppIn;
};

std::string drainBuffer(Buffer& buf) {
    std::string out(buf.readableView());
    buf.retrieveAll();
    return out;
}

bool createPair(const TempTlsCertFiles& certs,
                TlsVersion serverMaxVersion,
                int clientMinVersion,
                int clientMaxVersion,
                TlsTransportLimits limits,
                TlsTestPair& pair) {
    TlsConfig cfg;
    cfg.certChainFile = certs.certPath();
    cfg.privateKeyFile = certs.keyPath();
    cfg.maxProtocolVersion = serverMaxVersion;
    pair.serverCtx = TlsContext::create(cfg);
    if (!pair.serverCtx) {
        return false;
    }
    pair.serverBase = pair.serverCtx->createTransport(limits);
    if (!pair.serverBase) {
        return false;
    }
    pair.server = static_cast<TlsTransport*>(pair.serverBase.get());
    pair.client = std::make_unique<MemoryBioTlsClient>(clientMinVersion, clientMaxVersion);
    return pair.client->valid();
}

void performHandshake(TlsTestPair& pair, std::size_t maxFragmentSize = 0) {
    for (int rounds = 0; rounds < 20000; ++rounds) {
        if (pair.client->isHandshakeComplete() &&
            pair.server->state().phase != TransportPhase::kHandshaking) {
            break;
        }
        if (!pair.client->isHandshakeComplete()) {
            (void)pair.client->stepHandshake();
        }
        std::string c2s = pair.client->drainWire();
        if (!c2s.empty()) {
            const std::size_t step = maxFragmentSize == 0 ? c2s.size() : maxFragmentSize;
            for (std::size_t off = 0; off < c2s.size(); off += step) {
                const std::size_t n = std::min(step, c2s.size() - off);
                pair.serverWireIn.append(c2s.data() + off, n);
                const TransportStep st = pair.server->onWireInput(
                    pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
                ASSERT_NE(st.status, TransportStatus::kError);
            }
        }
        std::string s2c = drainBuffer(pair.serverWireOut);
        if (!s2c.empty()) {
            const std::size_t step = maxFragmentSize == 0 ? s2c.size() : maxFragmentSize;
            for (std::size_t off = 0; off < s2c.size(); off += step) {
                const std::size_t n = std::min(step, s2c.size() - off);
                pair.client->feedWire(std::string_view(s2c.data() + off, n));
                if (!pair.client->isHandshakeComplete()) {
                    (void)pair.client->stepHandshake();
                } else {
                    pair.clientAppIn += pair.client->readPlaintext();
                }
            }
        }
    }
    ASSERT_TRUE(pair.client->isHandshakeComplete());
    ASSERT_EQ(pair.server->state().phase, TransportPhase::kOpen);
    // Flush any trailing TLS 1.3 post-handshake messages (e.g. NewSessionTicket).
    std::string trailing = drainBuffer(pair.serverWireOut);
    if (!trailing.empty()) {
        pair.client->feedWire(trailing);
        pair.clientAppIn += pair.client->readPlaintext();
    }
}

struct WriteRetryInjectorState {
    int failRemaining = 0;
    int triggeredCount = 0;
    bool retryRead = false;
};

WriteRetryInjectorState* gRetryState = nullptr;

long failWriteBioCallback(BIO* bio,
                          int oper,
                          const char* /*argp*/,
                          std::size_t /*len*/,
                          int /*argi*/,
                          long /*argl*/,
                          int ret,
                          std::size_t* /*processed*/) {
    if (oper == BIO_CB_WRITE && gRetryState != nullptr && gRetryState->failRemaining > 0) {
        --gRetryState->failRemaining;
        ++gRetryState->triggeredCount;
        if (gRetryState->retryRead) {
            BIO_set_retry_read(bio);
        } else {
            BIO_set_retry_write(bio);
        }
        return -1;
    }
    return ret;
}

class ScopedWriteRetryInjector {
public:
    ScopedWriteRetryInjector(BIO* bio, WriteRetryInjectorState& state) noexcept : bio_(bio) {
        gRetryState = &state;
        BIO_set_callback_ex(bio_, failWriteBioCallback);
    }

    ~ScopedWriteRetryInjector() { reset(); }

    ScopedWriteRetryInjector(const ScopedWriteRetryInjector&) = delete;
    ScopedWriteRetryInjector& operator=(const ScopedWriteRetryInjector&) = delete;

    void reset() noexcept {
        if (bio_ != nullptr) {
            BIO_set_callback_ex(bio_, nullptr);
            bio_ = nullptr;
            gRetryState = nullptr;
        }
    }

private:
    BIO* bio_ = nullptr;
};

long failReadBioCallback(BIO* bio,
                         int oper,
                         const char* /*argp*/,
                         std::size_t /*len*/,
                         int /*argi*/,
                         long /*argl*/,
                         int ret,
                         std::size_t* /*processed*/) {
    if (oper == BIO_CB_READ) {
        BIO_set_retry_read(bio);
        return -1;
    }
    return ret;
}

class ScopedReadRetryInjector {
public:
    explicit ScopedReadRetryInjector(BIO* bio) noexcept : bio_(bio) {
        BIO_set_callback_ex(bio_, failReadBioCallback);
    }

    ~ScopedReadRetryInjector() { reset(); }

    ScopedReadRetryInjector(const ScopedReadRetryInjector&) = delete;
    ScopedReadRetryInjector& operator=(const ScopedReadRetryInjector&) = delete;

    void reset() noexcept {
        if (bio_ != nullptr) {
            BIO_set_callback_ex(bio_, nullptr);
            bio_ = nullptr;
        }
    }

private:
    BIO* bio_ = nullptr;
};

TEST(TlsTransportTest, ValidatesTlsContextConfigurationAndOptions) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    std::string err;
    {
        TlsConfig cfg;
        EXPECT_EQ(TlsContext::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }
    {
        TlsConfig cfg;
        cfg.certChainFile = "/nonexistent/cert.pem";
        cfg.privateKeyFile = "/nonexistent/key.pem";
        EXPECT_EQ(TlsContext::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }
    {
        TlsConfig cfg;
        cfg.certChainFile = certs.certPath();
        cfg.privateKeyFile = certs.otherKeyPath();
        EXPECT_EQ(TlsContext::create(cfg, &err), nullptr);
        EXPECT_TRUE(err.find("check_private_key") != std::string::npos ||
                    err.find("key values mismatch") != std::string::npos)
            << err;
    }

    TlsConfig validCfg;
    validCfg.certChainFile = certs.certPath();
    validCfg.privateKeyFile = certs.keyPath();
    validCfg.maxProtocolVersion = TlsVersion::kTls1_2;
    auto ctx = TlsContext::create(validCfg, &err);
    ASSERT_NE(ctx, nullptr) << err;

    auto transportBase = ctx->createTransport();
    ASSERT_NE(transportBase, nullptr);
    auto* tls = static_cast<TlsTransport*>(transportBase.get());
    SSL* ssl = tls->nativeSslForTest();
    ASSERT_NE(ssl, nullptr);

    // Verify required options and default write mode.
    const std::uint64_t opts = SSL_get_options(ssl);
    EXPECT_NE(opts & SSL_OP_NO_COMPRESSION, 0U);
    EXPECT_NE(opts & SSL_OP_NO_RENEGOTIATION, 0U);
    EXPECT_EQ(opts & SSL_OP_IGNORE_UNEXPECTED_EOF, 0U);

    const long mode = SSL_get_mode(ssl);
    EXPECT_EQ(mode & SSL_MODE_ENABLE_PARTIAL_WRITE, 0L);
    EXPECT_EQ(mode & SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, 0L);

    // Non-interactive password callback MUST be installed on the underlying SSL_CTX.
    SSL_CTX* rawCtx = SSL_get_SSL_CTX(ssl);
    ASSERT_NE(rawCtx, nullptr);
    EXPECT_NE(SSL_CTX_get_default_passwd_cb(rawCtx), nullptr);

    // Lazy 16 KiB inflight chunk must NOT be allocated before first write.
    EXPECT_FALSE(tls->hasInflightChunkAllocated());
    const TransportStep initial = tls->state();
    EXPECT_EQ(initial.status, TransportStatus::kOk);
    EXPECT_EQ(initial.phase, TransportPhase::kHandshaking);
    EXPECT_EQ(initial.wireReadNeed, WireReadNeed::kForProgress);
    EXPECT_TRUE(initial.needsClosingWireDiscard);
    EXPECT_FALSE(initial.needsOutboundFlush);

    // Pre-handshake application write MUST fail without touching SSL*.
    Buffer wireOut;
    const TransportStep early = tls->writePlaintext("too-early", wireOut);
    EXPECT_EQ(early.status, TransportStatus::kError);
    EXPECT_EQ(early.phase, TransportPhase::kHandshaking);
    EXPECT_FALSE(tls->hasInflightChunkAllocated());
}

TEST(TlsTransportTest, RejectsEncryptedPrivateKeyWithoutInteractivePrompt) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    TlsConfig cfg;
    cfg.certChainFile = certs.certPath();
    cfg.privateKeyFile = certs.encryptedKeyPath();

    std::string err;
    const auto start = std::chrono::steady_clock::now();
    auto ctx = TlsContext::create(cfg, &err);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_EQ(ctx, nullptr);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("SSL_CTX_use_PrivateKey_file"), std::string::npos) << err;
    EXPECT_NE(err.find("passphrase"), std::string::npos) << err;
    EXPECT_LT(elapsed, std::chrono::seconds(2));
}

TEST(TlsTransportTest, HandshakesWithOneByteFragmentationOnTls12AndTls13) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    for (const auto& [srvMax, cliMin, cliMax, expectedVer] :
         {std::tuple{TlsVersion::kTls1_2, TLS1_2_VERSION, TLS1_2_VERSION, TLS1_2_VERSION},
          std::tuple{TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TLS1_3_VERSION}}) {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(certs, srvMax, cliMin, cliMax, TlsTransportLimits{}, pair));

        performHandshake(pair, 1);
        EXPECT_EQ(pair.client->version(), expectedVer);
        EXPECT_EQ(pair.server->negotiatedVersionForTest(), expectedVer);

        const std::string request = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
        ASSERT_TRUE(pair.client->writePlaintext(request));
        const std::string reqWire = pair.client->drainWire();
        for (char ch : reqWire) {
            pair.serverWireIn.append(&ch, 1);
            ASSERT_NE(pair.server
                          ->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut)
                          .status,
                      TransportStatus::kError);
        }
        EXPECT_EQ(pair.serverAppIn.readableView(), request);

        const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nworld";
        const TransportStep ws = pair.server->writePlaintext(response, pair.serverWireOut);
        ASSERT_EQ(ws.status, TransportStatus::kOk);
        EXPECT_EQ(ws.phase, TransportPhase::kOpen);
        EXPECT_FALSE(ws.needsOutboundFlush);
        const std::string respWire = drainBuffer(pair.serverWireOut);
        for (char ch : respWire) {
            pair.client->feedWire(std::string_view(&ch, 1));
            pair.clientAppIn += pair.client->readPlaintext();
        }
        EXPECT_EQ(pair.clientAppIn, response);
    }
}

TEST(TlsTransportTest, EnforcesFixedInflightChunkAddressAndRetryInvariantOnWantWrite) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    TlsTestPair pair;
    ASSERT_TRUE(createPair(
        certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
    performHandshake(pair);
    EXPECT_FALSE(pair.server->hasInflightChunkAllocated());

    WriteRetryInjectorState state;
    state.failRemaining = 2;
    ScopedWriteRetryInjector injector(pair.server->nativeWbioForTest(), state);

    // First write allocates the 16 KiB inflight chunk and triggers WANT_WRITE retry.
    const std::string firstPayload(20 * 1024, 'A');
    const TransportStep st1 = pair.server->writePlaintext(firstPayload, pair.serverWireOut);
    EXPECT_EQ(st1.status, TransportStatus::kOk);
    EXPECT_EQ(st1.phase, TransportPhase::kOpen);
    EXPECT_NE(st1.wireReadNeed, WireReadNeed::kForWrite);
    EXPECT_TRUE(st1.needsOutboundFlush);
    EXPECT_GE(state.triggeredCount, 1);
    ASSERT_TRUE(pair.server->hasInflightChunkAllocated());
    const char* firstAddr = pair.server->inflightChunkDataForTest();
    EXPECT_EQ(pair.server->inflightLenForTest(), TlsTransport::kInflightChunkSize);

    // Appending a large payload forces pendingPlaintext_ Buffer reallocation;
    // inflightChunk_ address and contents MUST remain unchanged.
    const std::string secondPayload(128 * 1024, 'B');
    const TransportStep st2 = pair.server->writePlaintext(secondPayload, pair.serverWireOut);
    EXPECT_EQ(st2.status, TransportStatus::kOk);
    EXPECT_TRUE(st2.needsOutboundFlush);
    EXPECT_EQ(pair.server->inflightChunkDataForTest(), firstAddr);
    EXPECT_EQ(pair.server->inflightLenForTest(), TlsTransport::kInflightChunkSize);

    // Flush until all ciphertext is delivered.
    while (pair.server->state().needsOutboundFlush || !pair.serverWireOut.empty()) {
        const TransportStep fl = pair.server->flushOutbound(pair.serverWireOut);
        ASSERT_NE(fl.status, TransportStatus::kError);
        const std::string wire = drainBuffer(pair.serverWireOut);
        if (!wire.empty()) {
            pair.client->feedWire(wire);
            pair.clientAppIn += pair.client->readPlaintext();
        }
    }

    injector.reset();

    EXPECT_EQ(pair.server->inflightChunkDataForTest(), firstAddr);
    EXPECT_EQ(pair.clientAppIn, firstPayload + secondPayload);
}

TEST(TlsTransportTest, EnforcesHeadroomOverflowProtectionInboundCapAndRefusesShutdownOnFatalError) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // 1. Overflow in maxWriteBufferBytes + tlsWriteHeadroom MUST fail closed on drainWbio.
    {
        TlsTransportLimits limits;
        limits.maxWriteBufferBytes = std::numeric_limits<std::size_t>::max() - 1024;
        limits.tlsWriteHeadroom = 64 * 1024;
        TlsTestPair pair;
        ASSERT_TRUE(
            createPair(certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
        (void)pair.client->stepHandshake();
        pair.serverWireIn.append(pair.client->drainWire());
        EXPECT_EQ(pair.server
                      ->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut)
                      .status,
                  TransportStatus::kError);
        EXPECT_TRUE(pair.server->hasFatalError());
        EXPECT_TRUE(pair.serverWireOut.empty());
        // Fatal error MUST refuse SSL_shutdown().
        const TransportStep shut = pair.server->initiateShutdown(pair.serverWireOut);
        EXPECT_EQ(shut.status, TransportStatus::kError);
        EXPECT_NE(shut.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_FALSE(shut.needsClosingWireDiscard);
        EXPECT_FALSE(shut.needsOutboundFlush);
        EXPECT_TRUE(pair.serverWireOut.empty());
    }

    // 2. Application outbound write exceeding maxWriteBufferBytes is rejected.
    {
        TlsTransportLimits limits;
        limits.maxWriteBufferBytes = 4096;
        limits.tlsWriteHeadroom = 1024;
        TlsTestPair pair;
        ASSERT_TRUE(
            createPair(certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
        performHandshake(pair);
        const std::string tooBig(5000, 'X');
        EXPECT_EQ(pair.server->writePlaintext(tooBig, pair.serverWireOut).status,
                  TransportStatus::kError);
        EXPECT_TRUE(pair.serverWireOut.empty());
    }

    // 3. Inbound ciphertext exceeding maxTlsInputBytes triggers fatal error (no SSL_shutdown).
    {
        TlsTransportLimits limits;
        limits.maxTlsInputBytes = 128;
        TlsTestPair pair;
        ASSERT_TRUE(
            createPair(certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
        // Flood garbage larger than maxTlsInputBytes before handshake finishes.
        pair.serverWireIn.append(std::string(512, '\x16'));
        EXPECT_EQ(pair.server
                      ->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut)
                      .status,
                  TransportStatus::kError);
        EXPECT_TRUE(pair.server->hasFatalError());
        EXPECT_EQ(pair.server->initiateShutdown(pair.serverWireOut).status,
                  TransportStatus::kError);
    }

    // 4. Exact maxTlsInputBytes boundary with trailing byte in wireInput (when SSL leaves rbio
    //    unconsumed and returns WANT_READ) MUST fail closed instead of stranding bytes.
    {
        TlsTransportLimits limits;
        limits.maxTlsInputBytes = 64;
        TlsTestPair pair;
        ASSERT_TRUE(
            createPair(certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
        ScopedReadRetryInjector readInjector(pair.server->nativeRbioForTest());
        std::string partialHello("\x16\x03\x01\x01\xf4", 5);
        partialHello.append(60, 'H'); // 65 total bytes (> 64 cap)
        pair.serverWireIn.append(partialHello);
        EXPECT_EQ(pair.server
                      ->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut)
                      .status,
                  TransportStatus::kError);
        readInjector.reset();
        EXPECT_TRUE(pair.server->hasFatalError());
        EXPECT_EQ(pair.server->initiateShutdown(pair.serverWireOut).status,
                  TransportStatus::kError);
    }
}

TEST(TlsTransportTest, RespectsCiphertextPacingWaterMarkAndSignalsContinuation) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    TlsTransportLimits limits;
    limits.ciphertextPacingWaterMark = 64 * 1024;

    TlsTestPair pair;
    ASSERT_TRUE(
        createPair(certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
    performHandshake(pair);

    const std::string big(256 * 1024, 'P');
    const TransportStep st = pair.server->writePlaintext(big, pair.serverWireOut);
    EXPECT_EQ(st.status, TransportStatus::kOk);
    EXPECT_EQ(st.phase, TransportPhase::kOpen);
    EXPECT_NE(st.wireReadNeed, WireReadNeed::kForWrite);
    // Pacing stops shortly after crossing 64 KiB watermark while plaintext remains queued.
    EXPECT_GE(pair.serverWireOut.readableBytes(), 64U * 1024U);
    EXPECT_LT(pair.serverWireOut.readableBytes(), 128U * 1024U);
    EXPECT_TRUE(st.needsOutboundFlush);

    // Simulate budget exhaustion draining wireOutput to empty while plaintext remains.
    int rounds = 0;
    while (!pair.serverWireOut.empty() || pair.server->state().needsOutboundFlush) {
        ++rounds;
        ASSERT_LT(rounds, 100);
        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        pair.clientAppIn += pair.client->readPlaintext();
        if (pair.server->state().needsOutboundFlush) {
            ASSERT_NE(pair.server->flushOutbound(pair.serverWireOut).status,
                      TransportStatus::kError);
        }
    }
    EXPECT_EQ(pair.clientAppIn, big);
}

TEST(TlsTransportTest, ThreeStepEofDistinguishesCleanCloseNotifyFromUnexpectedEof) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // 1. Clean close_notify followed by TCP EOF.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        ASSERT_TRUE(pair.client->writePlaintext("final-bytes"));
        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());

        // Step 1-3 all inside onWireEof: trailing data + close_notify decoded cleanly.
        const TransportStep eof =
            pair.server->onWireEof(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(eof.status, TransportStatus::kClosed);
        EXPECT_EQ(eof.phase, TransportPhase::kPeerClosedWritable);
        EXPECT_FALSE(eof.needsClosingWireDiscard);
        EXPECT_EQ(pair.serverAppIn.readableView(), "final-bytes");
        EXPECT_FALSE(pair.server->hadUnexpectedEof());
        EXPECT_FALSE(pair.server->hasFatalError());
    }

    // 2. Bare TCP EOF without close_notify -> UNEXPECTED_EOF error.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        ASSERT_TRUE(pair.client->writePlaintext("no-close-notify"));
        pair.serverWireIn.append(pair.client->drainWire());

        const TransportStep eof =
            pair.server->onWireEof(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(eof.status, TransportStatus::kError);
        EXPECT_EQ(pair.serverAppIn.readableView(), "no-close-notify");
        EXPECT_TRUE(pair.server->hadUnexpectedEof());
        EXPECT_TRUE(pair.server->hasFatalError());
        EXPECT_EQ(pair.server->initiateShutdown(pair.serverWireOut).status,
                  TransportStatus::kError);
    }
}

TEST(TlsTransportTest, DifferentiatesTls12AndTls13PassiveCloseSemantics) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // 1. TLS 1.2 passive close when clean: transitions to kPeerClosedReadOnly, rejects
    //    further writes, and replies close_notify on initiateShutdown() -> kLocalShutdownQueued.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_2, TLS1_2_VERSION, TLS1_2_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);
        EXPECT_TRUE(pair.server->state().needsClosingWireDiscard);

        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep peerClose =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(peerClose.status, TransportStatus::kClosed);
        EXPECT_EQ(peerClose.phase, TransportPhase::kPeerClosedReadOnly);
        EXPECT_EQ(peerClose.wireReadNeed, WireReadNeed::kNone);
        EXPECT_FALSE(peerClose.needsClosingWireDiscard);
        EXPECT_FALSE(peerClose.needsOutboundFlush);

        // Further application writes are forbidden in kPeerClosedReadOnly.
        const TransportStep rejected = pair.server->writePlaintext("nope", pair.serverWireOut);
        EXPECT_EQ(rejected.status, TransportStatus::kClosed);
        EXPECT_EQ(rejected.phase, TransportPhase::kPeerClosedReadOnly);
        EXPECT_TRUE(pair.serverWireOut.empty());

        const TransportStep shut = pair.server->initiateShutdown(pair.serverWireOut);
        EXPECT_EQ(shut.status, TransportStatus::kClosed);
        EXPECT_EQ(shut.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_FALSE(shut.needsClosingWireDiscard);
        EXPECT_FALSE(shut.needsOutboundFlush);
        EXPECT_FALSE(pair.serverWireOut.empty());

        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        (void)pair.client->readPlaintext();
        EXPECT_TRUE(pair.client->receivedCloseNotify());
    }

    // 2. TLS 1.2 passive close with unsent ciphertext in wireOutput -> abnormal close (no splice).
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_2, TLS1_2_VERSION, TLS1_2_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        ASSERT_EQ(pair.server->writePlaintext("unsent-record", pair.serverWireOut).status,
                  TransportStatus::kOk);
        ASSERT_FALSE(pair.serverWireOut.empty());

        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep err =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(err.status, TransportStatus::kError);
        EXPECT_NE(err.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_TRUE(pair.server->hasFatalError());
    }

    // 3. TLS 1.3 passive close: transitions to kPeerClosedWritable, allows writing admitted
    //    response BEFORE sending close_notify, then transitions to kLocalShutdownQueued.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);
        EXPECT_TRUE(pair.server->state().needsClosingWireDiscard);

        ASSERT_TRUE(pair.client->writePlaintext("req"));
        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep peerClose =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(peerClose.status, TransportStatus::kClosed);
        EXPECT_EQ(peerClose.phase, TransportPhase::kPeerClosedWritable);
        EXPECT_EQ(peerClose.wireReadNeed, WireReadNeed::kNone);
        EXPECT_FALSE(peerClose.needsClosingWireDiscard);
        EXPECT_FALSE(peerClose.needsOutboundFlush);
        EXPECT_EQ(pair.serverAppIn.readableView(), "req");

        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
        const TransportStep ws = pair.server->writePlaintext(resp, pair.serverWireOut);
        ASSERT_EQ(ws.status, TransportStatus::kOk);
        EXPECT_EQ(ws.phase, TransportPhase::kPeerClosedWritable);

        const TransportStep shut = pair.server->initiateShutdown(pair.serverWireOut);
        ASSERT_NE(shut.status, TransportStatus::kError);
        EXPECT_EQ(shut.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_FALSE(shut.needsClosingWireDiscard);

        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        pair.clientAppIn += pair.client->readPlaintext();
        EXPECT_EQ(pair.clientAppIn, resp);
        EXPECT_TRUE(pair.client->receivedCloseNotify());
    }
}

TEST(TlsTransportTest, EnforcesWriteWantReadInvariantAndClosingWireDiscardToggle) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // 1. Handshake & partial read report wireReadNeed == kForProgress;
    //    write-path WANT_READ reports wireReadNeed == kForWrite AND needsOutboundFlush == false.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));

        // Handshake incomplete -> kHandshaking + kForProgress + needsClosingWireDiscard.
        const TransportStep preHs = pair.server->state();
        EXPECT_EQ(preHs.phase, TransportPhase::kHandshaking);
        EXPECT_EQ(preHs.wireReadNeed, WireReadNeed::kForProgress);
        EXPECT_TRUE(preHs.needsClosingWireDiscard);
        EXPECT_FALSE(preHs.needsOutboundFlush);

        performHandshake(pair);

        // Partial TLS record -> kOpen + kForProgress.
        ASSERT_TRUE(pair.client->writePlaintext("hello-partial"));
        const std::string record = pair.client->drainWire();
        ASSERT_GT(record.size(), 4U);
        pair.serverWireIn.append(record.data(), 3);
        const TransportStep partial =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(partial.status, TransportStatus::kOk);
        EXPECT_EQ(partial.phase, TransportPhase::kOpen);
        EXPECT_EQ(partial.wireReadNeed, WireReadNeed::kForProgress);
        EXPECT_TRUE(partial.needsClosingWireDiscard);

        // Inject WANT_READ on wbio during SSL_write_ex.
        WriteRetryInjectorState state;
        state.failRemaining = 1;
        state.retryRead = true;
        ScopedWriteRetryInjector injector(pair.server->nativeWbioForTest(), state);

        const TransportStep wr = pair.server->writePlaintext("blocked-write", pair.serverWireOut);
        EXPECT_EQ(state.triggeredCount, 1);
        EXPECT_EQ(wr.status, TransportStatus::kOk);
        EXPECT_EQ(wr.phase, TransportPhase::kOpen);
        EXPECT_EQ(wr.wireReadNeed, WireReadNeed::kForWrite);
        // Hard invariant: wireReadNeed == kForWrite => needsOutboundFlush MUST be false.
        EXPECT_FALSE(wr.needsOutboundFlush);
        EXPECT_GT(pair.server->pendingOutboundBytes(), 0U);

        // Snapshot state() must uphold the same hard invariant.
        const TransportStep snap = pair.server->state();
        EXPECT_EQ(snap.wireReadNeed, WireReadNeed::kForWrite);
        EXPECT_FALSE(snap.needsOutboundFlush);

        // Delivering the remainder of the wire record unblocks the pending write on wire input.
        injector.reset();
        pair.serverWireIn.append(record.data() + 3, record.size() - 3);
        const TransportStep resumed =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(resumed.status, TransportStatus::kOk);
        EXPECT_NE(resumed.wireReadNeed, WireReadNeed::kForWrite);
        EXPECT_FALSE(resumed.needsOutboundFlush);
        EXPECT_EQ(pair.serverAppIn.readableView(), "hello-partial");

        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        pair.clientAppIn += pair.client->readPlaintext();
        EXPECT_EQ(pair.clientAppIn, "blocked-write");
    }

    // 2. Shutdown WANT_READ also upholds wireReadNeed == kForWrite => needsOutboundFlush == false,
    //    and active close toggles needsClosingWireDiscard true -> false once peer close_notify lands.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        WriteRetryInjectorState state;
        state.failRemaining = 1;
        state.retryRead = true;
        ScopedWriteRetryInjector injector(pair.server->nativeWbioForTest(), state);

        const TransportStep shutBlocked = pair.server->initiateShutdown(pair.serverWireOut);
        EXPECT_EQ(state.triggeredCount, 1);
        EXPECT_EQ(shutBlocked.status, TransportStatus::kOk);
        EXPECT_EQ(shutBlocked.phase, TransportPhase::kOpen);
        EXPECT_EQ(shutBlocked.wireReadNeed, WireReadNeed::kForWrite);
        EXPECT_FALSE(shutBlocked.needsOutboundFlush);
        EXPECT_TRUE(shutBlocked.needsClosingWireDiscard);

        injector.reset();

        // Wire input retries SSL_shutdown(), emitting local close_notify -> kLocalShutdownQueued.
        ASSERT_TRUE(pair.client->writePlaintext("trailing-app"));
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep shutDone =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(shutDone.status, TransportStatus::kOk);
        EXPECT_EQ(shutDone.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_NE(shutDone.wireReadNeed, WireReadNeed::kForWrite);
        EXPECT_FALSE(shutDone.needsOutboundFlush);
        // Peer has NOT sent close_notify yet, so closing discard still needs wire decryption.
        EXPECT_TRUE(shutDone.needsClosingWireDiscard);
        EXPECT_FALSE(pair.serverWireOut.empty());

        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        (void)pair.client->readPlaintext();
        EXPECT_TRUE(pair.client->receivedCloseNotify());

        // App data during closing discard keeps needsClosingWireDiscard == true.
        ASSERT_TRUE(pair.client->writePlaintext("discard-app-data"));
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep disc1 = pair.server->discardWireInput(pair.serverWireIn);
        EXPECT_EQ(disc1.status, TransportStatus::kOk);
        EXPECT_EQ(disc1.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_TRUE(disc1.needsClosingWireDiscard);

        // Peer close_notify flips needsClosingWireDiscard from true -> false.
        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep disc2 = pair.server->discardWireInput(pair.serverWireIn);
        EXPECT_EQ(disc2.status, TransportStatus::kClosed);
        EXPECT_EQ(disc2.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_FALSE(disc2.needsClosingWireDiscard);
    }

    // 3. TLS 1.2 shutdown WANT_READ resolved alongside peer close_notify: local close_notify
    //    sitting in wireOutput MUST NOT trigger the unsent-ciphertext abort.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_2, TLS1_2_VERSION, TLS1_2_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        WriteRetryInjectorState state;
        state.failRemaining = 1;
        state.retryRead = true;
        ScopedWriteRetryInjector injector(pair.server->nativeWbioForTest(), state);

        const TransportStep shutBlocked = pair.server->initiateShutdown(pair.serverWireOut);
        EXPECT_EQ(state.triggeredCount, 1);
        EXPECT_EQ(shutBlocked.status, TransportStatus::kOk);
        EXPECT_EQ(shutBlocked.wireReadNeed, WireReadNeed::kForWrite);
        EXPECT_FALSE(shutBlocked.needsOutboundFlush);

        injector.reset();

        // Peer sends TLS 1.2 close_notify; onWireInput emits local close_notify into
        // serverWireOut and then reads peer close_notify in the same step.
        (void)pair.client->shutdown();
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep done =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(done.status, TransportStatus::kClosed);
        EXPECT_EQ(done.phase, TransportPhase::kLocalShutdownQueued);
        EXPECT_EQ(done.wireReadNeed, WireReadNeed::kNone);
        EXPECT_FALSE(done.needsClosingWireDiscard);
        EXPECT_FALSE(done.needsOutboundFlush);
        EXPECT_FALSE(pair.server->hasFatalError());
        EXPECT_FALSE(pair.serverWireOut.empty());

        pair.client->feedWire(drainBuffer(pair.serverWireOut));
        (void)pair.client->readPlaintext();
        EXPECT_TRUE(pair.client->receivedCloseNotify());
    }
}

struct WbioReadObserverState {
    const char* rangeBegin = nullptr;
    const char* rangeEnd = nullptr;
    std::size_t readCalls = 0;
    std::size_t outsideRangeCalls = 0;
};

WbioReadObserverState* gWbioReadObserver = nullptr;

long observeWbioReadCallback(BIO* /*bio*/,
                             int oper,
                             const char* argp,
                             std::size_t /*len*/,
                             int /*argi*/,
                             long /*argl*/,
                             int ret,
                             std::size_t* /*processed*/) {
    if (oper == BIO_CB_READ && gWbioReadObserver != nullptr) {
        ++gWbioReadObserver->readCalls;
        if (std::less<const char*>{}(argp, gWbioReadObserver->rangeBegin) ||
            std::greater_equal<const char*>{}(argp, gWbioReadObserver->rangeEnd)) {
            ++gWbioReadObserver->outsideRangeCalls;
        }
    }
    return ret;
}

class ScopedWbioReadObserver {
public:
    ScopedWbioReadObserver(BIO* bio, WbioReadObserverState& state) noexcept : bio_(bio) {
        gWbioReadObserver = &state;
        BIO_set_callback_ex(bio_, observeWbioReadCallback);
    }

    ~ScopedWbioReadObserver() { reset(); }

    ScopedWbioReadObserver(const ScopedWbioReadObserver&) = delete;
    ScopedWbioReadObserver& operator=(const ScopedWbioReadObserver&) = delete;

    void reset() noexcept {
        if (bio_ != nullptr) {
            BIO_set_callback_ex(bio_, nullptr);
            bio_ = nullptr;
            gWbioReadObserver = nullptr;
        }
    }

private:
    BIO* bio_ = nullptr;
};

TEST(TlsTransportTest, ZeroCopyWbioDrainAndDirectAppReadPreserveLimitsAndRetries) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // 1. drainWbio writes directly into wireOutput's writable slice without a 16 KiB stack bounce.
    {
        TlsTransportLimits limits;
        limits.maxWriteBufferBytes = 128 * 1024;
        limits.ciphertextPacingWaterMark = 64 * 1024;

        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, limits, pair));
        performHandshake(pair);

        Buffer wireOut(64 * 1024);
        const char* outBegin = wireOut.writableData();
        const char* outEnd = outBegin + wireOut.writableBytes();
        ASSERT_NE(outBegin, nullptr);

        WbioReadObserverState obs;
        obs.rangeBegin = outBegin;
        obs.rangeEnd = outEnd;
        ScopedWbioReadObserver guard(pair.server->nativeWbioForTest(), obs);

        const std::string payload(24 * 1024, 'K');
        const TransportStep ws = pair.server->writePlaintext(payload, wireOut);
        EXPECT_EQ(ws.status, TransportStatus::kOk);
        EXPECT_GT(obs.readCalls, 0U);
        EXPECT_EQ(obs.outsideRangeCalls, 0U);
        EXPECT_FALSE(wireOut.empty());

        guard.reset();

        pair.client->feedWire(drainBuffer(wireOut));
        EXPECT_EQ(pair.client->readPlaintext(), payload);
    }

    // 2. readAppData decrypts directly into appInput without over-allocating small requests
    //    and handles compaction + multi-record (>32 KiB) fragmented payloads cleanly.
    {
        TlsTestPair pair;
        ASSERT_TRUE(createPair(
            certs, TlsVersion::kTls1_3, TLS1_3_VERSION, TLS1_3_VERSION, TlsTransportLimits{}, pair));
        performHandshake(pair);

        ASSERT_EQ(pair.serverAppIn.capacity(), 0U);

        const std::string smallReq(200, 'S');
        ASSERT_TRUE(pair.client->writePlaintext(smallReq));
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep s1 =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(s1.status, TransportStatus::kOk);
        EXPECT_EQ(pair.serverAppIn.readableView(), smallReq);
        EXPECT_EQ(pair.serverAppIn.size(), Buffer::kInitialSize);

        // Partial retrieve creates front prependable room; next read compacts cleanly.
        pair.serverAppIn.retrieve(150);
        const std::string nextReq(3800, 'M');
        ASSERT_TRUE(pair.client->writePlaintext(nextReq));
        pair.serverWireIn.append(pair.client->drainWire());
        const TransportStep s2 =
            pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
        EXPECT_EQ(s2.status, TransportStatus::kOk);
        EXPECT_EQ(pair.serverAppIn.readableView(), std::string(50, 'S') + nextReq);
        EXPECT_EQ(pair.serverAppIn.size(), Buffer::kInitialSize);

        pair.serverAppIn.retrieveAll();

        // Multi-record payload (>32 KiB) delivered in fragmented chunks.
        const std::string largeReq(40 * 1024, 'L');
        ASSERT_TRUE(pair.client->writePlaintext(largeReq));
        const std::string wire = pair.client->drainWire();
        for (std::size_t off = 0; off < wire.size(); off += 137) {
            const std::size_t chunk = std::min<std::size_t>(137, wire.size() - off);
            pair.serverWireIn.append(wire.data() + off, chunk);
            const TransportStep st =
                pair.server->onWireInput(pair.serverWireIn, pair.serverAppIn, pair.serverWireOut);
            ASSERT_EQ(st.status, TransportStatus::kOk);
        }
        EXPECT_EQ(pair.serverAppIn.readableView(), largeReq);
    }
}

} // namespace

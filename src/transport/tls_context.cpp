#include "httpserver/transport/tls_context.h"
#include "transport/tls_transport.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <string>
#include <utility>

namespace httpserver {
namespace {

std::string drainOpenSslErrors(const char* prefix) {
    std::string out(prefix);
    char buf[256];
    while (unsigned long err = ERR_get_error()) {
        ERR_error_string_n(err, buf, sizeof(buf));
        out.append(": ");
        out.append(buf);
    }
    return out;
}

void setError(std::string* errorOut, const char* prefix) {
    if (errorOut != nullptr) {
        *errorOut = drainOpenSslErrors(prefix);
    } else {
        ERR_clear_error();
    }
}

void setMessage(std::string* errorOut, const char* msg) {
    if (errorOut != nullptr) {
        *errorOut = msg;
    }
}

int noPassphraseCallback(char* /*buf*/,
                         int /*size*/,
                         int /*rwflag*/,
                         void* userdata) noexcept {
    if (userdata != nullptr) {
        *static_cast<bool*>(userdata) = true;
    }
    return 0;
}

bool mapMaxVersion(TlsVersion ver, int& outOpenSslVersion) noexcept {
    switch (ver) {
        case TlsVersion::kTls1_2:
            outOpenSslVersion = TLS1_2_VERSION;
            return true;
        case TlsVersion::kTls1_3:
            outOpenSslVersion = TLS1_3_VERSION;
            return true;
    }
    return false;
}

} // namespace

struct TlsContext::Impl {
    TlsConfig config;
    detail::UniqueSslCtx ctx;

    Impl(TlsConfig cfg, detail::UniqueSslCtx c)
        : config(std::move(cfg)),
          ctx(std::move(c)) {}
};

TlsContext::TlsContext(std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

TlsContext::~TlsContext() = default;

std::shared_ptr<const TlsContext> TlsContext::create(const TlsConfig& config,
                                                     std::string* errorOut) {
    ERR_clear_error();

    if (config.certChainFile.empty() || config.privateKeyFile.empty()) {
        setMessage(errorOut, "TLS certificate chain and private key paths must be non-empty");
        return nullptr;
    }
    if (config.maxTlsInputBytes == 0 || config.tlsWriteHeadroom == 0 ||
        config.ciphertextPacingWaterMark == 0) {
        setMessage(errorOut, "TLS buffer limits must be greater than zero");
        return nullptr;
    }

    detail::UniqueSslCtx ctx(SSL_CTX_new(TLS_server_method()));
    if (!ctx) {
        setError(errorOut, "SSL_CTX_new failed");
        return nullptr;
    }

    if (SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1) {
        setError(errorOut, "SSL_CTX_set_min_proto_version(TLS1_2_VERSION) failed");
        return nullptr;
    }

    if (config.maxProtocolVersion.has_value()) {
        int maxVer = 0;
        if (!mapMaxVersion(*config.maxProtocolVersion, maxVer)) {
            setMessage(errorOut, "Unsupported TLS maxProtocolVersion");
            return nullptr;
        }
        if (SSL_CTX_set_max_proto_version(ctx.get(), maxVer) != 1) {
            setError(errorOut, "SSL_CTX_set_max_proto_version failed");
            return nullptr;
        }
    }

    // Disable compression (CRIME) and renegotiation; keep SSL_OP_IGNORE_UNEXPECTED_EOF off
    // so bare TCP EOF is distinguished from a valid close_notify alert.
    SSL_CTX_set_options(ctx.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
    SSL_CTX_clear_options(ctx.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);

    // Intentionally keep OpenSSL's default write mode (no SSL_MODE_ENABLE_PARTIAL_WRITE
    // or SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER) and system default cipher suites.

    if (SSL_CTX_use_certificate_chain_file(ctx.get(), config.certChainFile.c_str()) != 1) {
        setError(errorOut, "SSL_CTX_use_certificate_chain_file failed");
        return nullptr;
    }

    // Reject passphrase-protected private keys immediately instead of prompting /dev/tty.
    bool passphraseRequested = false;
    SSL_CTX_set_default_passwd_cb(ctx.get(), noPassphraseCallback);
    SSL_CTX_set_default_passwd_cb_userdata(ctx.get(), &passphraseRequested);

    const int keyOk = SSL_CTX_use_PrivateKey_file(
        ctx.get(), config.privateKeyFile.c_str(), SSL_FILETYPE_PEM);
    SSL_CTX_set_default_passwd_cb_userdata(ctx.get(), nullptr);
    if (keyOk != 1) {
        setError(errorOut,
                 passphraseRequested
                     ? "SSL_CTX_use_PrivateKey_file failed: encrypted private keys requiring a passphrase are not supported"
                     : "SSL_CTX_use_PrivateKey_file failed");
        return nullptr;
    }

    if (SSL_CTX_check_private_key(ctx.get()) != 1) {
        setError(errorOut, "SSL_CTX_check_private_key failed");
        return nullptr;
    }

    auto impl = std::make_shared<const Impl>(config, std::move(ctx));
    return std::shared_ptr<const TlsContext>(new TlsContext(std::move(impl)));
}

const TlsConfig& TlsContext::config() const noexcept {
    return impl_->config;
}

std::unique_ptr<Transport> TlsContext::createTransport(const TlsTransportLimits& limits) const {
    if (!impl_ || !impl_->ctx) {
        return nullptr;
    }
    if (limits.maxTlsInputBytes == 0 || limits.maxWriteBufferBytes == 0 ||
        limits.tlsWriteHeadroom == 0 || limits.ciphertextPacingWaterMark == 0) {
        return nullptr;
    }

    ERR_clear_error();
    detail::UniqueSsl ssl(SSL_new(impl_->ctx.get()));
    if (!ssl) {
        ERR_clear_error();
        return nullptr;
    }

    detail::UniqueBio rbio(BIO_new(BIO_s_mem()));
    detail::UniqueBio wbio(BIO_new(BIO_s_mem()));
    if (!rbio || !wbio) {
        ERR_clear_error();
        return nullptr;
    }

    // Temporary empty reads while TCP is open return -1 (WANT_READ).
    // Switched to 0 only after draining trailing ciphertext on real TCP EOF.
    BIO_set_mem_eof_return(rbio.get(), -1);
    BIO_set_mem_eof_return(wbio.get(), -1);

    BIO* rawRbio = rbio.release();
    BIO* rawWbio = wbio.release();
    SSL_set0_rbio(ssl.get(), rawRbio);
    SSL_set0_wbio(ssl.get(), rawWbio);
    SSL_set_accept_state(ssl.get());

    return std::make_unique<detail::TlsTransport>(
        impl_, std::move(ssl), rawRbio, rawWbio, limits);
}

} // namespace httpserver

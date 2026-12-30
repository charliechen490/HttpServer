#pragma once

#include "httpserver/transport/tls_config.h"

#include <memory>
#include <string>

namespace httpserver {

class Transport;

// Immutable, thread-safe shared TLS context frozen after creation.
// Keeps all OpenSSL types hidden behind an opaque implementation pointer.
class TlsContext {
public:
    struct Impl;

    static std::shared_ptr<const TlsContext> create(const TlsConfig& config,
                                                    std::string* errorOut = nullptr);

    ~TlsContext();

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;
    TlsContext(TlsContext&&) = delete;
    TlsContext& operator=(TlsContext&&) = delete;

    std::unique_ptr<Transport> createTransport(const TlsTransportLimits& limits = {}) const;
    const TlsConfig& config() const noexcept;

private:
    explicit TlsContext(std::shared_ptr<const Impl> impl);

    std::shared_ptr<const Impl> impl_;
};

} // namespace httpserver

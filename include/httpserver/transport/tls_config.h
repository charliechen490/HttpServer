#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace httpserver {

enum class TlsVersion : std::uint16_t {
    kTls1_2 = 0x0303,
    kTls1_3 = 0x0304,
};

struct TlsConfig {
    std::string certChainFile;
    std::string privateKeyFile;
    std::optional<TlsVersion> maxProtocolVersion;
    std::size_t maxTlsInputBytes = 256 * 1024;
    std::size_t tlsWriteHeadroom = 64 * 1024;
    std::size_t ciphertextPacingWaterMark = 64 * 1024;
};

struct TlsTransportLimits {
    std::size_t maxTlsInputBytes = 256 * 1024;
    std::size_t maxWriteBufferBytes = 4 * 1024 * 1024;
    std::size_t tlsWriteHeadroom = 64 * 1024;
    std::size_t ciphertextPacingWaterMark = 64 * 1024;
};

inline constexpr std::size_t kTlsRecordHeadroom = 16 * 1024;

} // namespace httpserver

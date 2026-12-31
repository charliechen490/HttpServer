#pragma once

#include "httpserver/http/request_context.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace httpserver {

class AsyncLogger;

inline constexpr std::size_t kMaxAllowedStaticFileBytes = 2U * 1024U * 1024U; // 2 MiB

struct StaticFileConfig {
    std::string rootDir;
    std::string paramName = "filepath";
    std::size_t maxStaticFileBytes = kMaxAllowedStaticFileBytes;
    std::size_t headerHeadroom = 8U * 1024U;
    std::size_t maxWriteBufferBytes = 4U * 1024U * 1024U;
    std::shared_ptr<AsyncLogger> logger;
};

// Descriptor-safe, in-memory static file handler intended to be mounted at
// ExecMode::kWorkerPool. Never uses sendfile(), hides directory structure with
// uniform 404 responses, guards against symlink TOCTOU via segment-by-segment
// openat(O_NOFOLLOW), and opens leaf entries with O_NONBLOCK to avoid hanging
// worker threads on FIFOs or special devices.
class StaticFileHandler {
public:
    ~StaticFileHandler();

    StaticFileHandler(const StaticFileHandler&) = delete;
    StaticFileHandler& operator=(const StaticFileHandler&) = delete;
    StaticFileHandler(StaticFileHandler&&) noexcept;
    StaticFileHandler& operator=(StaticFileHandler&&) noexcept;

    // Fails fast when limits are invalid, overflow maxWriteBufferBytes, or
    // rootDir cannot be opened as a directory.
    [[nodiscard]] static std::shared_ptr<StaticFileHandler> create(
        const StaticFileConfig& config,
        std::string* errorOut = nullptr);

    // Builds a Handler that reads the raw undecoded route parameter named
    // config.paramName (for example from GET /static/*filepath) and decodes
    // URL percent escapes once.
    // Safe to call even if the caller drops its StaticFileHandler handle.
    Handler makeHandler() const;

    // Builds a Handler serving a literal relative file path under rootDir (for
    // example "index.html" for GET /). Percent signs are part of the file name.
    Handler makeFixedFileHandler(std::string relativePath) const;

    void handleRequest(RequestContext& ctx) const;
    // Serves a literal relative file path, like makeFixedFileHandler().
    void handleFixedFile(RequestContext& ctx, std::string_view relativePath) const;

    const StaticFileConfig& config() const noexcept;

private:
    struct Impl;
    explicit StaticFileHandler(std::shared_ptr<const Impl> impl) noexcept;

    std::shared_ptr<const Impl> impl_;
};

} // namespace httpserver

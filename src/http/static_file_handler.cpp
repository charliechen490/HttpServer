#include "httpserver/http/static_file_handler.h"

#include "http/ascii_utils.h"
#include "httpserver/http/url_codec.h"
#include "httpserver/log/async_logger.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

namespace httpserver {

namespace {

std::string errnoToString(int err) {
    std::array<char, 256> buf{};
    auto rc = ::strerror_r(err, buf.data(), buf.size());
    if constexpr (std::is_pointer_v<decltype(rc)>) {
        return rc != nullptr ? std::string(rc) : ("errno " + std::to_string(err));
    } else {
        return rc == 0 ? std::string(buf.data()) : ("errno " + std::to_string(err));
    }
}

void setError(std::string* errorOut, const std::string& message) {
    if (errorOut != nullptr) {
        *errorOut = message;
    }
}

class ScopedFd {
public:
    ScopedFd() noexcept = default;
    explicit ScopedFd(int fd) noexcept : fd_(fd) {}
    ~ScopedFd() { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    ScopedFd(ScopedFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }

    void reset(int newFd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = newFd;
    }

private:
    int fd_ = -1;
};

int openRetryEintr(const char* path, int flags) noexcept {
    int fd = -1;
    do {
        fd = ::open(path, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

int openAtRetryEintr(int dirFd, const char* name, int flags) noexcept {
    int fd = -1;
    do {
        fd = ::openat(dirFd, name, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

ssize_t readRetryEintr(int fd, char* buf, std::size_t count) noexcept {
    ssize_t n = -1;
    do {
        n = ::read(fd, buf, count);
    } while (n < 0 && errno == EINTR);
    return n;
}

void writeErrorResponse(HttpResponse& resp,
                        HttpStatus status,
                        std::string body,
                        bool allowGetHead = false) {
    resp.setStatus(status);
    (void)resp.setHeader("Content-Type", "text/plain; charset=utf-8");
    if (allowGetHead) {
        (void)resp.setHeader("Allow", "GET, HEAD");
    }
    resp.setBody(std::move(body));
}

bool isUniformNotFoundErrno(int err) noexcept {
    switch (err) {
        case ENOENT:
        case ELOOP:
        case ENOTDIR:
        case ENAMETOOLONG:
        case EACCES:
        case ENXIO:
        case EOPNOTSUPP:
        case EISDIR:
            return true;
        default:
            return false;
    }
}

enum class StaticPathType { kLiteral, kWildcardUrl };

std::optional<std::string> decodeWildcardPath(std::string_view rawPath) {
    // Raw slashes delimit segments. Reject escapes that could introduce new
    // separators and decode the remaining escapes exactly once.
    for (std::size_t i = 0; i < rawPath.size(); ++i) {
        const char ch = rawPath[i];
        if (ch == '\0' || ch == '\\') {
            return std::nullopt;
        }
        if (ch == '%') {
            if (i + 2 >= rawPath.size()) {
                return std::nullopt;
            }
            const int hi = detail::hexDigitValue(rawPath[i + 1]);
            const int lo = detail::hexDigitValue(rawPath[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            const unsigned int byte = static_cast<unsigned int>((hi << 4) | lo);
            if (byte == 0U || byte == '/' || byte == '\\') {
                return std::nullopt;
            }
            i += 2;
        }
    }
    return decodePathPercent(rawPath);
}

bool splitStaticPath(std::string_view path, std::vector<std::string>& segmentsOut) {
    while (true) {
        const std::size_t slash = path.find('/');
        const std::string_view seg = path.substr(0, slash);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        if (seg.find('\0') != std::string_view::npos ||
            seg.find('\\') != std::string_view::npos) {
            return false;
        }
        segmentsOut.emplace_back(seg);
        if (slash == std::string_view::npos) {
            return true;
        }
        path.remove_prefix(slash + 1);
    }
}

std::string_view detectMimeType(std::string_view filename) noexcept {
    const std::size_t dot = filename.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= filename.size()) {
        return "application/octet-stream";
    }
    const std::string_view rawExt = filename.substr(dot + 1);
    if (rawExt.size() > 16) {
        return "application/octet-stream";
    }

    std::array<char, 16> extBuf{};
    for (std::size_t i = 0; i < rawExt.size(); ++i) {
        extBuf[i] = detail::toAsciiLowerChar(rawExt[i]);
    }
    const std::string_view ext(extBuf.data(), rawExt.size());

    struct MimeEntry {
        std::string_view ext;
        std::string_view mime;
    };
    static constexpr std::array<MimeEntry, 17> kMimeTable = {{
        {"html", "text/html; charset=utf-8"},
        {"htm", "text/html; charset=utf-8"},
        {"css", "text/css; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"},
        {"mjs", "text/javascript; charset=utf-8"},
        {"json", "application/json; charset=utf-8"},
        {"txt", "text/plain; charset=utf-8"},
        {"xml", "application/xml; charset=utf-8"},
        {"svg", "image/svg+xml"},
        {"png", "image/png"},
        {"jpg", "image/jpeg"},
        {"jpeg", "image/jpeg"},
        {"gif", "image/gif"},
        {"webp", "image/webp"},
        {"ico", "image/x-icon"},
        {"wasm", "application/wasm"},
        {"pdf", "application/pdf"},
    }};

    for (const MimeEntry& entry : kMimeTable) {
        if (entry.ext == ext) {
            return entry.mime;
        }
    }
    return "application/octet-stream";
}

void logWarn(const std::shared_ptr<AsyncLogger>& logger,
             std::string_view reason,
             std::string_view rawPath,
             std::string_view detailText = {}) {
    if (!logger) {
        return;
    }
    std::string msg = "StaticFileHandler: ";
    msg.append(reason);
    msg.append(" path=");
    msg.append(sanitizeLogField(rawPath));
    if (!detailText.empty()) {
        msg.append(" ");
        msg.append(detailText);
    }
    logger->warn(msg);
}

} // namespace

struct StaticFileHandler::Impl {
    StaticFileConfig config;
    ScopedFd rootFd;

    void serveWildcard(RequestContext& ctx) const {
        const auto rawParam = ctx.params.get(config.paramName);
        if (!rawParam.has_value()) {
            writeErrorResponse(ctx.response, HttpStatus::kBadRequest, "400 Bad Request\n");
            return;
        }
        serve(ctx, *rawParam, StaticPathType::kWildcardUrl);
    }

    void serve(RequestContext& ctx, std::string_view rawPath, StaticPathType pathType) const {
        const HttpMethod method = ctx.request.method();
        if (method != HttpMethod::kGet && method != HttpMethod::kHead) {
            writeErrorResponse(
                ctx.response, HttpStatus::kMethodNotAllowed, "405 Method Not Allowed\n", true);
            return;
        }

        std::string_view path = rawPath;
        std::optional<std::string> decodedPath;
        if (pathType == StaticPathType::kWildcardUrl) {
            decodedPath = decodeWildcardPath(rawPath);
            if (!decodedPath.has_value()) {
                writeErrorResponse(ctx.response, HttpStatus::kBadRequest, "400 Bad Request\n");
                return;
            }
            path = *decodedPath;
        }

        std::vector<std::string> segments;
        if (!splitStaticPath(path, segments)) {
            writeErrorResponse(ctx.response, HttpStatus::kBadRequest, "400 Bad Request\n");
            return;
        }

        // Traverse intermediate directories relative to rootFd without following symlinks.
        int currentDirFd = rootFd.get();
        ScopedFd ownedDirFd;
        for (std::size_t i = 0; i + 1 < segments.size(); ++i) {
            const int nextDirFd = openAtRetryEintr(
                currentDirFd, segments[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (nextDirFd < 0) {
                const int err = errno;
                if (isUniformNotFoundErrno(err)) {
                    writeErrorResponse(ctx.response, HttpStatus::kNotFound, "404 Not Found\n");
                } else {
                    logWarn(config.logger, "openat directory failed", rawPath, errnoToString(err));
                    writeErrorResponse(ctx.response,
                                       HttpStatus::kInternalServerError,
                                       "500 Internal Server Error\n");
                }
                return;
            }
            ownedDirFd.reset(nextDirFd);
            currentDirFd = ownedDirFd.get();
        }

        // Open leaf with O_NOFOLLOW | O_NONBLOCK so symlinks fail with ELOOP and
        // FIFOs/devices never block the worker thread.
        const std::string& leafName = segments.back();
        const ScopedFd fileFd(openAtRetryEintr(
            currentDirFd, leafName.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
        if (!fileFd.valid()) {
            const int err = errno;
            if (isUniformNotFoundErrno(err)) {
                writeErrorResponse(ctx.response, HttpStatus::kNotFound, "404 Not Found\n");
            } else {
                logWarn(config.logger, "openat file failed", rawPath, errnoToString(err));
                writeErrorResponse(ctx.response,
                                   HttpStatus::kInternalServerError,
                                   "500 Internal Server Error\n");
            }
            return;
        }

        struct stat st{};
        if (::fstat(fileFd.get(), &st) < 0) {
            const int err = errno;
            logWarn(config.logger, "fstat failed", rawPath, errnoToString(err));
            writeErrorResponse(
                ctx.response, HttpStatus::kInternalServerError, "500 Internal Server Error\n");
            return;
        }

        if (!S_ISREG(st.st_mode)) {
            writeErrorResponse(ctx.response, HttpStatus::kNotFound, "404 Not Found\n");
            return;
        }

        if (st.st_size < 0 ||
            static_cast<std::uint64_t>(st.st_size) > config.maxStaticFileBytes) {
            logWarn(config.logger,
                    "file exceeds maxStaticFileBytes",
                    rawPath,
                    "size=" + std::to_string(st.st_size) +
                        " limit=" + std::to_string(config.maxStaticFileBytes));
            writeErrorResponse(
                ctx.response, HttpStatus::kInternalServerError, "500 Internal Server Error\n");
            return;
        }

        const std::size_t statSize = static_cast<std::size_t>(st.st_size);
        const std::string_view mimeType = detectMimeType(leafName);

        if (method == HttpMethod::kHead) {
            ctx.response.setStatus(HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", mimeType);
            (void)ctx.response.setHeader("Content-Length", std::to_string(statSize));
            ctx.response.setBody(std::string{});
            return;
        }

        // Bounded read from the exact same file descriptor (guards against mid-read growth).
        std::string body;
        body.reserve(statSize);
        std::array<char, 16384> chunk{};
        while (true) {
            const std::size_t remainingAllowed = config.maxStaticFileBytes - body.size();
            const std::size_t toRead = std::min(chunk.size(), remainingAllowed + 1U);
            const ssize_t n = readRetryEintr(fileFd.get(), chunk.data(), toRead);
            if (n == 0) {
                break;
            }
            if (n < 0) {
                const int err = errno;
                logWarn(config.logger, "read failed", rawPath, errnoToString(err));
                writeErrorResponse(
                    ctx.response, HttpStatus::kInternalServerError, "500 Internal Server Error\n");
                return;
            }
            if (static_cast<std::size_t>(n) > remainingAllowed) {
                logWarn(config.logger,
                        "file grew beyond maxStaticFileBytes during read",
                        rawPath,
                        "limit=" + std::to_string(config.maxStaticFileBytes));
                writeErrorResponse(
                    ctx.response, HttpStatus::kInternalServerError, "500 Internal Server Error\n");
                return;
            }
            body.append(chunk.data(), static_cast<std::size_t>(n));
        }

        ctx.response.setStatus(HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", mimeType);
        (void)ctx.response.setHeader("Content-Length", std::to_string(body.size()));
        ctx.response.setBody(std::move(body));
    }
};

StaticFileHandler::StaticFileHandler(std::shared_ptr<const Impl> impl) noexcept
    : impl_(std::move(impl)) {}

StaticFileHandler::~StaticFileHandler() = default;
StaticFileHandler::StaticFileHandler(StaticFileHandler&&) noexcept = default;
StaticFileHandler& StaticFileHandler::operator=(StaticFileHandler&&) noexcept = default;

std::shared_ptr<StaticFileHandler> StaticFileHandler::create(const StaticFileConfig& config,
                                                             std::string* errorOut) {
    if (config.rootDir.empty()) {
        setError(errorOut, "StaticFileConfig.rootDir must not be empty");
        return nullptr;
    }
    if (config.rootDir.find('\0') != std::string::npos) {
        setError(errorOut, "StaticFileConfig.rootDir must not contain NUL bytes");
        return nullptr;
    }
    if (config.paramName.empty()) {
        setError(errorOut, "StaticFileConfig.paramName must not be empty");
        return nullptr;
    }
    if (config.maxStaticFileBytes == 0 || config.maxStaticFileBytes > kMaxAllowedStaticFileBytes) {
        setError(errorOut, "StaticFileConfig.maxStaticFileBytes must be in (0, 2 MiB]");
        return nullptr;
    }
    if (config.headerHeadroom > config.maxWriteBufferBytes ||
        config.maxStaticFileBytes > config.maxWriteBufferBytes - config.headerHeadroom) {
        setError(errorOut,
                 "StaticFileConfig.maxStaticFileBytes + headerHeadroom exceeds "
                 "maxWriteBufferBytes");
        return nullptr;
    }

    const int rawFd = openRetryEintr(config.rootDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (rawFd < 0) {
        setError(errorOut,
                 "failed to open static root directory '" + config.rootDir +
                     "': " + errnoToString(errno));
        return nullptr;
    }

    auto impl = std::make_shared<Impl>();
    impl->config = config;
    impl->rootFd.reset(rawFd);
    return std::shared_ptr<StaticFileHandler>(new StaticFileHandler(std::move(impl)));
}

Handler StaticFileHandler::makeHandler() const {
    const std::shared_ptr<const Impl> impl = impl_;
    return [impl](RequestContext& ctx) {
        impl->serveWildcard(ctx);
    };
}

Handler StaticFileHandler::makeFixedFileHandler(std::string relativePath) const {
    const std::shared_ptr<const Impl> impl = impl_;
    return [impl, path = std::move(relativePath)](RequestContext& ctx) {
        impl->serve(ctx, path, StaticPathType::kLiteral);
    };
}

void StaticFileHandler::handleRequest(RequestContext& ctx) const {
    impl_->serveWildcard(ctx);
}

void StaticFileHandler::handleFixedFile(RequestContext& ctx,
                                        std::string_view relativePath) const {
    impl_->serve(ctx, relativePath, StaticPathType::kLiteral);
}

const StaticFileConfig& StaticFileHandler::config() const noexcept {
    return impl_->config;
}

} // namespace httpserver

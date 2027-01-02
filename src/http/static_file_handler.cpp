#include "httpserver/http/static_file_handler.h"

#include "common/error_utils.h"
#include "http/ascii_utils.h"
#include "http/static_file_internal.h"
#include "http/url_codec_internal.h"
#include "httpserver/log/async_logger.h"
#include "net/unique_fd.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace httpserver {

namespace {

using detail::errnoToString;
using detail::setError;
using detail::UniqueFd;

int openRetryEintr(const char* path, int flags) noexcept {
    int fd = -1;
    do {
        fd = ::open(path, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

std::atomic<detail::StaticFileOpenAtHook> gOpenAtHook{nullptr};
std::atomic<detail::StaticFileReadHook> gReadHook{nullptr};

int openAtRetryEintr(int dirFd, const char* name, int flags) noexcept {
    const auto hook = gOpenAtHook.load(std::memory_order_acquire);
    int fd = -1;
    do {
        fd = hook != nullptr ? hook(dirFd, name, flags) : ::openat(dirFd, name, flags);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

ssize_t readRetryEintr(int fd, char* buf, std::size_t count) noexcept {
    const auto hook = gReadHook.load(std::memory_order_acquire);
    ssize_t n = -1;
    do {
        n = hook != nullptr ? hook(fd, buf, count) : ::read(fd, buf, count);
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
        case EPERM:
        case ENXIO:
        case EOPNOTSUPP:
        case EISDIR:
            return true;
        default:
            return false;
    }
}

enum class StaticPathType { kLiteral, kWildcardUrl };

bool splitStaticPath(std::string_view path,
                     StaticPathType pathType,
                     std::vector<std::string>& segmentsOut) {
    while (true) {
        // Split the raw path first so a decoded slash can never become a separator.
        const std::size_t slash = path.find('/');
        std::string_view segment = path.substr(0, slash);
        std::optional<std::string> decoded;
        if (pathType == StaticPathType::kWildcardUrl) {
            decoded = detail::decodePathSegment(segment);
            if (!decoded) {
                return false;
            }
            segment = *decoded;
        }
        if (segment.empty() || segment == "." || segment == ".." ||
            segment.find('\\') != std::string_view::npos ||
            segment.find('\0') != std::string_view::npos) {
            return false;
        }
        if (decoded) {
            segmentsOut.push_back(std::move(*decoded));
        } else {
            segmentsOut.emplace_back(segment);
        }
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

std::string_view formatWeakEtag(const struct stat& st,
                                std::size_t fileSize,
                                std::array<char, 64>& buf) noexcept {
    char* cur = buf.data();
    char* const end = buf.data() + buf.size();
    *cur++ = 'W';
    *cur++ = '/';
    *cur++ = '"';

    const auto sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
    const auto secRes = std::to_chars(cur, end, sec);
    cur = secRes.ptr;
    *cur++ = '.';

    std::uint64_t nsec = 0;
    if (st.st_mtim.tv_nsec > 0) {
        nsec = static_cast<std::uint64_t>(st.st_mtim.tv_nsec);
        if (nsec > 999999999ULL) {
            nsec = 999999999ULL;
        }
    }
    std::array<char, 9> nsecDigits{};
    for (std::size_t i = 9; i > 0; --i) {
        nsecDigits[i - 1] = static_cast<char>('0' + (nsec % 10ULL));
        nsec /= 10ULL;
    }
    std::copy(nsecDigits.begin(), nsecDigits.end(), cur);
    cur += nsecDigits.size();

    *cur++ = '-';
    const auto sizeRes = std::to_chars(cur, end, static_cast<std::uint64_t>(fileSize));
    cur = sizeRes.ptr;
    *cur++ = '"';

    return std::string_view(buf.data(), static_cast<std::size_t>(cur - buf.data()));
}

bool ifNoneMatchHeaderMatches(std::string_view value,
                              std::string_view currentOpaqueTag) noexcept {
    std::size_t pos = 0;
    const std::size_t len = value.size();
    while (pos < len) {
        while (pos < len && (detail::isOws(value[pos]) || value[pos] == ',')) {
            ++pos;
        }
        if (pos >= len) {
            break;
        }

        if (value[pos] == '*') {
            ++pos;
            while (pos < len && detail::isOws(value[pos])) {
                ++pos;
            }
            if (pos >= len || value[pos] == ',') {
                return true;
            }
            while (pos < len && value[pos] != ',') {
                ++pos;
            }
            continue;
        }

        // RFC 9110 Section 8.8.3: weak prefix is strictly case-sensitive "W/".
        if (pos + 1 < len && value[pos] == 'W' && value[pos + 1] == '/') {
            pos += 2;
        }

        if (pos >= len || value[pos] != '"') {
            while (pos < len && value[pos] != ',') {
                ++pos;
            }
            continue;
        }

        const std::size_t closeQuote = value.find('"', pos + 1);
        if (closeQuote == std::string_view::npos) {
            break;
        }

        const std::string_view opaqueTag = value.substr(pos, closeQuote - pos + 1);
        pos = closeQuote + 1;
        while (pos < len && detail::isOws(value[pos])) {
            ++pos;
        }

        if (pos >= len || value[pos] == ',') {
            if (opaqueTag == currentOpaqueTag) {
                return true;
            }
            if (pos < len) {
                ++pos;
            }
        } else {
            while (pos < len && value[pos] != ',') {
                ++pos;
            }
        }
    }
    return false;
}

bool matchesIfNoneMatch(const HeaderMap& headers, std::string_view currentWeakEtag) {
    if (!headers.has("if-none-match")) {
        return false;
    }
    const std::string_view currentOpaque = currentWeakEtag.substr(2);
    const auto values = headers.getAll("if-none-match");
    for (const std::string_view val : values) {
        if (ifNoneMatchHeaderMatches(val, currentOpaque)) {
            return true;
        }
    }
    return false;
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
    UniqueFd rootFd;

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

        std::vector<std::string> segments;
        if (!splitStaticPath(rawPath, pathType, segments)) {
            writeErrorResponse(ctx.response, HttpStatus::kBadRequest, "400 Bad Request\n");
            return;
        }

        // Traverse intermediate directories relative to rootFd without following symlinks.
        int currentDirFd = rootFd.get();
        UniqueFd ownedDirFd;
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
        const UniqueFd fileFd(openAtRetryEintr(
            currentDirFd, leafName.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
        if (!fileFd) {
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
        std::array<char, 64> etagBuf{};
        const std::string_view etag = formatWeakEtag(st, statSize, etagBuf);

        if (matchesIfNoneMatch(ctx.request.headers(), etag)) {
            ctx.response.setStatus(HttpStatus::kNotModified);
            (void)ctx.response.setHeader("ETag", etag);
            ctx.response.setBody(std::string{});
            return;
        }

        if (method == HttpMethod::kHead) {
            ctx.response.setStatus(HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", mimeType);
            (void)ctx.response.setHeader("Content-Length", std::to_string(statSize));
            (void)ctx.response.setHeader("ETag", etag);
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
        (void)ctx.response.setHeader("ETag", etag);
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

    UniqueFd rootFd(openRetryEintr(config.rootDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!rootFd) {
        const int err = errno;
        setError(errorOut,
                 "failed to open static root directory '" + config.rootDir +
                     "': " + errnoToString(err));
        return nullptr;
    }

    auto impl = std::make_shared<Impl>();
    impl->config = config;
    impl->rootFd = std::move(rootFd);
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

namespace detail {

StaticFileOpenAtHook exchangeStaticFileOpenAtHookForTest(StaticFileOpenAtHook hook) noexcept {
    return gOpenAtHook.exchange(hook, std::memory_order_acq_rel);
}

StaticFileReadHook exchangeStaticFileReadHookForTest(StaticFileReadHook hook) noexcept {
    return gReadHook.exchange(hook, std::memory_order_acq_rel);
}

} // namespace detail

} // namespace httpserver

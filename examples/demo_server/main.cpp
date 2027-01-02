#include "httpserver/build_info.h"
#include "httpserver/http/static_file_handler.h"
#include "httpserver/log/async_logger.h"
#include "httpserver/metrics/metrics_handler.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/middleware/cors_middleware.h"
#include "httpserver/net/server.h"
#include "httpserver/net/signal_bridge.h"
#include "httpserver/net/types.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/session/session_middleware.h"
#include "httpserver/transport/tls_config.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>

namespace {

using json = nlohmann::json;

inline constexpr std::int64_t kDefaultSlowMs = 50;
inline constexpr std::int64_t kMaxSlowMs = 5000;
inline constexpr std::string_view kJsonContentType = "application/json; charset=utf-8";
inline constexpr std::string_view kTextContentType = "text/plain; charset=utf-8";

std::atomic<int> gSignalWriteFd{-1};

void demoSignalHandler(int signum) noexcept {
    const int fd = gSignalWriteFd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        httpserver::SignalBridge::writeSignalByte(fd, signum);
    }
}

struct CliOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;
    std::size_t ioThreads = 0;
    std::size_t workerThreads = 0;
    std::optional<std::size_t> maxConnections;
    httpserver::ExecMode slowMode = httpserver::ExecMode::kIoLoop;
    std::string tlsCert;
    std::string tlsKey;
    httpserver::TlsVersion tlsMaxVersion = httpserver::TlsVersion::kTls1_3;
    std::string staticRoot;
    bool accessLog = false;
    httpserver::LogLevel logLevel = httpserver::LogLevel::kInfo;
    bool showVersion = false;
    bool showHelp = false;
};

void printUsage(std::ostream& out, const char* prog) {
    out << "Usage: " << prog << " [options]\n"
        << "\n"
        << "Options:\n"
        << "  --host=ADDR                 Bind address (default: 127.0.0.1)\n"
        << "  --port=PORT                 Bind port, 0 for ephemeral (default: 8080)\n"
        << "  --io-threads=N              Number of Sub Loops, 0 for single-loop (default: 0)\n"
        << "  --worker-threads=N          Worker pool thread count (default: 0)\n"
        << "  --max-connections=N         Max concurrent connections (default: 10000, auto-clamped\n"
        << "                              to RLIMIT_NOFILE - reservedFds when omitted)\n"
        << "  --slow-mode=io|worker       Execution mode for GET /api/slow (default: io)\n"
        << "  --tls-cert=PATH             TLS certificate chain PEM path (requires --tls-key)\n"
        << "  --tls-key=PATH              TLS private key PEM path (requires --tls-cert)\n"
        << "  --tls-max-version=1.2|1.3   Max TLS version when TLS is enabled (default: 1.3)\n"
        << "  --static-root=DIR           Static files root (requires --worker-threads > 0)\n"
        << "  --access-log=on|off         Enable AccessLogMiddleware (default: off)\n"
        << "  --log-level=LEVEL           debug|info|warn|error|off (default: info)\n"
        << "  --version                   Print build info and exit\n"
        << "  --help, -h                  Show this help message and exit\n";
}

template <typename UInt>
bool parseUnsigned(std::string_view text, UInt& out) noexcept {
    if (text.empty()) {
        return false;
    }
    UInt value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = value;
    return true;
}

bool parseInt64(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::int64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = value;
    return true;
}

bool consumeFlagValue(int argc,
                      char* argv[],
                      int& index,
                      std::string_view flag,
                      std::string_view& outValue,
                      bool& matched,
                      std::string& errorOut) {
    const std::string_view arg(argv[index]);
    if (arg == flag) {
        matched = true;
        if (index + 1 >= argc) {
            errorOut = "missing value for " + std::string(flag);
            return false;
        }
        outValue = std::string_view(argv[++index]);
        return true;
    }
    if (arg.size() > flag.size() && arg.substr(0, flag.size()) == flag &&
        arg[flag.size()] == '=') {
        matched = true;
        outValue = arg.substr(flag.size() + 1);
        return true;
    }
    matched = false;
    return true;
}

bool parseCli(int argc, char* argv[], CliOptions& opts, std::string& errorOut) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--version") {
            opts.showVersion = true;
            continue;
        }
        if (arg == "--help" || arg == "-h") {
            opts.showHelp = true;
            continue;
        }

        bool matched = false;
        std::string_view value;

        if (!consumeFlagValue(argc, argv, i, "--host", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (value.empty()) {
                errorOut = "--host must not be empty";
                return false;
            }
            opts.host = std::string(value);
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--port", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            std::uint64_t p = 0;
            if (!parseUnsigned(value, p) || p > std::numeric_limits<std::uint16_t>::max()) {
                errorOut = "invalid --port value '" + std::string(value) + "' (expected 0..65535)";
                return false;
            }
            opts.port = static_cast<std::uint16_t>(p);
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--io-threads", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (!parseUnsigned(value, opts.ioThreads)) {
                errorOut = "invalid --io-threads value '" + std::string(value) + "'";
                return false;
            }
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--worker-threads", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (!parseUnsigned(value, opts.workerThreads)) {
                errorOut = "invalid --worker-threads value '" + std::string(value) + "'";
                return false;
            }
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--max-connections", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            std::size_t mc = 0;
            if (!parseUnsigned(value, mc) || mc == 0) {
                errorOut = "invalid --max-connections value '" + std::string(value) +
                           "' (expected positive integer)";
                return false;
            }
            opts.maxConnections = mc;
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--slow-mode", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (value == "io") {
                opts.slowMode = httpserver::ExecMode::kIoLoop;
            } else if (value == "worker") {
                opts.slowMode = httpserver::ExecMode::kWorkerPool;
            } else {
                errorOut = "invalid --slow-mode value '" + std::string(value) +
                           "' (expected io|worker)";
                return false;
            }
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--tls-cert", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            opts.tlsCert = std::string(value);
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--tls-key", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            opts.tlsKey = std::string(value);
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--tls-max-version", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (value == "1.2") {
                opts.tlsMaxVersion = httpserver::TlsVersion::kTls1_2;
            } else if (value == "1.3") {
                opts.tlsMaxVersion = httpserver::TlsVersion::kTls1_3;
            } else {
                errorOut = "invalid --tls-max-version value '" + std::string(value) +
                           "' (expected 1.2|1.3)";
                return false;
            }
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--static-root", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            opts.staticRoot = std::string(value);
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--access-log", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            if (value == "on") {
                opts.accessLog = true;
            } else if (value == "off") {
                opts.accessLog = false;
            } else {
                errorOut = "invalid --access-log value '" + std::string(value) +
                           "' (expected on|off)";
                return false;
            }
            continue;
        }

        if (!consumeFlagValue(argc, argv, i, "--log-level", value, matched, errorOut)) {
            return false;
        }
        if (matched) {
            const auto parsed = httpserver::parseLogLevel(value);
            if (!parsed.has_value()) {
                errorOut = "invalid --log-level value '" + std::string(value) +
                           "' (expected debug|info|warn|error|off)";
                return false;
            }
            opts.logLevel = *parsed;
            continue;
        }

        errorOut = "unknown argument '" + std::string(arg) + "'";
        return false;
    }

    if (opts.showVersion || opts.showHelp) {
        return true;
    }
    if (opts.tlsCert.empty() != opts.tlsKey.empty()) {
        errorOut = "--tls-cert and --tls-key must be provided together";
        return false;
    }
    if (opts.slowMode == httpserver::ExecMode::kWorkerPool && opts.workerThreads == 0) {
        errorOut = "--slow-mode=worker requires --worker-threads > 0";
        return false;
    }
    if (!opts.staticRoot.empty() && opts.workerThreads == 0) {
        errorOut = "--static-root requires --worker-threads > 0";
        return false;
    }
    return true;
}

// Strict UTF-8 validation (rejects overlongs, surrogates and code points > U+10FFFF) so
// json::dump() never throws on decoded request input.
bool isValidUtf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t len = 0;
        unsigned char lo = 0x80;
        unsigned char hi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
            if (c == 0xE0) {
                lo = 0xA0;
            } else if (c == 0xED) {
                hi = 0x9F;
            }
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
            if (c == 0xF0) {
                lo = 0x90;
            } else if (c == 0xF4) {
                hi = 0x8F;
            }
        } else {
            return false;
        }
        if (s.size() - i < len) {
            return false;
        }
        const auto c1 = static_cast<unsigned char>(s[i + 1]);
        if (c1 < lo || c1 > hi) {
            return false;
        }
        for (std::size_t k = 2; k < len; ++k) {
            const auto ck = static_cast<unsigned char>(s[i + k]);
            if (ck < 0x80 || ck > 0xBF) {
                return false;
            }
        }
        i += len;
    }
    return true;
}

void writeJson(httpserver::HttpResponse& resp, httpserver::HttpStatus status, const json& body) {
    resp.setStatus(status);
    (void)resp.setHeader("Content-Type", kJsonContentType);
    resp.setBody(body.dump());
}

void writeText(httpserver::HttpResponse& resp,
               httpserver::HttpStatus status,
               std::string_view body) {
    resp.setStatus(status);
    (void)resp.setHeader("Content-Type", kTextContentType);
    resp.setBody(std::string(body));
}

bool installSignalHandlers(const httpserver::SignalBridge& bridge,
                           struct sigaction& prevInt,
                           struct sigaction& prevTerm) noexcept {
    gSignalWriteFd.store(bridge.writeFd(), std::memory_order_release);
    struct sigaction sa{};
    sa.sa_handler = demoSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, &prevInt) != 0) {
        gSignalWriteFd.store(-1, std::memory_order_release);
        return false;
    }
    if (sigaction(SIGTERM, &sa, &prevTerm) != 0) {
        (void)sigaction(SIGINT, &prevInt, nullptr);
        gSignalWriteFd.store(-1, std::memory_order_release);
        return false;
    }
    return true;
}

void restoreSignalHandlers(const struct sigaction& prevInt,
                           const struct sigaction& prevTerm) noexcept {
    (void)sigaction(SIGINT, &prevInt, nullptr);
    (void)sigaction(SIGTERM, &prevTerm, nullptr);
    gSignalWriteFd.store(-1, std::memory_order_release);
}

void runSlowCpuSlice(std::chrono::steady_clock::time_point deadline,
                     const httpserver::RequestContext& ctx) {
    volatile std::uint64_t acc = 0x9E3779B97F4A7C15ULL;
    while (std::chrono::steady_clock::now() < deadline) {
        if (ctx.isCancelled()) {
            return;
        }
        for (int i = 0; i < 4096; ++i) {
            std::uint64_t x = acc;
            x ^= (x << 13);
            x ^= (x >> 7);
            x ^= (x << 17);
            acc = x;
        }
    }
}

void runSlowSleepSlice(std::chrono::steady_clock::time_point deadline,
                       const httpserver::RequestContext& ctx) {
    constexpr auto kChunk = std::chrono::milliseconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ctx.isCancelled()) {
            return;
        }
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::steady_clock::duration::zero()) {
            break;
        }
        std::this_thread::sleep_for(remaining < kChunk ? remaining : kChunk);
    }
}

bool registerRoutes(httpserver::Server& server,
                    const CliOptions& opts,
                    const std::shared_ptr<httpserver::AsyncLogger>& logger,
                    std::string& errorOut) {
    // 1. Pure in-memory benchmark fast path (zero JSON, zero Session allocation).
    if (!server.Get(
            "/ping",
            [](httpserver::RequestContext& ctx) {
                writeText(ctx.response, httpserver::HttpStatus::kOk, "pong");
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    // 2. Route param (single-decoded :id), Query params, and JSON echo.
    if (!server.Get(
            "/api/items/:id",
            [](httpserver::RequestContext& ctx) {
                const auto id = ctx.params.get("id");
                if (!id.has_value()) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kBadRequest,
                              json{{"error", "missing id"}});
                    return;
                }
                const auto& queryParams = ctx.request.queryParams();
                bool utf8Ok = isValidUtf8(*id);
                for (const auto& [k, v] : queryParams) {
                    utf8Ok = utf8Ok && isValidUtf8(k) && isValidUtf8(v);
                }
                if (!utf8Ok) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kBadRequest,
                              json{{"error", "invalid utf-8"}});
                    return;
                }
                json queryObj = json::object();
                for (const auto& [k, v] : queryParams) {
                    auto it = queryObj.find(k);
                    if (it == queryObj.end()) {
                        queryObj[k] = v;
                    } else if (it->is_array()) {
                        it->push_back(v);
                    } else {
                        json arr = json::array();
                        arr.push_back(*it);
                        arr.push_back(v);
                        *it = std::move(arr);
                    }
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"id", std::string(*id)}, {"query", std::move(queryObj)}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    if (!server.Post(
            "/api/echo",
            [](httpserver::RequestContext& ctx) {
                json parsed = json::parse(ctx.request.body(), nullptr, false);
                if (parsed.is_discarded()) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kBadRequest,
                              json{{"error", "invalid json"}});
                    return;
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"method", std::string(httpserver::httpMethodToString(
                                              ctx.request.method()))},
                               {"path", std::string(ctx.request.rawPath())},
                               {"echo", std::move(parsed)}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    // 3. Session + CORS lifecycle endpoints.
    if (!server.Post(
            "/api/session/login",
            [](httpserver::RequestContext& ctx) {
                constexpr std::size_t kMaxDemoUsernameBytes = 64;
                std::string username = "demo";
                const std::string role = "user";
                if (!ctx.request.body().empty()) {
                    json body = json::parse(ctx.request.body(), nullptr, false);
                    if (body.is_discarded() || !body.is_object()) {
                        writeJson(ctx.response,
                                  httpserver::HttpStatus::kBadRequest,
                                  json{{"error", "expected json object"}});
                        return;
                    }
                    if (body.contains("role")) {
                        writeJson(ctx.response,
                                  httpserver::HttpStatus::kBadRequest,
                                  json{{"error", "role cannot be set by client"}});
                        return;
                    }
                    if (const auto it = body.find("username"); it != body.end()) {
                        if (!it->is_string()) {
                            writeJson(ctx.response,
                                      httpserver::HttpStatus::kBadRequest,
                                      json{{"error", "username must be a string"}});
                            return;
                        }
                        username = it->get<std::string>();
                        if (username.empty() || username.size() > kMaxDemoUsernameBytes) {
                            writeJson(ctx.response,
                                      httpserver::HttpStatus::kBadRequest,
                                      json{{"error", "username must be 1..64 bytes"}});
                            return;
                        }
                    }
                }
                if (ctx.session()) {
                    (void)ctx.destroySession();
                }
                auto session = ctx.createSession();
                if (!session) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kServiceUnavailable,
                              json{{"error", "session limit reached"}});
                    return;
                }
                if (!session->set("username", username) || !session->set("role", role)) {
                    (void)ctx.destroySession();
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kInternalServerError,
                              json{{"error", "failed to store session data"}});
                    return;
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"authenticated", true},
                               {"username", username},
                               {"role", role},
                               {"session_id", session->id()}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    if (!server.Get(
            "/api/session/me",
            [](httpserver::RequestContext& ctx) {
                auto session = ctx.session();
                if (!session) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kUnauthorized,
                              json{{"authenticated", false}, {"error", "unauthorized"}});
                    return;
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"authenticated", true},
                               {"username", session->get("username").value_or("")},
                               {"role", session->get("role").value_or("")},
                               {"session_id", session->id()}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    if (!server.Post(
            "/api/session/rotate",
            [](httpserver::RequestContext& ctx) {
                auto session = ctx.session();
                if (!session) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kUnauthorized,
                              json{{"authenticated", false}, {"error", "unauthorized"}});
                    return;
                }
                auto rotated = ctx.regenerateSession();
                if (!rotated) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kServiceUnavailable,
                              json{{"error", "unable to rotate session"}});
                    return;
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"authenticated", true},
                               {"rotated", true},
                               {"username", rotated->get("username").value_or("")},
                               {"role", rotated->get("role").value_or("")},
                               {"session_id", rotated->id()}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    if (!server.Post(
            "/api/session/logout",
            [](httpserver::RequestContext& ctx) {
                if (ctx.session()) {
                    (void)ctx.destroySession();
                } else {
                    ctx.clearSession();
                }
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"authenticated", false}, {"logged_out", true}});
            },
            httpserver::ExecMode::kIoLoop,
            &errorOut)) {
        return false;
    }

    // 4. Static files on WorkerPool when --static-root is configured.
    if (!opts.staticRoot.empty()) {
        httpserver::StaticFileConfig staticCfg;
        staticCfg.rootDir = opts.staticRoot;
        staticCfg.paramName = "filepath";
        staticCfg.logger = logger;

        auto staticHandler = httpserver::StaticFileHandler::create(staticCfg, &errorOut);
        if (!staticHandler) {
            return false;
        }
        if (!server.Get("/",
                        staticHandler->makeFixedFileHandler("index.html"),
                        httpserver::ExecMode::kWorkerPool,
                        &errorOut)) {
            return false;
        }
        if (!server.Get("/static/*filepath",
                        staticHandler->makeHandler(),
                        httpserver::ExecMode::kWorkerPool,
                        &errorOut)) {
            return false;
        }
    }

    // 5. Bounded slow endpoint honoring --slow-mode=io|worker and cooperative cancellation.
    const std::string slowModeName =
        (opts.slowMode == httpserver::ExecMode::kWorkerPool) ? "worker" : "io";
    if (!server.Get(
            "/api/slow",
            [slowModeName](httpserver::RequestContext& ctx) {
                std::int64_t ms = kDefaultSlowMs;
                if (const auto msParam = ctx.request.queryParam("ms"); msParam.has_value()) {
                    if (!parseInt64(*msParam, ms) || ms < 0 || ms > kMaxSlowMs) {
                        writeJson(ctx.response,
                                  httpserver::HttpStatus::kBadRequest,
                                  json{{"error", "invalid ms query param (expected 0..5000)"}});
                        return;
                    }
                }

                std::string_view kind = "sleep";
                if (const auto kindParam = ctx.request.queryParam("kind"); kindParam.has_value()) {
                    kind = *kindParam;
                }
                if (kind != "sleep" && kind != "cpu") {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kBadRequest,
                              json{{"error", "invalid kind query param (expected sleep|cpu)"}});
                    return;
                }

                const auto start = std::chrono::steady_clock::now();
                const auto deadline = start + std::chrono::milliseconds(ms);
                if (kind == "cpu") {
                    runSlowCpuSlice(deadline, ctx);
                } else {
                    runSlowSleepSlice(deadline, ctx);
                }

                if (ctx.isCancelled()) {
                    writeJson(ctx.response,
                              httpserver::HttpStatus::kServiceUnavailable,
                              json{{"cancelled", true}});
                    return;
                }

                const auto elapsedMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
                writeJson(ctx.response,
                          httpserver::HttpStatus::kOk,
                          json{{"mode", slowModeName},
                               {"kind", std::string(kind)},
                               {"requested_ms", ms},
                               {"elapsed_ms", elapsedMs}});
            },
            opts.slowMode,
            &errorOut)) {
        return false;
    }

    // 6. Zero-JSON Prometheus text metrics endpoint.
    if (!server.Get("/metrics",
                    httpserver::MetricsHandler(server),
                    httpserver::ExecMode::kIoLoop,
                    &errorOut)) {
        return false;
    }

    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    CliOptions opts;
    std::string error;
    if (!parseCli(argc, argv, opts, error)) {
        std::cerr << "Error: " << error << '\n';
        printUsage(std::cerr, argv[0]);
        return 2;
    }
    if (opts.showVersion) {
        std::cout << httpserver::formatBuildInfo() << '\n';
        return 0;
    }
    if (opts.showHelp) {
        printUsage(std::cout, argv[0]);
        return 0;
    }

    // Outermost RAII logger: started before Server and stopped after Server joins.
    httpserver::AsyncLoggerConfig logCfg;
    logCfg.minLevel = opts.logLevel;
    auto logger = std::make_shared<httpserver::AsyncLogger>(logCfg);
    if (!logger->start(&error)) {
        std::cerr << "Error: failed to start AsyncLogger: " << error << '\n';
        return 1;
    }

    struct LoggerGuard {
        std::shared_ptr<httpserver::AsyncLogger> logger;
        ~LoggerGuard() {
            if (logger) {
                logger->stop();
            }
        }
    } loggerGuard{logger};

    const bool tlsEnabled = !opts.tlsCert.empty();

    httpserver::SessionConfig sessionCfg;
    sessionCfg.cookie.name = "SID";
    sessionCfg.cookie.path = "/";
    sessionCfg.cookie.httpOnly = true;
    sessionCfg.cookie.sameSite = httpserver::CookieSameSite::kLax;
    // Automatically align Cookie Secure flag with TLS enablement.
    sessionCfg.cookie.secure = tlsEnabled;

    if (!httpserver::SessionManager::validateConfig(sessionCfg, &error)) {
        std::cerr << "Error: invalid session config: " << error << '\n';
        return 2;
    }
    auto sessionManager = std::make_shared<httpserver::SessionManager>(sessionCfg);

    httpserver::ServerConfig serverCfg;
    serverCfg.host = opts.host;
    serverCfg.port = opts.port;
    serverCfg.ioThreads = opts.ioThreads;
    serverCfg.workerThreads = opts.workerThreads;
    if (opts.maxConnections.has_value()) {
        serverCfg.maxConnections = *opts.maxConnections;
    } else {
        struct rlimit rl{};
        if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
            const std::size_t softLimit = static_cast<std::size_t>(rl.rlim_cur);
            if (softLimit > serverCfg.reservedFds) {
                const std::size_t maxAllowed = softLimit - serverCfg.reservedFds;
                if (serverCfg.maxConnections > maxAllowed) {
                    const std::string warnMsg =
                        "Warning: RLIMIT_NOFILE soft limit (" + std::to_string(softLimit) +
                        ") is below default maxConnections (" +
                        std::to_string(serverCfg.maxConnections) + ") + reservedFds (" +
                        std::to_string(serverCfg.reservedFds) + "); clamping maxConnections to " +
                        std::to_string(maxAllowed) +
                        ". Raise `ulimit -n` for high concurrency or pass --max-connections explicitly.";
                    std::cerr << warnMsg << '\n';
                    logger->warn(warnMsg);
                    serverCfg.maxConnections = maxAllowed;
                }
            }
        }
    }
    serverCfg.logger = logger;
    serverCfg.sessionManager = sessionManager;

    if (tlsEnabled) {
        httpserver::TlsConfig tlsCfg;
        tlsCfg.certChainFile = opts.tlsCert;
        tlsCfg.privateKeyFile = opts.tlsKey;
        tlsCfg.maxProtocolVersion = opts.tlsMaxVersion;
        serverCfg.tls = std::move(tlsCfg);
    }

    httpserver::SignalBridge signalBridge;
    if (!signalBridge.init()) {
        std::cerr << "Error: failed to initialize SignalBridge\n";
        return 1;
    }

    struct sigaction prevInt{};
    struct sigaction prevTerm{};
    if (!installSignalHandlers(signalBridge, prevInt, prevTerm)) {
        std::cerr << "Error: failed to install signal handlers\n";
        signalBridge.close();
        return 1;
    }

    int exitCode = 0;
    {
        httpserver::Server server(serverCfg);

        if (opts.accessLog) {
            if (!server.use(std::make_shared<httpserver::AccessLogMiddleware>(
                    logger, httpserver::LogLevel::kInfo))) {
                std::cerr << "Error: failed to register AccessLogMiddleware\n";
                exitCode = 1;
            }
        }

        if (exitCode == 0) {
            httpserver::CorsConfig corsCfg;
            corsCfg.allowedOrigins = {"http://localhost:3000",
                                      "http://127.0.0.1:3000",
                                      "https://localhost:3000",
                                      "https://127.0.0.1:3000"};
            corsCfg.allowedMethods = {"GET", "HEAD", "POST", "PUT", "DELETE", "PATCH"};
            corsCfg.allowedHeaders = {"Content-Type", "Authorization", "X-Requested-With"};
            corsCfg.allowCredentials = true;
            corsCfg.maxAgeSeconds = 600;

            auto cors = httpserver::CorsMiddleware::create(std::move(corsCfg), &error);
            if (!cors || !server.use(std::move(cors))) {
                std::cerr << "Error: failed to register CorsMiddleware: " << error << '\n';
                exitCode = 1;
            }
        }

        if (exitCode == 0) {
            if (!server.use(std::make_shared<httpserver::SessionMiddleware>(sessionManager))) {
                std::cerr << "Error: failed to register SessionMiddleware\n";
                exitCode = 1;
            }
        }

        if (exitCode == 0 && !registerRoutes(server, opts, logger, error)) {
            std::cerr << "Error: failed to register routes: " << error << '\n';
            exitCode = 2;
        }

        if (exitCode == 0 && !server.start(&error)) {
            std::cerr << "Error: failed to start server";
            if (!error.empty()) {
                std::cerr << ": " << error;
            }
            std::cerr << '\n';
            exitCode = 1;
        }

        if (exitCode == 0) {
            const char* scheme = tlsEnabled ? "https" : "http";
            const std::uint16_t boundPort = server.boundPort();
            const std::string listenMsg =
                "Listening on " + std::string(scheme) + "://" + opts.host + ":" +
                std::to_string(boundPort);
            std::cerr << listenMsg << std::endl;
            logger->info(listenMsg);

            int signum = 0;
            (void)signalBridge.wait(std::chrono::milliseconds{-1}, &signum);
            logger->info("Received signal " + std::to_string(signum) + ", initiating graceful shutdown");
            server.stop();
            server.wait();
            logger->info("Graceful shutdown complete");
        }
    }

    restoreSignalHandlers(prevInt, prevTerm);
    signalBridge.close();
    return exitCode;
}

#include "httpserver/net/server.h"

#include "common/error_utils.h"
#include "httpserver/build_info.h"
#include "httpserver/log/async_logger.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/transport/tls_context.h"
#include "net/event_loop.h"
#include "net/shared_server_state.h"
#include "net/socket_ops.h"
#include "net/worker_pool.h"

#include <limits>
#include <utility>

namespace httpserver {

Server::Server(ServerConfig config)
    : config_(std::move(config)),
      sharedState_(std::make_shared<detail::SharedServerState>(config_.ioThreads + 1)) {}

Server::~Server() {
    stop();
    wait();
}

bool Server::addRoute(HttpMethod method,
                      std::string_view pattern,
                      Handler handler,
                      ExecMode execMode,
                      std::string* errorOut) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        detail::setError(errorOut, "cannot register route after server has started");
        return false;
    }
    return router_.addRoute(method, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Get(std::string_view pattern,
                 Handler handler,
                 ExecMode execMode,
                 std::string* errorOut) {
    return addRoute(HttpMethod::kGet, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Head(std::string_view pattern,
                  Handler handler,
                  ExecMode execMode,
                  std::string* errorOut) {
    return addRoute(HttpMethod::kHead, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Post(std::string_view pattern,
                  Handler handler,
                  ExecMode execMode,
                  std::string* errorOut) {
    return addRoute(HttpMethod::kPost, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Put(std::string_view pattern,
                 Handler handler,
                 ExecMode execMode,
                 std::string* errorOut) {
    return addRoute(HttpMethod::kPut, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Delete(std::string_view pattern,
                    Handler handler,
                    ExecMode execMode,
                    std::string* errorOut) {
    return addRoute(HttpMethod::kDelete, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Options(std::string_view pattern,
                     Handler handler,
                     ExecMode execMode,
                     std::string* errorOut) {
    return addRoute(HttpMethod::kOptions, pattern, std::move(handler), execMode, errorOut);
}

bool Server::Patch(std::string_view pattern,
                   Handler handler,
                   ExecMode execMode,
                   std::string* errorOut) {
    return addRoute(HttpMethod::kPatch, pattern, std::move(handler), execMode, errorOut);
}

bool Server::use(std::shared_ptr<Middleware> middleware) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        return false;
    }
    return middlewareChain_.use(std::move(middleware));
}

bool Server::use(MiddlewareFn fn) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        return false;
    }
    return middlewareChain_.use(std::move(fn));
}

bool Server::validateConfig(std::string* errorOut) const {
    if (router_.hasWorkerPoolRoutes() && config_.workerThreads == 0) {
        detail::setError(errorOut, "worker pool routes require workerThreads > 0");
        return false;
    }
    if (config_.workerThreads > 0 && config_.maxOutstandingTasks == 0) {
        detail::setError(errorOut, "maxOutstandingTasks must be > 0 when workerThreads > 0");
        return false;
    }
    if (config_.workerTimeout.count() < 0) {
        detail::setError(errorOut, "workerTimeout must be >= 0");
        return false;
    }

    if (config_.listenBacklog <= 0) {
        detail::setError(errorOut, "listenBacklog must be > 0");
        return false;
    }

    struct NonNegativeTimeout {
        const char* name;
        std::chrono::milliseconds value;
    };
    const NonNegativeTimeout nonNegativeTimeouts[] = {
        {"drainTimeout", config_.drainTimeout},
        {"handshakeTimeout", config_.handshakeTimeout},
        {"headerTimeout", config_.headerTimeout},
        {"bodyTimeout", config_.bodyTimeout},
        {"idleTimeout", config_.idleTimeout},
        {"shutdownTimeout", config_.shutdownTimeout},
        {"writeStallTimeout", config_.writeStallTimeout},
    };
    for (const auto& timeout : nonNegativeTimeouts) {
        if (timeout.value.count() < 0) {
            detail::setError(errorOut, std::string(timeout.name) + " must be >= 0");
            return false;
        }
    }

    if (config_.maxConnections == 0 || config_.perRoundAcceptBudget == 0 ||
        config_.perRoundReadBudget == 0 || config_.perRoundWriteBudget == 0 ||
        config_.maxWriteBufferBytes == 0 || config_.acceptBackoff.count() <= 0) {
        detail::setError(
            errorOut,
            "connection/buffer limits, per-round budgets, and acceptBackoff must be positive");
        return false;
    }

    const HttpParserLimits& limits = config_.parserLimits;
    if (limits.maxRequestLineBytes == 0 || limits.maxHeaderCount == 0 ||
        limits.maxRequestLineBytes >= limits.maxHeaderBytes) {
        detail::setError(
            errorOut,
            "invalid parserLimits: require maxRequestLineBytes > 0, maxHeaderCount > 0, and maxRequestLineBytes < maxHeaderBytes");
        return false;
    }

    std::size_t tlsHeaderReserve = 0;
    if (config_.tls.has_value()) {
        const TlsConfig& tls = *config_.tls;
        if (tls.certChainFile.empty() || tls.privateKeyFile.empty() ||
            tls.maxTlsInputBytes == 0 || tls.tlsWriteHeadroom == 0 ||
            tls.ciphertextPacingWaterMark == 0) {
            detail::setError(
                errorOut,
                "invalid tls config: cert/key paths and TLS buffer thresholds must be non-empty/positive");
            return false;
        }
        if (config_.maxWriteBufferBytes >
            std::numeric_limits<std::size_t>::max() - tls.tlsWriteHeadroom) {
            detail::setError(errorOut, "maxWriteBufferBytes + tlsWriteHeadroom overflows size_t");
            return false;
        }
        tlsHeaderReserve = kTlsRecordHeadroom;
    }

    if (limits.maxHeaderBytes > std::numeric_limits<std::size_t>::max() - tlsHeaderReserve ||
        limits.maxHeaderBytes + tlsHeaderReserve > config_.readHighWaterMark ||
        config_.readLowWaterMark > config_.readHighWaterMark ||
        config_.readHighWaterMark > config_.maxAppInputBytes) {
        detail::setError(
            errorOut,
            "invalid read buffer watermarks: require maxHeaderBytes (+ TLS headroom) <= readHighWaterMark <= maxAppInputBytes and readLowWaterMark <= readHighWaterMark");
        return false;
    }

    if (config_.sessionManager && !config_.sessionManager->validateConfig(errorOut)) {
        return false;
    }

    std::size_t softLimit = 0;
    int nofileErr = 0;
    if (!detail::socket_ops::checkNofileLimit(
            config_.maxConnections, config_.reservedFds, &softLimit, &nofileErr)) {
        if (nofileErr != 0) {
            detail::setError(errorOut,
                             "failed to query RLIMIT_NOFILE: " +
                                 detail::socket_ops::errnoToString(nofileErr));
        } else if (config_.maxConnections <=
                   std::numeric_limits<std::size_t>::max() - config_.reservedFds) {
            const std::size_t required = config_.maxConnections + config_.reservedFds;
            detail::setError(
                errorOut,
                "RLIMIT_NOFILE soft limit (" + std::to_string(softLimit) +
                    ") is too low for maxConnections (" + std::to_string(config_.maxConnections) +
                    ") + reservedFds (" + std::to_string(config_.reservedFds) +
                    "); need >= " + std::to_string(required) +
                    " (try: ulimit -n " + std::to_string(required) + ")");
        } else {
            detail::setError(errorOut, "maxConnections + reservedFds overflows size_t");
        }
        return false;
    }

    return true;
}

bool Server::start(std::string* errorOut) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        detail::setError(errorOut, "server is already started");
        return false;
    }
    if (!validateConfig(errorOut)) {
        return false;
    }
    if (!middlewareChain_.validate(errorOut)) {
        return false;
    }

    std::shared_ptr<const TlsContext> tlsContext;
    if (config_.tls.has_value()) {
        std::string tlsError;
        tlsContext = TlsContext::create(*config_.tls, &tlsError);
        if (!tlsContext) {
            detail::setError(errorOut,
                             tlsError.empty() ? std::string("failed to initialize TLS context")
                                              : "failed to initialize TLS context: " + tlsError);
            return false;
        }
    }

    sharedState_->resetForStart();

    std::unique_ptr<detail::WorkerPool> workerPool;
    if (config_.workerThreads > 0) {
        workerPool = std::make_unique<detail::WorkerPool>(
            config_.workerThreads, config_.maxOutstandingTasks, sharedState_);
    }

    std::vector<std::unique_ptr<detail::EventLoop>> subLoops;
    std::vector<detail::EventLoop*> subLoopPtrs;
    subLoops.reserve(config_.ioThreads);
    subLoopPtrs.reserve(config_.ioThreads);

    for (std::size_t i = 0; i < config_.ioThreads; ++i) {
        auto sub = std::make_unique<detail::EventLoop>(
            detail::LoopRole::kSub,
            config_,
            router_,
            middlewareChain_,
            sharedState_,
            sharedState_->loopMetrics[1 + i],
            tlsContext,
            workerPool.get());
        std::uint16_t ignoredPort = 0;
        if (!sub->init(ignoredPort, errorOut)) {
            return false;
        }
        subLoopPtrs.push_back(sub.get());
        subLoops.push_back(std::move(sub));
    }

    auto mainLoop = std::make_unique<detail::EventLoop>(
        detail::LoopRole::kMain,
        config_,
        router_,
        middlewareChain_,
        sharedState_,
        sharedState_->loopMetrics[0],
        tlsContext,
        workerPool.get(),
        std::move(subLoopPtrs));
    std::uint16_t port = 0;
    if (!mainLoop->init(port, errorOut)) {
        return false;
    }

    // Freeze global middleware chain and routing trie before spawning any I/O or worker
    // threads so thread creation establishes a happens-before barrier for lock-free reads.
    if (!middlewareChain_.freeze(errorOut)) {
        return false;
    }
    if (!router_.freeze(config_.workerThreads, errorOut)) {
        return false;
    }

    workerPool_ = std::move(workerPool);
    subLoops_ = std::move(subLoops);
    mainLoop_ = std::move(mainLoop);
    sharedState_->markStarted(detail::SharedServerState::Clock::now());
    boundPort_.store(port, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    started_.store(true, std::memory_order_release);

    if (workerPool_) {
        workerPool_->start();
    }

    subThreads_.reserve(subLoops_.size());
    for (auto& sub : subLoops_) {
        detail::EventLoop* subPtr = sub.get();
        subThreads_.emplace_back([subPtr]() { subPtr->run(); });
    }
    detail::EventLoop* mainPtr = mainLoop_.get();
    mainThread_ = std::thread([mainPtr]() { mainPtr->run(); });

    if (config_.logger) {
        std::string startupMsg = "server started | ";
        startupMsg.append(formatBuildInfo());
        startupMsg.append(" | listen=");
        startupMsg.append(config_.host);
        startupMsg.push_back(':');
        startupMsg.append(std::to_string(port));
        startupMsg.append(" | ioThreads=");
        startupMsg.append(std::to_string(config_.ioThreads));
        startupMsg.append(" | workerThreads=");
        startupMsg.append(std::to_string(config_.workerThreads));
        startupMsg.append(" | tls=");
        startupMsg.append(config_.tls.has_value() ? "on" : "off");
        config_.logger->info(startupMsg);
    }
    return true;
}

void Server::stop() noexcept {
    if (stopRequested_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (mainLoop_) {
        mainLoop_->requestStop();
    }
}

void Server::wait() {
    // Hold waitMutex_ across the entire reclamation sequence so concurrent wait() callers
    // never return early while another caller is still joining WorkerPool or EventLoops.
    // stop() never acquires waitMutex_, so shutdown can still be triggered while wait() blocks.
    std::lock_guard<std::mutex> waitLock(waitMutex_);

    std::thread mainToJoin;
    std::vector<std::thread> subsToJoin;
    detail::WorkerPool* poolToJoin = nullptr;
    std::vector<detail::EventLoop*> loopsToExit;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (workerPool_) {
            poolToJoin = workerPool_.get();
        }
        if (mainThread_.joinable()) {
            mainToJoin = std::move(mainThread_);
        }
        subsToJoin = std::move(subThreads_);
        for (auto& sub : subLoops_) {
            loopsToExit.push_back(sub.get());
        }
        if (mainLoop_) {
            loopsToExit.push_back(mainLoop_.get());
        }
    }

    // Join WorkerPool on this external lifecycle thread WHILE all EventLoops remain
    // alive to drain/discard late results and return remaining Offload Quota (ADR-0002).
    if (poolToJoin != nullptr) {
        poolToJoin->join();
    }
    for (detail::EventLoop* loop : loopsToExit) {
        loop->requestFinalExit();
    }

    for (std::thread& t : subsToJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
    if (mainToJoin.joinable()) {
        mainToJoin.join();
    }
}

std::size_t Server::activeConnections() const noexcept {
    return sharedState_->activeConnections.value.load(std::memory_order_acquire);
}

MetricsSnapshot Server::metricsSnapshot() const noexcept {
    MetricsSnapshot snap;
    for (std::size_t i = 0; i < sharedState_->loopCount; ++i) {
        const detail::LoopMetrics& lm = sharedState_->loopMetrics[i];
        snap.totalRequests += lm.totalRequests.load();
        snap.totalBytesIn += lm.totalBytesIn.load();
        snap.totalBytesOut += lm.totalBytesOut.load();
        snap.status2xx += lm.status2xx.load();
        snap.status3xx += lm.status3xx.load();
        snap.status4xx += lm.status4xx.load();
        snap.status5xx += lm.status5xx.load();
        snap.handshakeTimeouts += lm.handshakeTimeouts.load();
        snap.headerTimeouts += lm.headerTimeouts.load();
        snap.bodyTimeouts += lm.bodyTimeouts.load();
        snap.idleTimeouts += lm.idleTimeouts.load();
        snap.writeStallTimeouts += lm.writeStallTimeouts.load();
        snap.workerTimeouts += lm.workerTimeouts.load();
        snap.rejected503 += lm.rejected503.load();
        snap.rejectedMaxConnections += lm.rejectedMaxConnections.load();
        snap.emfileBackoffs += lm.emfileBackoffs.load();
    }

    snap.activeConnections = static_cast<std::uint64_t>(
        sharedState_->activeConnections.value.load(std::memory_order_acquire));
    snap.outstandingWorkerTasks = static_cast<std::uint64_t>(
        sharedState_->outstandingWorkerTasks.value.load(std::memory_order_acquire));
    snap.activeSessions = config_.sessionManager
        ? static_cast<std::uint64_t>(config_.sessionManager->activeSessions())
        : 0;
    snap.totalDroppedLogs = config_.logger ? config_.logger->totalDroppedLogs() : 0;
    snap.uptimeMs = sharedState_->uptimeMs(detail::SharedServerState::Clock::now());
    return snap;
}

} // namespace httpserver

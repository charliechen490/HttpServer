#include "httpserver/net/server.h"

#include "httpserver/transport/tls_context.h"
#include "net/event_loop.h"
#include "net/shared_server_state.h"
#include "net/socket_ops.h"

#include <limits>
#include <utility>

namespace httpserver {

Server::Server(ServerConfig config)
    : config_(std::move(config)),
      sharedState_(std::make_shared<detail::SharedServerState>()) {}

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
        if (errorOut != nullptr) {
            *errorOut = "cannot register route after server has started";
        }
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

bool Server::validateConfig() const noexcept {
    if (router_.hasWorkerPoolRoutes() && config_.workerThreads == 0) {
        return false;
    }

    if (config_.maxConnections == 0 || config_.perRoundAcceptBudget == 0 ||
        config_.perRoundReadBudget == 0 || config_.perRoundWriteBudget == 0 ||
        config_.maxWriteBufferBytes == 0 || config_.acceptBackoff.count() <= 0) {
        return false;
    }

    const HttpParserLimits& limits = config_.parserLimits;
    if (limits.maxRequestLineBytes == 0 || limits.maxHeaderCount == 0 ||
        limits.maxRequestLineBytes >= limits.maxHeaderBytes) {
        return false;
    }

    std::size_t tlsHeaderReserve = 0;
    if (config_.tls.has_value()) {
        const TlsConfig& tls = *config_.tls;
        if (tls.certChainFile.empty() || tls.privateKeyFile.empty() ||
            tls.maxTlsInputBytes == 0 || tls.tlsWriteHeadroom == 0 ||
            tls.ciphertextPacingWaterMark == 0) {
            return false;
        }
        if (config_.maxWriteBufferBytes >
            std::numeric_limits<std::size_t>::max() - tls.tlsWriteHeadroom) {
            return false;
        }
        tlsHeaderReserve = kTlsRecordHeadroom;
    }

    if (limits.maxHeaderBytes > std::numeric_limits<std::size_t>::max() - tlsHeaderReserve ||
        limits.maxHeaderBytes + tlsHeaderReserve > config_.readHighWaterMark ||
        config_.readLowWaterMark > config_.readHighWaterMark ||
        config_.readHighWaterMark > config_.maxAppInputBytes) {
        return false;
    }

    if (!detail::socket_ops::checkNofileLimit(config_.maxConnections, config_.reservedFds)) {
        return false;
    }

    return true;
}

bool Server::start() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        return false;
    }
    if (!validateConfig()) {
        return false;
    }
    if (!middlewareChain_.validate()) {
        return false;
    }

    std::shared_ptr<const TlsContext> tlsContext;
    if (config_.tls.has_value()) {
        std::string tlsError;
        tlsContext = TlsContext::create(*config_.tls, &tlsError);
        if (!tlsContext) {
            return false;
        }
    }

    sharedState_->resetForStart();

    std::vector<std::unique_ptr<detail::EventLoop>> subLoops;
    std::vector<detail::EventLoop*> subLoopPtrs;
    subLoops.reserve(config_.ioThreads);
    subLoopPtrs.reserve(config_.ioThreads);

    for (std::size_t i = 0; i < config_.ioThreads; ++i) {
        auto sub = std::make_unique<detail::EventLoop>(
            detail::LoopRole::kSub, config_, router_, middlewareChain_, sharedState_, tlsContext);
        std::uint16_t ignoredPort = 0;
        if (!sub->init(ignoredPort)) {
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
        tlsContext,
        std::move(subLoopPtrs));
    std::uint16_t port = 0;
    if (!mainLoop->init(port)) {
        return false;
    }

    // Freeze global middleware chain and routing trie before spawning any I/O threads
    // so thread creation establishes a happens-before barrier for lock-free reads.
    if (!middlewareChain_.freeze()) {
        return false;
    }
    router_.freeze();

    subLoops_ = std::move(subLoops);
    mainLoop_ = std::move(mainLoop);
    boundPort_.store(port, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    started_.store(true, std::memory_order_release);

    subThreads_.reserve(subLoops_.size());
    for (auto& sub : subLoops_) {
        detail::EventLoop* subPtr = sub.get();
        subThreads_.emplace_back([subPtr]() { subPtr->run(); });
    }
    detail::EventLoop* mainPtr = mainLoop_.get();
    mainThread_ = std::thread([mainPtr]() { mainPtr->run(); });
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
    std::thread mainToJoin;
    std::vector<std::thread> subsToJoin;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (mainThread_.joinable()) {
            mainToJoin = std::move(mainThread_);
        }
        subsToJoin = std::move(subThreads_);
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
    return sharedState_->activeConnections.load(std::memory_order_acquire);
}

} // namespace httpserver

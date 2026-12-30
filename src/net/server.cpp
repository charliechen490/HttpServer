#include "httpserver/net/server.h"

#include "net/event_loop.h"

#include <utility>

namespace httpserver {

Server::Server(ServerConfig config) : config_(std::move(config)) {}

Server::~Server() {
    stop();
    wait();
}

void Server::setRequestHandler(RequestHandler handler) {
    requestHandler_ = std::move(handler);
}

bool Server::start() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (started_.load(std::memory_order_acquire)) {
        return false;
    }
    // Single-loop mode only for Issue 12 (multi-Sub-Loop reactor lands in Issue 13).
    if (config_.ioThreads != 0) {
        return false;
    }

    auto loop = std::make_unique<detail::EventLoop>(config_, requestHandler_);
    std::uint16_t port = 0;
    if (!loop->init(port)) {
        return false;
    }

    mainLoop_ = std::move(loop);
    boundPort_.store(port, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    started_.store(true, std::memory_order_release);

    loopThread_ = std::thread([this]() { mainLoop_->run(); });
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
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (loopThread_.joinable()) {
            toJoin = std::move(loopThread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

std::size_t Server::activeConnections() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (mainLoop_) {
        return mainLoop_->activeConnections();
    }
    return 0;
}

} // namespace httpserver

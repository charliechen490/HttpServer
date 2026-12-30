#pragma once

#include "httpserver/net/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace httpserver {

namespace detail {
class EventLoop;
struct SharedServerState;
} // namespace detail

class Server {
public:
    explicit Server(ServerConfig config = {});
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;

    void setRequestHandler(RequestHandler handler);

    // Binds synchronously so boundPort() is immediately valid upon returning true.
    // Fails fast on invalid config invariants or RLIMIT_NOFILE exhaustion.
    [[nodiscard]] bool start();

    // Thread-safe, idempotent, asynchronous graceful stop.
    void stop() noexcept;

    // Joins Main Loop and Sub Loop threads. Must be called from an external lifecycle thread.
    void wait();

    std::uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    std::size_t activeConnections() const noexcept;

private:
    bool validateConfig() const noexcept;

    ServerConfig config_;
    RequestHandler requestHandler_;
    std::shared_ptr<detail::SharedServerState> sharedState_;
    std::unique_ptr<detail::EventLoop> mainLoop_;
    std::vector<std::unique_ptr<detail::EventLoop>> subLoops_;
    mutable std::mutex lifecycleMutex_;
    std::thread mainThread_;
    std::vector<std::thread> subThreads_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<std::uint16_t> boundPort_{0};
};

} // namespace httpserver

#pragma once

#include "httpserver/net/types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

namespace httpserver {

namespace detail {
class EventLoop;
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
    [[nodiscard]] bool start();

    // Thread-safe, idempotent, asynchronous graceful stop.
    void stop() noexcept;

    // Joins the event loop thread. Must be called from an external lifecycle thread.
    void wait();

    std::uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    std::size_t activeConnections() const noexcept;

private:
    ServerConfig config_;
    RequestHandler requestHandler_;
    std::unique_ptr<detail::EventLoop> mainLoop_;
    mutable std::mutex lifecycleMutex_;
    std::thread loopThread_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<std::uint16_t> boundPort_{0};
};

} // namespace httpserver

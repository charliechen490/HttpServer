#pragma once

#include "httpserver/metrics/metrics.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/net/types.h"
#include "httpserver/router/router.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace httpserver {

namespace detail {
class EventLoop;
struct SharedServerState;
class WorkerPool;
} // namespace detail

class Server {
public:
    explicit Server(ServerConfig config = {});
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;

    // Route registration (must happen before start(); rejected after freeze).
    [[nodiscard]] bool addRoute(HttpMethod method,
                                std::string_view pattern,
                                Handler handler,
                                ExecMode execMode = ExecMode::kIoLoop,
                                std::string* errorOut = nullptr);
    [[nodiscard]] bool Get(std::string_view pattern,
                           Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop,
                           std::string* errorOut = nullptr);
    [[nodiscard]] bool Head(std::string_view pattern,
                            Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop,
                            std::string* errorOut = nullptr);
    [[nodiscard]] bool Post(std::string_view pattern,
                            Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop,
                            std::string* errorOut = nullptr);
    [[nodiscard]] bool Put(std::string_view pattern,
                           Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop,
                           std::string* errorOut = nullptr);
    [[nodiscard]] bool Delete(std::string_view pattern,
                              Handler handler,
                              ExecMode execMode = ExecMode::kIoLoop,
                              std::string* errorOut = nullptr);
    [[nodiscard]] bool Options(std::string_view pattern,
                               Handler handler,
                               ExecMode execMode = ExecMode::kIoLoop,
                               std::string* errorOut = nullptr);
    [[nodiscard]] bool Patch(std::string_view pattern,
                             Handler handler,
                             ExecMode execMode = ExecMode::kIoLoop,
                             std::string* errorOut = nullptr);

    // Global onion middleware registration (must happen before start()).
    [[nodiscard]] bool use(std::shared_ptr<Middleware> middleware);
    [[nodiscard]] bool use(MiddlewareFn fn);

    // Freezes router & middleware chain, validates config invariants, and binds synchronously
    // so boundPort() is immediately valid upon returning true.
    [[nodiscard]] bool start(std::string* errorOut = nullptr);

    // Thread-safe, idempotent, asynchronous graceful stop.
    void stop() noexcept;

    // Joins Worker Pool, Sub Loop, and Main Loop threads. Must be called from an external
    // lifecycle thread; concurrent calls serialize so every caller observes full reclamation.
    void wait();

    std::uint16_t boundPort() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    std::size_t activeConnections() const noexcept;
    MetricsSnapshot metricsSnapshot() const noexcept;

private:
    bool validateConfig(std::string* errorOut = nullptr) const;

    ServerConfig config_;
    Router router_;
    MiddlewareChain middlewareChain_;
    std::shared_ptr<detail::SharedServerState> sharedState_;
    std::unique_ptr<detail::EventLoop> mainLoop_;
    std::vector<std::unique_ptr<detail::EventLoop>> subLoops_;
    // Declared after EventLoops so reverse destruction order destroys WorkerPool
    // while loops remain alive (in addition to explicit ordering in wait()).
    std::unique_ptr<detail::WorkerPool> workerPool_;
    mutable std::mutex lifecycleMutex_;
    // Serializes concurrent wait() callers across full thread reclamation without blocking stop().
    std::mutex waitMutex_;
    std::thread mainThread_;
    std::vector<std::thread> subThreads_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<std::uint16_t> boundPort_{0};
};

} // namespace httpserver

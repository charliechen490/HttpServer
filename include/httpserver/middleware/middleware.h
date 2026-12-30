#pragma once

#include "httpserver/http/request_context.h"

#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace httpserver {

class Middleware;
class MiddlewareChain;

// Stack-allocated, non-copyable, non-movable continuation driving the onion
// middleware chain with zero heap allocation on the hot path.
class Next {
public:
    Next(const Next&) = delete;
    Next& operator=(const Next&) = delete;
    Next(Next&&) = delete;
    Next& operator=(Next&&) = delete;

    void operator()();

private:
    friend class MiddlewareChain;

    Next(const std::shared_ptr<Middleware>* middlewares,
         std::size_t count,
         std::size_t index,
         RequestContext& ctx,
         const Handler* terminal) noexcept
        : middlewares_(middlewares),
          count_(count),
          index_(index),
          ctx_(ctx),
          terminal_(terminal) {}

    const std::shared_ptr<Middleware>* middlewares_;
    std::size_t count_;
    std::size_t index_;
    RequestContext& ctx_;
    const Handler* terminal_;
    bool invoked_ = false;
};

// Global middleware contract. Instances run concurrently across Sub Loops and
// Worker Pool threads, so implementations must be stateless or thread-safe.
class Middleware {
public:
    virtual ~Middleware() = default;

    // Optional startup-time config validation invoked by MiddlewareChain::validate()/freeze().
    virtual bool validate(std::string* errorOut = nullptr) const {
        (void)errorOut;
        return true;
    }

    virtual void handle(RequestContext& ctx, Next& next) const = 0;
};

using MiddlewareFn = std::function<void(RequestContext&, Next&)>;

// Single global onion middleware chain frozen prior to Server thread launch.
// After freeze(), execute() is strictly read-only with zero locks and zero atomics.
class MiddlewareChain {
public:
    // Registers a middleware instance prior to freeze(). Invalid configurations
    // are retained so validate()/freeze()/Server::start() reliably fail fast.
    [[nodiscard]] bool use(std::shared_ptr<Middleware> middleware);
    [[nodiscard]] bool use(MiddlewareFn fn);

    [[nodiscard]] bool validate(std::string* errorOut = nullptr) const;
    [[nodiscard]] bool freeze(std::string* errorOut = nullptr);

    bool isFrozen() const noexcept { return frozen_; }
    std::size_t size() const noexcept { return middlewares_.size(); }
    bool empty() const noexcept { return middlewares_.empty(); }

    // Lock-free, atomic-free read-only execution; never inspects frozen_.
    void execute(RequestContext& ctx, const Handler& terminal) const;

private:
    std::vector<std::shared_ptr<Middleware>> middlewares_;
    bool frozen_ = false;
};

} // namespace httpserver

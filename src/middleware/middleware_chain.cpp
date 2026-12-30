#include "httpserver/middleware/middleware.h"

#include <cassert>
#include <utility>

namespace httpserver {
namespace {

class FunctionMiddleware final : public Middleware {
public:
    explicit FunctionMiddleware(MiddlewareFn fn) : fn_(std::move(fn)) {}

    void handle(RequestContext& ctx, Next& next) const override {
        fn_(ctx, next);
    }

private:
    MiddlewareFn fn_;
};

} // namespace

void Next::operator()() {
    if (invoked_) {
        assert(!invoked_ && "Next::operator() invoked more than once in the same middleware layer");
        return;
    }
    invoked_ = true;

    if (index_ < count_) {
        Next child(middlewares_, count_, index_ + 1, ctx_, terminal_);
        middlewares_[index_]->handle(ctx_, child);
        return;
    }
    if (terminal_ != nullptr && *terminal_) {
        (*terminal_)(ctx_);
    }
}

bool MiddlewareChain::use(std::shared_ptr<Middleware> middleware) {
    if (frozen_ || !middleware) {
        return false;
    }
    middlewares_.push_back(std::move(middleware));
    return true;
}

bool MiddlewareChain::use(MiddlewareFn fn) {
    if (frozen_ || !fn) {
        return false;
    }
    middlewares_.push_back(std::make_shared<FunctionMiddleware>(std::move(fn)));
    return true;
}

bool MiddlewareChain::validate(std::string* errorOut) const {
    for (const auto& mw : middlewares_) {
        if (!mw->validate(errorOut)) {
            return false;
        }
    }
    return true;
}

bool MiddlewareChain::freeze(std::string* errorOut) {
    if (!validate(errorOut)) {
        return false;
    }
    frozen_ = true;
    return true;
}

void MiddlewareChain::execute(RequestContext& ctx, const Handler& terminal) const {
    if (middlewares_.empty()) {
        if (terminal) {
            terminal(ctx);
        }
        return;
    }
    Next root(middlewares_.data(), middlewares_.size(), 0, ctx, &terminal);
    root();
}

} // namespace httpserver

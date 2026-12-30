#pragma once

#include "httpserver/middleware/middleware.h"
#include "httpserver/session/session_manager.h"

#include <memory>
#include <string>

namespace httpserver {

// Optional global middleware that lazily loads an existing Session ONLY when a
// valid, unique, 64-char lowercase hex cookie is present and maps to a live session.
// Never creates sessions for anonymous or invalid requests.
// On unwind, emits at most one Set-Cookie header via HeaderMap::add().
class SessionMiddleware final : public Middleware {
public:
    explicit SessionMiddleware(std::shared_ptr<SessionManager> manager);

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;

private:
    std::shared_ptr<SessionManager> manager_;
};

} // namespace httpserver

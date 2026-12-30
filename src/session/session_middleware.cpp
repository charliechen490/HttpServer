#include "httpserver/session/session_middleware.h"

#include "httpserver/session/cookie.h"

#include <utility>

namespace httpserver {

SessionMiddleware::SessionMiddleware(std::shared_ptr<SessionManager> manager)
    : manager_(std::move(manager)) {}

bool SessionMiddleware::validate(std::string* errorOut) const {
    if (!manager_) {
        if (errorOut != nullptr) {
            *errorOut = "SessionMiddleware requires a non-null SessionManager";
        }
        return false;
    }
    return manager_->validateConfig(errorOut);
}

void SessionMiddleware::handle(RequestContext& ctx, Next& next) const {
    ctx.bindSessionManager(manager_.get());

    const CookieParseResult parsed =
        parseSessionCookie(ctx.request.headers(), manager_->cookieConfig().name);
    if (parsed.status == CookieParseStatus::kFound) {
        bool shouldEmitCookie = false;
        std::int64_t maxAgeSeconds = 0;
        std::shared_ptr<Session> session =
            manager_->getSession(parsed.value, &shouldEmitCookie, &maxAgeSeconds);
        if (session) {
            ctx.attachLoadedSession(std::move(session), shouldEmitCookie, maxAgeSeconds);
        }
    }

    next();

    const CookieAction action = ctx.cookieAction();
    if (action == CookieAction::kEmitCookie && !ctx.pendingSessionId().empty()) {
        (void)ctx.response.addHeader(
            "Set-Cookie",
            formatSetCookie(
                manager_->cookieConfig(), ctx.pendingSessionId(), ctx.pendingCookieMaxAge()));
    } else if (action == CookieAction::kClearCookie) {
        (void)ctx.response.addHeader("Set-Cookie",
                                     formatClearCookie(manager_->cookieConfig()));
    }
}

} // namespace httpserver

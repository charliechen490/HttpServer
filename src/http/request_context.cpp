#include "httpserver/http/request_context.h"

#include "httpserver/session/session_manager.h"

#include <algorithm>
#include <utility>

namespace httpserver {

void RouteParams::set(std::string key, std::string value) {
    for (RouteParam& entry : entries_) {
        if (entry.first == key) {
            entry.second = std::move(value);
            return;
        }
    }
    entries_.emplace_back(std::move(key), std::move(value));
}

std::optional<std::string_view> RouteParams::get(std::string_view key) const noexcept {
    for (const RouteParam& entry : entries_) {
        if (entry.first == key) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

bool RouteParams::has(std::string_view key) const noexcept {
    return get(key).has_value();
}

void Attributes::set(std::string_view key, std::string value) {
    for (AttributeEntry& entry : entries_) {
        if (entry.first == key) {
            entry.second = std::move(value);
            return;
        }
    }
    entries_.emplace_back(std::string(key), std::move(value));
}

std::optional<std::string_view> Attributes::get(std::string_view key) const noexcept {
    for (const AttributeEntry& entry : entries_) {
        if (entry.first == key) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

bool Attributes::has(std::string_view key) const noexcept {
    return get(key).has_value();
}

void Attributes::remove(std::string_view key) noexcept {
    const auto it = std::find_if(
        entries_.begin(), entries_.end(), [key](const AttributeEntry& entry) {
            return entry.first == key;
        });
    if (it != entries_.end()) {
        entries_.erase(it);
    }
}

void RequestContext::attachLoadedSession(std::shared_ptr<Session> session,
                                         bool shouldEmitCookie,
                                         std::int64_t maxAgeSeconds) {
    session_ = std::move(session);
    if (shouldEmitCookie && session_) {
        cookieAction_ = CookieAction::kEmitCookie;
        pendingSessionId_ = session_->id();
        pendingCookieMaxAgeSeconds_ = maxAgeSeconds > 0 ? maxAgeSeconds : 0;
    }
}

void RequestContext::setSession(std::shared_ptr<Session> session, std::int64_t maxAgeSeconds) {
    if (!session) {
        clearSession();
        return;
    }
    session_ = std::move(session);
    cookieAction_ = CookieAction::kEmitCookie;
    pendingSessionId_ = session_->id();
    pendingCookieMaxAgeSeconds_ = maxAgeSeconds > 0 ? maxAgeSeconds : 0;
}

void RequestContext::clearSession() {
    session_.reset();
    cookieAction_ = CookieAction::kClearCookie;
    pendingSessionId_.clear();
    pendingCookieMaxAgeSeconds_ = 0;
}

std::shared_ptr<Session> RequestContext::createSession() {
    if (sessionManager_ == nullptr) {
        return nullptr;
    }
    std::int64_t maxAgeSeconds = 0;
    std::shared_ptr<Session> created = sessionManager_->createSession(&maxAgeSeconds);
    if (!created) {
        return nullptr;
    }
    setSession(created, maxAgeSeconds);
    return created;
}

std::shared_ptr<Session> RequestContext::getOrCreateSession() {
    if (session_) {
        return session_;
    }
    return createSession();
}

std::shared_ptr<Session> RequestContext::regenerateSession() {
    if (sessionManager_ == nullptr || !session_) {
        return nullptr;
    }
    std::int64_t newMaxAgeSeconds = 0;
    std::shared_ptr<Session> rotated = sessionManager_->regenerateId(session_, &newMaxAgeSeconds);
    if (!rotated) {
        return nullptr;
    }
    setSession(rotated, newMaxAgeSeconds);
    return rotated;
}

bool RequestContext::destroySession() {
    if (sessionManager_ == nullptr || !session_) {
        return false;
    }
    const bool destroyed = sessionManager_->destroySession(session_);
    clearSession();
    return destroyed;
}

} // namespace httpserver

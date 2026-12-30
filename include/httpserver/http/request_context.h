#pragma once

#include "httpserver/http/http_request.h"
#include "httpserver/http/http_response.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver {

class Session;
class SessionManager;

enum class CookieAction : std::uint8_t {
    kUnchanged,
    kEmitCookie,
    kClearCookie,
};

using RouteParam = std::pair<std::string, std::string>;
using AttributeEntry = std::pair<std::string, std::string>;

// Self-owning route parameters extracted by Router. Keys and values are stored
// as std::string and never borrow from connection buffers or temporaries.
class RouteParams {
public:
    void set(std::string key, std::string value);
    std::optional<std::string_view> get(std::string_view key) const noexcept;
    bool has(std::string_view key) const noexcept;
    void clear() noexcept { entries_.clear(); }
    bool empty() const noexcept { return entries_.empty(); }
    std::size_t size() const noexcept { return entries_.size(); }
    const std::vector<RouteParam>& entries() const noexcept { return entries_; }

private:
    std::vector<RouteParam> entries_;
};

// Lightweight string key/value attributes bag (no std::any, RTTI, or exceptions).
class Attributes {
public:
    void set(std::string_view key, std::string value);
    std::optional<std::string_view> get(std::string_view key) const noexcept;
    bool has(std::string_view key) const noexcept;
    void remove(std::string_view key) noexcept;
    void clear() noexcept { entries_.clear(); }
    bool empty() const noexcept { return entries_.empty(); }
    std::size_t size() const noexcept { return entries_.size(); }
    const std::vector<AttributeEntry>& entries() const noexcept { return entries_; }

private:
    std::vector<AttributeEntry> entries_;
};

// Per-request context passed through the global onion middleware chain and terminal handler.
// Move-only to keep self-owning HttpRequest/HttpResponse and avoid accidental copies.
class RequestContext {
public:
    RequestContext() = default;
    explicit RequestContext(HttpRequest req) noexcept : request(std::move(req)) {}

    RequestContext(const RequestContext&) = delete;
    RequestContext& operator=(const RequestContext&) = delete;
    RequestContext(RequestContext&&) noexcept = default;
    RequestContext& operator=(RequestContext&&) noexcept = default;

    HttpRequest request;
    HttpResponse response;
    RouteParams params;
    Attributes attributes;

    bool isCancelled() const noexcept {
        if (cancelToken_ != nullptr) {
            return cancelToken_->load(std::memory_order_acquire);
        }
        if (localCancelFlag_ != nullptr) {
            return *localCancelFlag_;
        }
        return false;
    }

    // Zero-allocation loop-local cancellation binding for IoLoop execution.
    void bindCancellationFlag(const bool* loopLocalFlag) noexcept {
        localCancelFlag_ = loopLocalFlag;
        cancelToken_.reset();
    }

    // Thread-safe atomic cancellation token binding for WorkerPool offload.
    // Clears localCancelFlag_ so no raw Connection pointer can cross threads.
    void bindCancellationToken(std::shared_ptr<const std::atomic<bool>> token) noexcept {
        localCancelFlag_ = nullptr;
        cancelToken_ = std::move(token);
    }

    // Session accessors and single CookieAction state machine (at most one Set-Cookie per request).
    std::shared_ptr<Session> session() const noexcept { return session_; }
    SessionManager* sessionManager() const noexcept { return sessionManager_; }
    void bindSessionManager(SessionManager* manager) noexcept { sessionManager_ = manager; }

    void attachLoadedSession(std::shared_ptr<Session> session,
                             bool shouldEmitCookie = false,
                             std::int64_t maxAgeSeconds = 0);
    void setSession(std::shared_ptr<Session> session, std::int64_t maxAgeSeconds);
    void clearSession();

    // Convenience session lifecycle helpers backed by the bound SessionManager.
    std::shared_ptr<Session> createSession();
    std::shared_ptr<Session> getOrCreateSession();
    std::shared_ptr<Session> regenerateSession();
    bool destroySession();

    CookieAction cookieAction() const noexcept { return cookieAction_; }
    const std::string& pendingSessionId() const noexcept { return pendingSessionId_; }
    std::int64_t pendingCookieMaxAge() const noexcept { return pendingCookieMaxAgeSeconds_; }

private:
    const bool* localCancelFlag_ = nullptr;
    std::shared_ptr<const std::atomic<bool>> cancelToken_;
    std::shared_ptr<Session> session_;
    SessionManager* sessionManager_ = nullptr;
    CookieAction cookieAction_ = CookieAction::kUnchanged;
    std::string pendingSessionId_;
    std::int64_t pendingCookieMaxAgeSeconds_ = 0;
};

using Handler = std::function<void(RequestContext&)>;

} // namespace httpserver

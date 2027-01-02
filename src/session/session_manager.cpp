#include "httpserver/session/session_manager.h"

#include "session/session_time.h"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <utility>

namespace httpserver {
namespace {

constexpr std::size_t kSessionIdBytes = 32;
constexpr char kHexDigits[] = "0123456789abcdef";

} // namespace

bool SessionManager::validateConfig(const SessionConfig& config, std::string* errorOut) {
    if (config.ttl.count() <= 0) {
        if (errorOut != nullptr) {
            *errorOut = "session ttl must be positive";
        }
        return false;
    }
    if (config.maxLifetime < config.ttl) {
        if (errorOut != nullptr) {
            *errorOut = "session maxLifetime must be >= ttl";
        }
        return false;
    }
    if (config.maxSessions == 0) {
        if (errorOut != nullptr) {
            *errorOut = "session maxSessions must be positive";
        }
        return false;
    }
    if (config.maxSessionDataBytes == 0) {
        if (errorOut != nullptr) {
            *errorOut = "session maxSessionDataBytes must be positive";
        }
        return false;
    }
    if (config.maxEvictPerShard == 0) {
        if (errorOut != nullptr) {
            *errorOut = "session maxEvictPerShard must be positive";
        }
        return false;
    }
    if (!validateCookieConfig(config.cookie, errorOut)) {
        return false;
    }
    return true;
}

std::optional<std::string> SessionManager::generateSessionId() {
    std::array<unsigned char, kSessionIdBytes> raw{};
    if (RAND_priv_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        return std::nullopt;
    }
    std::string hex;
    hex.resize(kSessionIdBytes * 2);
    for (std::size_t i = 0; i < kSessionIdBytes; ++i) {
        const unsigned char byte = raw[i];
        hex[i * 2] = kHexDigits[(byte >> 4) & 0x0F];
        hex[i * 2 + 1] = kHexDigits[byte & 0x0F];
    }
    return hex;
}

SessionManager::SessionManager(SessionConfig config, std::shared_ptr<SessionStorage> storage)
    : config_(std::move(config)),
      storage_(storage ? std::move(storage) : std::make_shared<MemorySessionStorage>()),
      activeSessions_(storage_->activeSessions()) {}

bool SessionManager::validateConfig(std::string* errorOut) const {
    return validateConfig(config_, errorOut);
}

SessionManager::Clock::time_point SessionManager::now() const {
    if (config_.clock) {
        return config_.clock();
    }
    return Clock::now();
}

std::int64_t SessionManager::initialMaxAgeSeconds() const noexcept {
    const auto effective = std::min(config_.ttl, config_.maxLifetime);
    const auto maxAgeSeconds = std::chrono::duration_cast<std::chrono::seconds>(effective).count();
    // Keep a newly issued cookie alive even when the server TTL is less than a second.
    return effective.count() > 0 ? std::max<std::int64_t>(1, maxAgeSeconds) : maxAgeSeconds;
}

class SessionManager::InFlightGuard {
public:
    explicit InFlightGuard(SessionManager& self) noexcept : self_(self) {
        self_.inFlightOps_.fetch_add(1, std::memory_order_acq_rel);
        self_.opSeq_.fetch_add(1, std::memory_order_acq_rel);
    }

    InFlightGuard(const InFlightGuard&) = delete;
    InFlightGuard& operator=(const InFlightGuard&) = delete;

    ~InFlightGuard() {
        self_.opSeq_.fetch_add(1, std::memory_order_acq_rel);
        self_.inFlightOps_.fetch_sub(1, std::memory_order_acq_rel);
    }

private:
    SessionManager& self_;
};

class SessionManager::SlotReservation {
public:
    explicit SlotReservation(SessionManager& self) noexcept : self_(self) {}

    SlotReservation(const SlotReservation&) = delete;
    SlotReservation& operator=(const SlotReservation&) = delete;

    bool tryAcquire(std::size_t targetShard, Clock::time_point currentNow) {
        enterInFlight();
        if (self_.tryReserveSlotCas()) {
            reserved_ = true;
            return true;
        }
        exitInFlight();

        // Cap reached: sweep target shard once and reconcile any stale quota
        // drift from external storage mutations before retrying once.
        (void)self_.sweepShard(targetShard, currentNow, self_.config_.maxEvictPerShard);
        self_.reconcileQuotaFromStorage();

        enterInFlight();
        if (self_.tryReserveSlotCas()) {
            reserved_ = true;
            return true;
        }
        exitInFlight();
        return false;
    }

    void commit() noexcept { reserved_ = false; }

    ~SlotReservation() {
        if (reserved_) {
            self_.releaseSlot();
        }
        if (inFlight_) {
            exitInFlight();
        }
    }

private:
    void enterInFlight() noexcept {
        self_.inFlightOps_.fetch_add(1, std::memory_order_acq_rel);
        self_.opSeq_.fetch_add(1, std::memory_order_acq_rel);
        inFlight_ = true;
    }

    void exitInFlight() noexcept {
        inFlight_ = false;
        self_.opSeq_.fetch_add(1, std::memory_order_acq_rel);
        self_.inFlightOps_.fetch_sub(1, std::memory_order_acq_rel);
    }

    SessionManager& self_;
    bool inFlight_ = false;
    bool reserved_ = false;
};

bool SessionManager::tryReserveSlotCas() noexcept {
    std::size_t current = activeSessions_.load(std::memory_order_acquire);
    while (true) {
        const std::size_t stored = storage_->activeSessions();
        const std::size_t effective = std::max(current, stored);
        if (effective >= config_.maxSessions) {
            if (effective > current) {
                (void)activeSessions_.compare_exchange_weak(
                    current, effective, std::memory_order_acq_rel, std::memory_order_acquire);
            }
            return false;
        }
        if (activeSessions_.compare_exchange_weak(
                current, effective + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
}

void SessionManager::releaseSlot() const noexcept {
    releaseSlots(1);
}

void SessionManager::releaseSlots(std::size_t count) const noexcept {
    if (count == 0) {
        return;
    }
    std::size_t current = activeSessions_.load(std::memory_order_acquire);
    while (current > 0) {
        const std::size_t next = (current > count) ? (current - count) : 0;
        if (activeSessions_.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void SessionManager::reconcileQuotaFromStorage() const noexcept {
    if (inFlightOps_.load(std::memory_order_acquire) != 0) {
        return;
    }
    if (reconciling_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    struct ReconcileFlagGuard {
        std::atomic<bool>& flag;
        ~ReconcileFlagGuard() { flag.store(false, std::memory_order_release); }
    } flagGuard{reconciling_};

    const std::uint64_t seqBefore = opSeq_.load(std::memory_order_acquire);
    if (inFlightOps_.load(std::memory_order_acquire) != 0) {
        return;
    }
    std::size_t current = activeSessions_.load(std::memory_order_acquire);
    const std::size_t stored = storage_->activeSessions();
    if (current == stored) {
        return;
    }
    if (inFlightOps_.load(std::memory_order_acquire) != 0 ||
        opSeq_.load(std::memory_order_acquire) != seqBefore) {
        return;
    }
    if (current > stored) {
        releaseSlots(current - stored);
    } else {
        (void)activeSessions_.compare_exchange_strong(
            current, stored, std::memory_order_acq_rel, std::memory_order_acquire);
    }
}

bool SessionManager::evictIfExpired(const std::string& id,
                                    const std::shared_ptr<Session>& session,
                                    Clock::time_point currentNow,
                                    Clock::time_point expiresAt,
                                    Clock::time_point absDeadline) {
    if (currentNow < expiresAt && currentNow < absDeadline) {
        return false;
    }
    InFlightGuard guard(*this);
    if (storage_->removeIfSameAndExpired(id, session, currentNow, config_.maxLifetime)) {
        releaseSlot();
    }
    return true;
}

std::shared_ptr<Session> SessionManager::createSession(std::int64_t* outMaxAgeSeconds) {
    std::optional<std::string> idOpt = generateSessionId();
    if (!idOpt) {
        return nullptr;
    }
    const Clock::time_point currentNow = now();
    const std::size_t targetShard = storage_->shardIndexFor(*idOpt);
    SlotReservation reservation(*this);
    if (!reservation.tryAcquire(targetShard, currentNow)) {
        return nullptr;
    }

    const auto expiresAt =
        detail::addSessionDuration(currentNow, std::min(config_.ttl, config_.maxLifetime));
    auto session = std::make_shared<Session>(
        std::move(*idOpt),
        currentNow,
        expiresAt,
        std::unordered_map<std::string, std::string>{},
        config_.maxSessionDataBytes);
    if (!storage_->put(session)) {
        return nullptr;
    }
    reservation.commit();

    if (outMaxAgeSeconds != nullptr) {
        *outMaxAgeSeconds = initialMaxAgeSeconds();
    }
    return session;
}

std::shared_ptr<Session> SessionManager::getSession(const std::string& id,
                                                    bool* outShouldEmitCookie,
                                                    std::int64_t* outMaxAgeSeconds) {
    if (outShouldEmitCookie != nullptr) {
        *outShouldEmitCookie = false;
    }
    if (outMaxAgeSeconds != nullptr) {
        *outMaxAgeSeconds = 0;
    }

    // Validate 64-char lowercase hex format BEFORE touching any shard lock.
    if (!isValidSessionIdFormat(id)) {
        return nullptr;
    }

    std::shared_ptr<Session> session = storage_->get(id);
    if (!session) {
        return nullptr;
    }
    if (session->isDestroyed()) {
        return nullptr;
    }

    const Clock::time_point currentNow = now();
    const Clock::time_point expiresAt = session->expiresAt();
    const auto absDeadline =
        detail::addSessionDuration(session->createdAt(), config_.maxLifetime);

    if (evictIfExpired(id, session, currentNow, expiresAt, absDeadline)) {
        return nullptr;
    }

    const auto remaining = detail::sessionTimeRemaining(currentNow, expiresAt);
    if (remaining < config_.ttl / 2) {
        const auto remainingMaxLifetime = detail::sessionTimeRemaining(currentNow, absDeadline);
        const auto effectiveMaxAge = std::min(config_.ttl, remainingMaxLifetime);
        // Prevent integer-second truncation from emitting Max-Age=0 for live sessions.
        if (effectiveMaxAge >= std::chrono::seconds{1}) {
            const Clock::time_point candidate = detail::addSessionDuration(currentNow, effectiveMaxAge);
            if (session->tryExtendExpiry(expiresAt, candidate)) {
                if (outShouldEmitCookie != nullptr) {
                    *outShouldEmitCookie = true;
                }
                if (outMaxAgeSeconds != nullptr) {
                    *outMaxAgeSeconds =
                        std::chrono::duration_cast<std::chrono::seconds>(effectiveMaxAge).count();
                }
            }
        }
    }

    return session;
}

std::shared_ptr<Session> SessionManager::regenerateId(const std::shared_ptr<Session>& oldSession,
                                                      std::int64_t* outNewMaxAgeSeconds) {
    if (!oldSession || oldSession->isDestroyed()) {
        return nullptr;
    }

    const std::string& oldId = oldSession->id();
    if (storage_->get(oldId) != oldSession) {
        return nullptr;
    }

    const Clock::time_point currentNow = now();
    const Clock::time_point expiresAt = oldSession->expiresAt();
    const auto absDeadline =
        detail::addSessionDuration(oldSession->createdAt(), config_.maxLifetime);
    if (evictIfExpired(oldId, oldSession, currentNow, expiresAt, absDeadline)) {
        return nullptr;
    }

    // Reserve a slot for the replacement while the old ID is still usable.
    std::optional<std::string> newIdOpt = generateSessionId();
    if (!newIdOpt || *newIdOpt == oldId) {
        return nullptr;
    }
    const std::size_t targetShard = storage_->shardIndexFor(*newIdOpt);
    SlotReservation reservation(*this);
    if (!reservation.tryAcquire(targetShard, currentNow)) {
        return nullptr;
    }

    if (storage_->get(oldId) != oldSession || oldSession->isDestroyed()) {
        return nullptr;
    }
    const auto rotatedAt = now();
    if (evictIfExpired(oldId, oldSession, rotatedAt, oldSession->expiresAt(), absDeadline)) {
        return nullptr;
    }

    // A sweep or another retirement may have removed the old entry since the last
    // check. Only the caller that erases it can publish a replacement.
    if (!storage_->erase(oldId)) {
        return nullptr;
    }
    releaseSlot();

    // The old entry has been removed. Even a failed snapshot or insert now leaves
    // storage and quota consistent.
    std::optional<std::unordered_map<std::string, std::string>> copiedData;
    try {
        copiedData = oldSession->snapshotDataAndMarkDestroyed();
    } catch (...) {
        oldSession->markDestroyed();
        throw;
    }
    if (!copiedData) {
        return nullptr;
    }

    const auto newExpiresAt =
        detail::addSessionDuration(rotatedAt, std::min(config_.ttl, config_.maxLifetime));
    auto newSession = std::make_shared<Session>(
        std::move(*newIdOpt),
        rotatedAt,
        newExpiresAt,
        std::move(*copiedData),
        config_.maxSessionDataBytes);
    if (!storage_->put(newSession)) {
        return nullptr;
    }
    reservation.commit();

    if (outNewMaxAgeSeconds != nullptr) {
        *outNewMaxAgeSeconds = initialMaxAgeSeconds();
    }
    return newSession;
}

bool SessionManager::destroySession(const std::shared_ptr<Session>& session) {
    if (!session) {
        return false;
    }
    const bool markedNow = session->markDestroyed();
    bool erased = false;
    {
        InFlightGuard guard(*this);
        erased = storage_->erase(session->id());
        if (erased) {
            releaseSlot();
        }
    }
    return markedNow || erased;
}

std::size_t SessionManager::sweepShard(std::size_t shardIdx,
                                       Clock::time_point currentNow,
                                       std::size_t maxEvict) {
    InFlightGuard guard(*this);
    const std::size_t evicted =
        storage_->sweepShard(shardIdx, currentNow, maxEvict, config_.maxLifetime);
    releaseSlots(evicted);
    return evicted;
}

std::size_t SessionManager::sweepNextShards(Clock::time_point currentNow, std::size_t count) {
    const std::size_t numShards = storage_->shardCount();
    if (numShards == 0 || count == 0) {
        return 0;
    }
    const std::size_t toSweep = std::min(count, numShards);
    const std::size_t startIdx =
        sweepCursor_.fetch_add(toSweep, std::memory_order_relaxed) % numShards;
    std::size_t totalEvicted = 0;
    for (std::size_t i = 0; i < toSweep; ++i) {
        totalEvicted +=
            sweepShard((startIdx + i) % numShards, currentNow, config_.maxEvictPerShard);
    }
    return totalEvicted;
}

std::size_t SessionManager::activeSessions() const noexcept {
    reconcileQuotaFromStorage();
    return std::max(activeSessions_.load(std::memory_order_acquire),
                    storage_->activeSessions());
}

} // namespace httpserver

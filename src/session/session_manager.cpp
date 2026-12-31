#include "httpserver/session/session_manager.h"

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

bool SessionManager::tryReserveSlotCas() noexcept {
    std::size_t current = activeSessions_.load(std::memory_order_acquire);
    while (current < config_.maxSessions) {
        if (activeSessions_.compare_exchange_weak(
                current, current + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

bool SessionManager::tryReserveSlot(std::size_t targetShard, Clock::time_point currentNow) {
    if (tryReserveSlotCas()) {
        return true;
    }
    // Cap reached: sweep target shard once and retry CAS once.
    (void)sweepShard(targetShard, currentNow, config_.maxEvictPerShard);
    return tryReserveSlotCas();
}

void SessionManager::releaseSlot() noexcept {
    activeSessions_.fetch_sub(1, std::memory_order_acq_rel);
}

void SessionManager::releaseSlots(std::size_t count) noexcept {
    if (count > 0) {
        activeSessions_.fetch_sub(count, std::memory_order_acq_rel);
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
    if (!tryReserveSlot(targetShard, currentNow)) {
        return nullptr;
    }

    const Clock::time_point expiresAt =
        currentNow + std::min(config_.ttl, config_.maxLifetime);
    auto session = std::make_shared<Session>(std::move(*idOpt), currentNow, expiresAt);

    bool inserted = false;
    try {
        inserted = storage_->put(session);
    } catch (...) {
        releaseSlot();
        throw;
    }
    if (!inserted) {
        releaseSlot();
        return nullptr;
    }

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
    const Clock::time_point absDeadline = session->createdAt() + config_.maxLifetime;

    if (evictIfExpired(id, session, currentNow, expiresAt, absDeadline)) {
        return nullptr;
    }

    const auto remaining = expiresAt - currentNow;
    if (remaining < config_.ttl / 2) {
        const auto remainingMaxLifetime =
            std::chrono::duration_cast<std::chrono::milliseconds>(absDeadline - currentNow);
        const auto effectiveMaxAge = std::min(config_.ttl, remainingMaxLifetime);
        // Prevent integer-second truncation from emitting Max-Age=0 for live sessions.
        if (effectiveMaxAge >= std::chrono::seconds{1}) {
            const Clock::time_point candidate = currentNow + effectiveMaxAge;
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

    // 0. Validate storage membership and expiration before reserving quota (no nested locks).
    const std::string& oldId = oldSession->id();
    if (storage_->get(oldId) != oldSession) {
        return nullptr;
    }

    const Clock::time_point currentNow = now();
    const Clock::time_point expiresAt = oldSession->expiresAt();
    const Clock::time_point absDeadline = oldSession->createdAt() + config_.maxLifetime;
    if (evictIfExpired(oldId, oldSession, currentNow, expiresAt, absDeadline)) {
        return nullptr;
    }

    // 1. Generate new ID and reserve quota FIRST (without locking oldSession).
    //    If capacity is full, return nullptr leaving oldSession untouched.
    std::optional<std::string> newIdOpt = generateSessionId();
    if (!newIdOpt) {
        return nullptr;
    }
    const std::size_t targetShard = storage_->shardIndexFor(*newIdOpt);
    if (!tryReserveSlot(targetShard, currentNow)) {
        return nullptr;
    }

    // RAII guard ensures the newly reserved quota slot is rolled back on any throw
    // (including OOM while copying session data in step 2) or early return before put() succeeds.
    struct SlotGuard {
        SessionManager* self;
        bool active = true;
        void dismiss() noexcept { active = false; }
        ~SlotGuard() {
            if (active) {
                self->releaseSlot();
            }
        }
    } newSlotGuard{this};

    // 2. Lock ONLY oldSession to verify !destroyed_, snapshot data, and mark destroyed.
    auto copiedData = oldSession->snapshotDataAndMarkDestroyed();
    if (!copiedData) {
        return nullptr;
    }

    // 3. With oldSession lock released, create new Session resetting createdAt/expiresAt.
    //    Once oldSession is marked destroyed, any failure erases the destroyed old entry
    //    (releasing its slot iff erased) while newSlotGuard rolls back the new slot.
    auto eraseDestroyedOldBestEffort = [this, &oldId]() noexcept {
        try {
            if (storage_->erase(oldId)) {
                releaseSlot();
            }
        } catch (...) {
            // Preserve the original failure/exception; newSlotGuard still releases the new slot.
        }
    };

    bool inserted = false;
    std::shared_ptr<Session> newSession;
    try {
        const Clock::time_point newExpiresAt =
            currentNow + std::min(config_.ttl, config_.maxLifetime);
        newSession = std::make_shared<Session>(
            std::move(*newIdOpt), currentNow, newExpiresAt, std::move(*copiedData));
        inserted = storage_->put(newSession);
    } catch (...) {
        eraseDestroyedOldBestEffort();
        throw;
    }
    if (!inserted) {
        eraseDestroyedOldBestEffort();
        return nullptr;
    }
    newSlotGuard.dismiss();

    // 4. Erase old ID and release old quota iff erased.
    if (storage_->erase(oldId)) {
        releaseSlot();
    }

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
    const bool erased = storage_->erase(session->id());
    if (erased) {
        releaseSlot();
    }
    return markedNow || erased;
}

std::size_t SessionManager::sweepShard(std::size_t shardIdx,
                                       Clock::time_point currentNow,
                                       std::size_t maxEvict) {
    const std::size_t evicted = storage_->sweepShard(shardIdx, currentNow, maxEvict);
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
    return activeSessions_.load(std::memory_order_acquire);
}

} // namespace httpserver

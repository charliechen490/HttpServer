#pragma once

#include "httpserver/session/cookie.h"
#include "httpserver/session/session.h"
#include "httpserver/session/session_storage.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace httpserver {

struct SessionConfig {
    using Clock = Session::Clock;
    using ClockFn = std::function<Clock::time_point()>;

    std::chrono::milliseconds ttl{std::chrono::hours{1}};
    std::chrono::milliseconds maxLifetime{std::chrono::hours{24}};
    std::size_t maxSessions = 100000;
    std::size_t maxSessionDataBytes = Session::kDefaultMaxDataBytes;
    std::size_t sweepShardsPerSecond = 4;
    std::size_t maxEvictPerShard = 256;
    CookieConfig cookie{};
    // Optional time source for session expiry, defaulting to steady_clock::now.
    // Must support concurrent calls. If it throws on the Main Loop, that sweep is skipped.
    ClockFn clock;
};

// High-concurrency thread-safe session manager:
// - OpenSSL 3 RAND_priv_bytes(32) CSPRNG session IDs (64 lowercase hex chars).
// - Atomic CAS activeSessions_ reservation capped at maxSessions (with 1-shot target-shard sweep retry).
// - Lock-free steady_clock atomic sliding renewal gated by CAS when remaining < ttl / 2.
// - Non-nested lock ordering across create, get, regenerateId, and destroy.
class SessionManager {
public:
    using Clock = Session::Clock;

    static bool validateConfig(const SessionConfig& config, std::string* errorOut = nullptr);

    // Generates a 64-character lowercase hex session ID using OpenSSL 3 RAND_priv_bytes(32).
    // Returns std::nullopt if the CSPRNG fails (never falls back to non-CSPRNG).
    static std::optional<std::string> generateSessionId();

    // Finish all external storage mutations before construction so the initial quota
    // count reflects existing entries. While managed, all storage inserts, erases,
    // and evictions must go through this instance to keep the quota count accurate.
    explicit SessionManager(SessionConfig config = {},
                            std::shared_ptr<SessionStorage> storage = nullptr);

    SessionManager(const SessionManager&) = delete;
    SessionManager& operator=(const SessionManager&) = delete;

    bool validateConfig(std::string* errorOut = nullptr) const;
    const SessionConfig& config() const noexcept { return config_; }
    const CookieConfig& cookieConfig() const noexcept { return config_.cookie; }

    Clock::time_point now() const;

    // Creates a new session, reserving a quota slot atomically.
    // Returns nullptr if maxSessions is still full after sweeping the target shard once,
    // or if CSPRNG / storage insert fails (reservation is rolled back on failure).
    std::shared_ptr<Session> createSession(std::int64_t* outMaxAgeSeconds = nullptr);

    // Validates id format before touching any shard lock. Loads live session, performs
    // ABA-safe lazy eviction if expired, and performs CAS-gated sliding renewal when
    // remaining lifetime < ttl / 2 and effective remaining Max-Age >= 1s.
    std::shared_ptr<Session> getSession(const std::string& id,
                                        bool* outShouldEmitCookie = nullptr,
                                        std::int64_t* outMaxAgeSeconds = nullptr);

    // Rotates a live stored session without nested locks. Reserves a replacement slot
    // before revalidating and removing the old entry. At capacity the old session
    // remains usable. After erasure, snapshots and destroys the old session, then
    // inserts the replacement with fresh timestamps. A failed insertion releases
    // the reservation and leaves the old ID retired.
    std::shared_ptr<Session> regenerateId(const std::shared_ptr<Session>& oldSession,
                                          std::int64_t* outNewMaxAgeSeconds = nullptr);

    // Marks session destroyed under its mutex, releases lock, erases from storage,
    // and releases quota iff erased.
    bool destroySession(const std::shared_ptr<Session>& session);

    // Sweeps a single shard for expired sessions up to maxEvict and adjusts activeSessions_.
    std::size_t sweepShard(std::size_t shardIdx, Clock::time_point now, std::size_t maxEvict);

    // Advances the round-robin shard cursor and sweeps `count` shards honoring maxEvictPerShard.
    std::size_t sweepNextShards(Clock::time_point now, std::size_t count);

    // Counts occupied quota slots, including in-flight reservations before insertion.
    std::size_t activeSessions() const noexcept;
    std::size_t shardCount() const noexcept { return storage_->shardCount(); }

private:
    class InFlightGuard;
    class SlotReservation;

    bool tryReserveSlotCas() noexcept;
    void releaseSlot() const noexcept;
    void releaseSlots(std::size_t count) const noexcept;
    void reconcileQuotaFromStorage() const noexcept;
    bool evictIfExpired(const std::string& id,
                        const std::shared_ptr<Session>& session,
                        Clock::time_point currentNow,
                        Clock::time_point expiresAt,
                        Clock::time_point absDeadline);
    std::int64_t initialMaxAgeSeconds() const noexcept;

    SessionConfig config_;
    std::shared_ptr<SessionStorage> storage_;
    // Quota reservation counter: intentionally separate from storage's entry
    // count because it also includes in-flight pre-insert reservations.
    // Guarded by saturating decrements, storage-count flooring, and quiescent
    // reconciliation so unexpected external storage mutations never underflow
    // or permanently drift quota.
    mutable std::atomic<std::size_t> activeSessions_;
    mutable std::atomic<bool> reconciling_{false};
    std::atomic<std::size_t> inFlightOps_{0};
    std::atomic<std::uint64_t> opSeq_{0};
    std::atomic<std::size_t> sweepCursor_{0};
};

} // namespace httpserver

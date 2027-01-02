#pragma once

#include "httpserver/session/session.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace httpserver {

// Pure behavioral session storage interface.
// Exposes zero locking or internal sharding container details.
class SessionStorage {
public:
    virtual ~SessionStorage() = default;

    // Returns the stored Session if present, or nullptr.
    virtual std::shared_ptr<Session> get(const std::string& id) const = 0;

    // Insert-only (try_emplace semantics). Never overwrites an existing entry.
    // Returns true iff a new entry was inserted.
    virtual bool put(std::shared_ptr<Session> session) = 0;

    // Erases the entry with the given id. Returns true iff an entry was erased.
    virtual bool erase(const std::string& id) = 0;

    // ABA-safe double-checked lazy eviction: removes entry iff it still points
    // to expected AND is expired as of now (idle expiresAt, or optional
    // absolute maxLifetime measured from createdAt). Returns true iff evicted.
    virtual bool removeIfSameAndExpired(
        const std::string& id,
        const std::shared_ptr<Session>& expected,
        Session::Clock::time_point now,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) = 0;

    // Evicts up to maxEvict expired entries from the specified shard
    // (idle expiresAt, or optional absolute maxLifetime measured from createdAt).
    // Returns the exact number of evicted entries.
    virtual std::size_t sweepShard(
        std::size_t shardIdx,
        Session::Clock::time_point now,
        std::size_t maxEvict,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) = 0;

    virtual std::size_t shardIndexFor(const std::string& id) const noexcept = 0;
    virtual std::size_t shardCount() const noexcept = 0;

    // Counts stored entries, including expired entries awaiting removal.
    // The count is exact once in-flight storage mutations have completed.
    virtual std::size_t activeSessions() const noexcept = 0;
};

// 64-shard cache-line-aligned in-memory SessionStorage.
//
// Strict lock discipline: never holds a shard lock while acquiring a Session
// mutex, and never reads Session::isDestroyed() under a shard lock. Expiry
// checks read only the lock-free atomic expiresAt() timestamp.
class MemorySessionStorage final : public SessionStorage {
public:
    static constexpr std::size_t kShardCount = 64;

    MemorySessionStorage() = default;
    MemorySessionStorage(const MemorySessionStorage&) = delete;
    MemorySessionStorage& operator=(const MemorySessionStorage&) = delete;

    std::shared_ptr<Session> get(const std::string& id) const override;
    bool put(std::shared_ptr<Session> session) override;
    bool erase(const std::string& id) override;
    bool removeIfSameAndExpired(
        const std::string& id,
        const std::shared_ptr<Session>& expected,
        Session::Clock::time_point now,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override;
    std::size_t sweepShard(
        std::size_t shardIdx,
        Session::Clock::time_point now,
        std::size_t maxEvict,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override;

    std::size_t shardIndexFor(const std::string& id) const noexcept override;
    std::size_t shardCount() const noexcept override { return kShardCount; }
    std::size_t activeSessions() const noexcept override;

private:
    struct alignas(64) Shard {
        mutable std::shared_mutex mutex;
        std::unordered_map<std::string, std::shared_ptr<Session>> sessions;
    };

    static_assert(alignof(Shard) >= 64, "Session shard must be cache-line aligned");
    static_assert(sizeof(Shard) % 64 == 0, "Session shard size must be multiple of 64 bytes");

    std::array<Shard, kShardCount> shards_{};
    // Tracks actual entries currently stored across shards. Intentionally
    // separate from SessionManager::activeSessions_, which also counts
    // in-flight pre-insert quota reservations before put() completes.
    std::atomic<std::size_t> activeSessions_{0};
};

} // namespace httpserver

#include "httpserver/session/session_storage.h"

#include "session/session_time.h"

#include <functional>
#include <mutex>
#include <string_view>

namespace httpserver {
namespace {

bool isSessionExpired(const Session& session,
                      Session::Clock::time_point now,
                      std::optional<std::chrono::milliseconds> maxLifetime) noexcept {
    if (now >= session.expiresAt()) {
        return true;
    }
    return maxLifetime.has_value() &&
           now >= detail::addSessionDuration(session.createdAt(), *maxLifetime);
}

} // namespace

std::size_t MemorySessionStorage::shardIndexFor(const std::string& id) const noexcept {
    return std::hash<std::string_view>{}(id) & (kShardCount - 1);
}

std::shared_ptr<Session> MemorySessionStorage::get(const std::string& id) const {
    const Shard& shard = shards_[shardIndexFor(id)];
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    const auto it = shard.sessions.find(id);
    if (it == shard.sessions.end()) {
        return nullptr;
    }
    // Copy shared_ptr and release shard lock immediately (never nest Session mutex).
    return it->second;
}

bool MemorySessionStorage::put(std::shared_ptr<Session> session) {
    if (!session) {
        return false;
    }
    Shard& shard = shards_[shardIndexFor(session->id())];
    bool inserted = false;
    {
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        const auto [it, ok] = shard.sessions.try_emplace(session->id(), std::move(session));
        (void)it;
        inserted = ok;
    }
    if (inserted) {
        activeSessions_.fetch_add(1, std::memory_order_acq_rel);
    }
    return inserted;
}

bool MemorySessionStorage::erase(const std::string& id) {
    Shard& shard = shards_[shardIndexFor(id)];
    bool erased = false;
    {
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        erased = shard.sessions.erase(id) > 0;
    }
    if (erased) {
        activeSessions_.fetch_sub(1, std::memory_order_acq_rel);
    }
    return erased;
}

bool MemorySessionStorage::removeIfSameAndExpired(
    const std::string& id,
    const std::shared_ptr<Session>& expected,
    Session::Clock::time_point now,
    std::optional<std::chrono::milliseconds> maxLifetime) {
    if (!expected) {
        return false;
    }
    Shard& shard = shards_[shardIndexFor(id)];
    bool evicted = false;
    {
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        const auto it = shard.sessions.find(id);
        if (it != shard.sessions.end() && it->second == expected) {
            if (isSessionExpired(*it->second, now, maxLifetime)) {
                shard.sessions.erase(it);
                evicted = true;
            }
        }
    }
    if (evicted) {
        activeSessions_.fetch_sub(1, std::memory_order_acq_rel);
    }
    return evicted;
}

std::size_t MemorySessionStorage::sweepShard(
    std::size_t shardIdx,
    Session::Clock::time_point now,
    std::size_t maxEvict,
    std::optional<std::chrono::milliseconds> maxLifetime) {
    if (shardIdx >= kShardCount || maxEvict == 0) {
        return 0;
    }
    Shard& shard = shards_[shardIdx];
    std::size_t evicted = 0;
    {
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        for (auto it = shard.sessions.begin(); it != shard.sessions.end() && evicted < maxEvict;) {
            if (isSessionExpired(*it->second, now, maxLifetime)) {
                it = shard.sessions.erase(it);
                ++evicted;
            } else {
                ++it;
            }
        }
    }
    if (evicted > 0) {
        activeSessions_.fetch_sub(evicted, std::memory_order_acq_rel);
    }
    return evicted;
}

std::size_t MemorySessionStorage::activeSessions() const noexcept {
    return activeSessions_.load(std::memory_order_acquire);
}

} // namespace httpserver

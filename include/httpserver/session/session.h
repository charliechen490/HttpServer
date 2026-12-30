#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace httpserver {

// Thread-safe individual Session with immutable identity/creation time,
// lock-free atomic millisecond expiry timestamp, and an internal mutex
// guarding key-value data and the destroyed flag.
//
// Strict lock discipline: callers MUST NEVER hold a SessionStorage shard lock
// while calling any locking method on Session, or vice versa.
class Session {
public:
    using Clock = std::chrono::steady_clock;

    Session(std::string id,
            Clock::time_point createdAt,
            Clock::time_point expiresAt,
            std::unordered_map<std::string, std::string> initialData = {});

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    const std::string& id() const noexcept { return id_; }
    Clock::time_point createdAt() const noexcept { return createdAt_; }
    Clock::time_point expiresAt() const noexcept;

    // Atomically extends expiresAtMs_ via CAS only if current value equals
    // expected (at ms granularity) and newExpiry > expected.
    bool tryExtendExpiry(Clock::time_point expected, Clock::time_point newExpiry) noexcept;

    std::optional<std::string> get(const std::string& key) const;
    bool set(std::string key, std::string value);
    bool remove(const std::string& key);
    bool clear();

    bool isDestroyed() const noexcept;
    bool markDestroyed() noexcept;

    // Copies data and marks this Session destroyed atomically under the single
    // Session mutex (without leaking the lock). Returns std::nullopt if already destroyed.
    std::optional<std::unordered_map<std::string, std::string>> snapshotDataAndMarkDestroyed();

    // Returns a copy of current key-value data under the Session mutex.
    std::unordered_map<std::string, std::string> snapshotData() const;

private:
    static std::int64_t toMs(Clock::time_point tp) noexcept;
    static Clock::time_point fromMs(std::int64_t ms) noexcept;

    const std::string id_;
    const Clock::time_point createdAt_;
    std::atomic<std::int64_t> expiresAtMs_;

    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::string> data_;
    bool destroyed_ = false;
};

} // namespace httpserver

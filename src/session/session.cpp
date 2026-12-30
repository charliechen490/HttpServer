#include "httpserver/session/session.h"

#include <utility>

namespace httpserver {

Session::Session(std::string id,
                 Clock::time_point createdAt,
                 Clock::time_point expiresAt,
                 std::unordered_map<std::string, std::string> initialData)
    : id_(std::move(id)),
      createdAt_(createdAt),
      expiresAtMs_(toMs(expiresAt)),
      data_(std::move(initialData)) {}

std::int64_t Session::toMs(Clock::time_point tp) noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

Session::Clock::time_point Session::fromMs(std::int64_t ms) noexcept {
    return Clock::time_point(std::chrono::milliseconds(ms));
}

Session::Clock::time_point Session::expiresAt() const noexcept {
    return fromMs(expiresAtMs_.load(std::memory_order_acquire));
}

bool Session::tryExtendExpiry(Clock::time_point expected, Clock::time_point newExpiry) noexcept {
    std::int64_t expectedMs = toMs(expected);
    const std::int64_t newMs = toMs(newExpiry);
    if (newMs <= expectedMs) {
        return false;
    }
    return expiresAtMs_.compare_exchange_strong(
        expectedMs, newMs, std::memory_order_acq_rel, std::memory_order_acquire);
}

std::optional<std::string> Session::get(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return std::nullopt;
    }
    const auto it = data_.find(key);
    if (it == data_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool Session::set(std::string key, std::string value) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    data_[std::move(key)] = std::move(value);
    return true;
}

bool Session::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    data_.erase(key);
    return true;
}

bool Session::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    data_.clear();
    return true;
}

bool Session::isDestroyed() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return destroyed_;
}

bool Session::markDestroyed() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    destroyed_ = true;
    return true;
}

std::optional<std::unordered_map<std::string, std::string>> Session::snapshotDataAndMarkDestroyed() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return std::nullopt;
    }
    std::unordered_map<std::string, std::string> copy = data_;
    destroyed_ = true;
    return copy;
}

std::unordered_map<std::string, std::string> Session::snapshotData() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return data_;
}

} // namespace httpserver

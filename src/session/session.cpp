#include "httpserver/session/session.h"

#include <limits>
#include <utility>

namespace httpserver {

Session::Session(std::string id,
                 Clock::time_point createdAt,
                 Clock::time_point expiresAt,
                 std::unordered_map<std::string, std::string> initialData,
                 std::size_t maxDataBytes)
    : id_(std::move(id)),
      createdAt_(createdAt),
      maxDataBytes_(maxDataBytes),
      expiresAtMs_(toMs(expiresAt)),
      data_(std::move(initialData)) {
    constexpr std::size_t kMaxSize = std::numeric_limits<std::size_t>::max();
    for (const auto& [k, v] : data_) {
        const std::size_t entryBytes =
            (k.size() > kMaxSize - v.size()) ? kMaxSize : (k.size() + v.size());
        dataBytes_ =
            (dataBytes_ > kMaxSize - entryBytes) ? kMaxSize : (dataBytes_ + entryBytes);
    }
}

std::int64_t Session::toMs(Clock::time_point tp) noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

Session::Clock::time_point Session::fromMs(std::int64_t ms) noexcept {
    return Clock::time_point(std::chrono::milliseconds(ms));
}

Session::Clock::time_point Session::expiresAt() const noexcept {
    return fromMs(expiresAtMs_.load(std::memory_order_acquire));
}

std::size_t Session::dataBytes() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return dataBytes_;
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
    const auto it = data_.find(key);
    if (it != data_.end()) {
        const std::size_t baseBytes =
            (dataBytes_ >= it->second.size()) ? (dataBytes_ - it->second.size()) : 0;
        if (value.size() > maxDataBytes_ || baseBytes > maxDataBytes_ - value.size()) {
            return false;
        }
        it->second = std::move(value);
        dataBytes_ = baseBytes + it->second.size();
        return true;
    }

    if (key.size() > maxDataBytes_ || value.size() > maxDataBytes_ - key.size() ||
        dataBytes_ > maxDataBytes_ - key.size() - value.size()) {
        return false;
    }
    const std::size_t added = key.size() + value.size();
    data_.emplace(std::move(key), std::move(value));
    dataBytes_ += added;
    return true;
}

bool Session::remove(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    const auto it = data_.find(key);
    if (it != data_.end()) {
        const std::size_t removed = it->first.size() + it->second.size();
        dataBytes_ = (dataBytes_ >= removed) ? (dataBytes_ - removed) : 0;
        data_.erase(it);
    }
    return true;
}

bool Session::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return false;
    }
    data_.clear();
    dataBytes_ = 0;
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
    data_.clear();
    dataBytes_ = 0;
    return true;
}

std::optional<std::unordered_map<std::string, std::string>> Session::snapshotDataAndMarkDestroyed() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return std::nullopt;
    }
    std::unordered_map<std::string, std::string> moved = std::move(data_);
    data_.clear();
    dataBytes_ = 0;
    destroyed_ = true;
    return moved;
}

std::unordered_map<std::string, std::string> Session::snapshotData() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
        return {};
    }
    return data_;
}

} // namespace httpserver

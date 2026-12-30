#include "httpserver/http/request_context.h"

#include <algorithm>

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

} // namespace httpserver

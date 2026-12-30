#include "httpserver/http/header_map.h"

#include "http/ascii_utils.h"

#include <algorithm>

namespace httpserver {

bool HeaderMap::isValidHeaderName(std::string_view name) noexcept {
    return detail::isToken(name);
}

bool HeaderMap::isValidHeaderValue(std::string_view value) noexcept {
    for (const char ch : value) {
        const unsigned char u = detail::toUnsigned(ch);
        if (u == 0x7F || (u < 0x20 && u != '\t')) {
            return false;
        }
    }
    return true;
}

bool HeaderMap::set(std::string_view name, std::string_view value) {
    if (!isValidHeaderName(name) || !isValidHeaderValue(value)) {
        return false;
    }
    std::string lowerName = detail::toAsciiLower(name);
    bool replaced = false;
    auto writeIt = entries_.begin();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->first == lowerName) {
            if (!replaced) {
                it->second.assign(value.data(), value.size());
                if (writeIt != it) {
                    *writeIt = std::move(*it);
                }
                ++writeIt;
                replaced = true;
            }
            continue;
        }
        if (writeIt != it) {
            *writeIt = std::move(*it);
        }
        ++writeIt;
    }
    entries_.erase(writeIt, entries_.end());
    if (!replaced) {
        entries_.emplace_back(std::move(lowerName), std::string(value));
    }
    return true;
}

bool HeaderMap::add(std::string_view name, std::string_view value) {
    if (!isValidHeaderName(name) || !isValidHeaderValue(value)) {
        return false;
    }
    entries_.emplace_back(detail::toAsciiLower(name), std::string(value));
    return true;
}

std::optional<std::string_view> HeaderMap::get(std::string_view name) const noexcept {
    for (const auto& entry : entries_) {
        if (detail::equalsAsciiIgnoreCase(entry.first, name)) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> HeaderMap::getAll(std::string_view name) const {
    std::vector<std::string_view> values;
    for (const auto& entry : entries_) {
        if (detail::equalsAsciiIgnoreCase(entry.first, name)) {
            values.emplace_back(entry.second);
        }
    }
    return values;
}

bool HeaderMap::has(std::string_view name) const noexcept {
    return get(name).has_value();
}

void HeaderMap::remove(std::string_view name) noexcept {
    auto newEnd = std::remove_if(entries_.begin(), entries_.end(), [name](const Entry& entry) {
        return detail::equalsAsciiIgnoreCase(entry.first, name);
    });
    entries_.erase(newEnd, entries_.end());
}

void HeaderMap::addNormalizedUnchecked(std::string lowerName, std::string value) {
    entries_.emplace_back(std::move(lowerName), std::move(value));
}

} // namespace httpserver

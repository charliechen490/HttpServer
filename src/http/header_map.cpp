#include "httpserver/http/header_map.h"

#include "http/ascii_utils.h"

#include <algorithm>
#include <cstdint>

namespace httpserver {
namespace {

constexpr std::uint32_t kBitHost = 1U << 0;
constexpr std::uint32_t kBitOrigin = 1U << 1;
constexpr std::uint32_t kBitCookie = 1U << 2;
constexpr std::uint32_t kBitExpect = 1U << 3;
constexpr std::uint32_t kBitConnection = 1U << 4;
constexpr std::uint32_t kBitUserAgent = 1U << 5;
constexpr std::uint32_t kBitIfNoneMatch = 1U << 6;
constexpr std::uint32_t kBitContentLength = 1U << 7;
constexpr std::uint32_t kBitTransferEncoding = 1U << 8;
constexpr std::uint32_t kBitAccessControlRequestMethod = 1U << 9;
constexpr std::uint32_t kBitAccessControlRequestHeaders = 1U << 10;

// Maps an already ASCII-lowercased header name to its presence bit (0 if untracked).
std::uint32_t knownHeaderBitLower(std::string_view lowerName) noexcept {
    switch (lowerName.size()) {
        case 4:
            return (lowerName == "host") ? kBitHost : 0U;
        case 6:
            switch (lowerName[0]) {
                case 'o':
                    return (lowerName == "origin") ? kBitOrigin : 0U;
                case 'c':
                    return (lowerName == "cookie") ? kBitCookie : 0U;
                case 'e':
                    return (lowerName == "expect") ? kBitExpect : 0U;
                default:
                    return 0U;
            }
        case 10:
            switch (lowerName[0]) {
                case 'c':
                    return (lowerName == "connection") ? kBitConnection : 0U;
                case 'u':
                    return (lowerName == "user-agent") ? kBitUserAgent : 0U;
                default:
                    return 0U;
            }
        case 13:
            return (lowerName == "if-none-match") ? kBitIfNoneMatch : 0U;
        case 14:
            return (lowerName == "content-length") ? kBitContentLength : 0U;
        case 17:
            return (lowerName == "transfer-encoding") ? kBitTransferEncoding : 0U;
        case 29:
            return (lowerName == "access-control-request-method")
                       ? kBitAccessControlRequestMethod
                       : 0U;
        case 30:
            return (lowerName == "access-control-request-headers")
                       ? kBitAccessControlRequestHeaders
                       : 0U;
        default:
            return 0U;
    }
}

// Maps a potentially mixed-case ASCII header name to its presence bit (0 if untracked).
std::uint32_t knownHeaderBitIgnoreCase(std::string_view name) noexcept {
    switch (name.size()) {
        case 4:
            return detail::equalsAsciiIgnoreCase(name, "host") ? kBitHost : 0U;
        case 6:
            switch (detail::toAsciiLowerChar(name[0])) {
                case 'o':
                    return detail::equalsAsciiIgnoreCase(name, "origin") ? kBitOrigin : 0U;
                case 'c':
                    return detail::equalsAsciiIgnoreCase(name, "cookie") ? kBitCookie : 0U;
                case 'e':
                    return detail::equalsAsciiIgnoreCase(name, "expect") ? kBitExpect : 0U;
                default:
                    return 0U;
            }
        case 10:
            switch (detail::toAsciiLowerChar(name[0])) {
                case 'c':
                    return detail::equalsAsciiIgnoreCase(name, "connection") ? kBitConnection : 0U;
                case 'u':
                    return detail::equalsAsciiIgnoreCase(name, "user-agent") ? kBitUserAgent : 0U;
                default:
                    return 0U;
            }
        case 13:
            return detail::equalsAsciiIgnoreCase(name, "if-none-match") ? kBitIfNoneMatch : 0U;
        case 14:
            return detail::equalsAsciiIgnoreCase(name, "content-length") ? kBitContentLength : 0U;
        case 17:
            return detail::equalsAsciiIgnoreCase(name, "transfer-encoding") ? kBitTransferEncoding
                                                                            : 0U;
        case 29:
            return detail::equalsAsciiIgnoreCase(name, "access-control-request-method")
                       ? kBitAccessControlRequestMethod
                       : 0U;
        case 30:
            return detail::equalsAsciiIgnoreCase(name, "access-control-request-headers")
                       ? kBitAccessControlRequestHeaders
                       : 0U;
        default:
            return 0U;
    }
}

} // namespace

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
    const std::uint32_t bit = knownHeaderBitLower(lowerName);
    if (bit != 0U && (knownHeaderMask_ & bit) == 0U) {
        entries_.emplace_back(std::move(lowerName), std::string(value));
        knownHeaderMask_ |= bit;
        return true;
    }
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
    knownHeaderMask_ |= bit;
    return true;
}

bool HeaderMap::add(std::string_view name, std::string_view value) {
    if (!isValidHeaderName(name) || !isValidHeaderValue(value)) {
        return false;
    }
    std::string lowerName = detail::toAsciiLower(name);
    const std::uint32_t bit = knownHeaderBitLower(lowerName);
    entries_.emplace_back(std::move(lowerName), std::string(value));
    knownHeaderMask_ |= bit;
    return true;
}

std::optional<std::string_view> HeaderMap::get(std::string_view name) const noexcept {
    if (entries_.empty()) {
        return std::nullopt;
    }
    const std::uint32_t bit = knownHeaderBitIgnoreCase(name);
    if (bit != 0U && (knownHeaderMask_ & bit) == 0U) {
        return std::nullopt;
    }
    for (const auto& entry : entries_) {
        if (detail::equalsAsciiIgnoreCase(entry.first, name)) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> HeaderMap::getAll(std::string_view name) const {
    std::vector<std::string_view> values;
    if (entries_.empty()) {
        return values;
    }
    const std::uint32_t bit = knownHeaderBitIgnoreCase(name);
    if (bit != 0U && (knownHeaderMask_ & bit) == 0U) {
        return values;
    }
    for (const auto& entry : entries_) {
        if (detail::equalsAsciiIgnoreCase(entry.first, name)) {
            values.emplace_back(entry.second);
        }
    }
    return values;
}

bool HeaderMap::has(std::string_view name) const noexcept {
    if (entries_.empty()) {
        return false;
    }
    const std::uint32_t bit = knownHeaderBitIgnoreCase(name);
    if (bit != 0U) {
        return (knownHeaderMask_ & bit) != 0U;
    }
    return get(name).has_value();
}

void HeaderMap::remove(std::string_view name) noexcept {
    if (entries_.empty()) {
        return;
    }
    const std::uint32_t bit = knownHeaderBitIgnoreCase(name);
    if (bit != 0U && (knownHeaderMask_ & bit) == 0U) {
        return;
    }
    auto newEnd = std::remove_if(entries_.begin(), entries_.end(), [name](const Entry& entry) {
        return detail::equalsAsciiIgnoreCase(entry.first, name);
    });
    entries_.erase(newEnd, entries_.end());
    knownHeaderMask_ &= ~bit;
}

void HeaderMap::addNormalizedUnchecked(std::string lowerName, std::string value) {
    const std::uint32_t bit = knownHeaderBitLower(lowerName);
    entries_.emplace_back(std::move(lowerName), std::move(value));
    knownHeaderMask_ |= bit;
}

} // namespace httpserver

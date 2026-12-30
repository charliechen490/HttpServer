#include "httpserver/http/header_map.h"

#include <algorithm>

namespace httpserver {
namespace {

unsigned char toUnsigned(char ch) noexcept {
    return static_cast<unsigned char>(ch);
}

char toAsciiLowerChar(char ch) noexcept {
    const unsigned char u = toUnsigned(ch);
    if (u >= static_cast<unsigned char>('A') && u <= static_cast<unsigned char>('Z')) {
        return static_cast<char>(u + static_cast<unsigned char>('a' - 'A'));
    }
    return ch;
}

bool isTchar(char ch) noexcept {
    const unsigned char u = toUnsigned(ch);
    if ((u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z')) {
        return true;
    }
    switch (ch) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

bool equalsAsciiIgnoreCase(std::string_view lowerKey, std::string_view query) noexcept {
    if (lowerKey.size() != query.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lowerKey.size(); ++i) {
        if (lowerKey[i] != toAsciiLowerChar(query[i])) {
            return false;
        }
    }
    return true;
}

std::string toAsciiLowerString(std::string_view input) {
    std::string out;
    out.resize(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        out[i] = toAsciiLowerChar(input[i]);
    }
    return out;
}

} // namespace

bool HeaderMap::isValidHeaderName(std::string_view name) noexcept {
    if (name.empty()) {
        return false;
    }
    for (const char ch : name) {
        if (!isTchar(ch)) {
            return false;
        }
    }
    return true;
}

bool HeaderMap::isValidHeaderValue(std::string_view value) noexcept {
    for (const char ch : value) {
        const unsigned char u = toUnsigned(ch);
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
    std::string lowerName = toAsciiLowerString(name);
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
    entries_.emplace_back(toAsciiLowerString(name), std::string(value));
    return true;
}

std::optional<std::string_view> HeaderMap::get(std::string_view name) const noexcept {
    for (const auto& entry : entries_) {
        if (equalsAsciiIgnoreCase(entry.first, name)) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> HeaderMap::getAll(std::string_view name) const {
    std::vector<std::string_view> values;
    for (const auto& entry : entries_) {
        if (equalsAsciiIgnoreCase(entry.first, name)) {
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
        return equalsAsciiIgnoreCase(entry.first, name);
    });
    entries_.erase(newEnd, entries_.end());
}

void HeaderMap::addNormalizedUnchecked(std::string lowerName, std::string value) {
    entries_.emplace_back(std::move(lowerName), std::move(value));
}

} // namespace httpserver

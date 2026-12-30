#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace httpserver::detail {

inline unsigned char toUnsigned(char ch) noexcept {
    return static_cast<unsigned char>(ch);
}

inline char toAsciiLowerChar(char ch) noexcept {
    const unsigned char u = toUnsigned(ch);
    if (u >= static_cast<unsigned char>('A') && u <= static_cast<unsigned char>('Z')) {
        return static_cast<char>(u + static_cast<unsigned char>('a' - 'A'));
    }
    return ch;
}

inline std::string toAsciiLower(std::string_view input) {
    std::string out;
    out.resize(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        out[i] = toAsciiLowerChar(input[i]);
    }
    return out;
}

inline bool equalsAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (toAsciiLowerChar(a[i]) != toAsciiLowerChar(b[i])) {
            return false;
        }
    }
    return true;
}

// RFC 9110 §5.6.2 token character (tchar).
inline bool isTchar(char ch) noexcept {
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

inline bool isToken(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (!isTchar(ch)) {
            return false;
        }
    }
    return true;
}

} // namespace httpserver::detail

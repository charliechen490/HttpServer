#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>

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

inline int hexDigitValue(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

inline bool isAsciiHexDigit(char ch) noexcept {
    return hexDigitValue(ch) >= 0;
}

inline bool isAsciiDigit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

inline bool isOws(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

inline std::string_view trimOws(std::string_view sv) noexcept {
    while (!sv.empty() && isOws(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && isOws(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

inline std::string_view trimTrailingOws(std::string_view sv) noexcept {
    while (!sv.empty() && isOws(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

template <typename Fn>
void forEachCommaToken(std::string_view header, Fn&& fn) {
    std::size_t start = 0;
    while (start <= header.size()) {
        const std::size_t comma = header.find(',', start);
        const std::string_view token = trimOws(
            comma == std::string_view::npos ? header.substr(start)
                                            : header.substr(start, comma - start));
        fn(token);
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
}

template <typename HeaderRange,
          typename Fn,
          std::enable_if_t<!std::is_convertible_v<const HeaderRange&, std::string_view>, int> = 0>
void forEachCommaToken(const HeaderRange& headerValues, Fn&& fn) {
    for (std::string_view header : headerValues) {
        forEachCommaToken(header, fn);
    }
}

} // namespace httpserver::detail

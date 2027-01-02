#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>

namespace httpserver::detail {

// Thread-safe, allocation-free errno formatting supporting both GNU (char*)
// and XSI (int) strerror_r signatures.
inline bool tryFormatErrno(int err,
                           char* buf,
                           std::size_t len,
                           std::string_view& out) noexcept {
    if (buf == nullptr || len == 0) {
        out = {};
        return false;
    }
    buf[0] = '\0';
    const auto res = ::strerror_r(err, buf, len);
    if constexpr (std::is_pointer_v<std::decay_t<decltype(res)>>) {
        if (res != nullptr) {
            out = std::string_view(res);
            return true;
        }
        out = {};
        return false;
    } else {
        if (res == 0) {
            out = std::string_view(buf);
            return true;
        }
        out = {};
        return false;
    }
}

inline std::string_view formatErrno(int err, char* buf, std::size_t len) noexcept {
    if (buf == nullptr || len == 0) {
        return {};
    }
    std::string_view text;
    return tryFormatErrno(err, buf, len, text) ? text : std::string_view("unknown error");
}

inline std::string errnoToString(int err) {
    std::array<char, 256> buf{};
    std::string_view text;
    if (tryFormatErrno(err, buf.data(), buf.size(), text)) {
        return std::string(text);
    }
    return "errno " + std::to_string(err);
}

inline void setError(std::string* errorOut, std::string_view message) {
    if (errorOut != nullptr) {
        errorOut->assign(message);
    }
}

} // namespace httpserver::detail

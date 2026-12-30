#include "httpserver/http/url_codec.h"

namespace httpserver {
namespace {

int hexDigitValue(char ch) noexcept {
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

} // namespace

std::string decodeQueryComponent(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        const char ch = encoded[i];
        if (ch == '+') {
            out.push_back(' ');
            continue;
        }
        if (ch == '%' && i + 2 < encoded.size()) {
            const int hi = hexDigitValue(encoded[i + 1]);
            const int lo = hexDigitValue(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(ch);
    }
    return out;
}

QueryParamList parseQueryString(std::string_view rawQuery) {
    QueryParamList params;
    std::size_t start = 0;
    while (start < rawQuery.size()) {
        const std::size_t amp = rawQuery.find('&', start);
        const std::string_view segment =
            amp == std::string_view::npos ? rawQuery.substr(start)
                                          : rawQuery.substr(start, amp - start);
        if (!segment.empty()) {
            const std::size_t eq = segment.find('=');
            if (eq == std::string_view::npos) {
                params.emplace_back(decodeQueryComponent(segment), std::string{});
            } else {
                params.emplace_back(decodeQueryComponent(segment.substr(0, eq)),
                                    decodeQueryComponent(segment.substr(eq + 1)));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        start = amp + 1;
    }
    return params;
}

std::optional<std::string> decodePathPercent(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        const char ch = encoded[i];
        if (ch == '\0') {
            return std::nullopt;
        }
        if (ch == '%') {
            if (i + 2 >= encoded.size()) {
                return std::nullopt;
            }
            const int hi = hexDigitValue(encoded[i + 1]);
            const int lo = hexDigitValue(encoded[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            const unsigned int decoded = static_cast<unsigned int>((hi << 4) | lo);
            if (decoded == 0U) {
                return std::nullopt;
            }
            out.push_back(static_cast<char>(decoded));
            i += 2;
            continue;
        }
        out.push_back(ch);
    }
    return out;
}

} // namespace httpserver

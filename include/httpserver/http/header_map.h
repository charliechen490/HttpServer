#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver {

class HttpParser;

// Flat ASCII-lowercased header map preserving insertion order and supporting
// repeated header fields (e.g., Cookie, Set-Cookie).
class HeaderMap {
public:
    using Entry = std::pair<std::string, std::string>;
    using EntryList = std::vector<Entry>;

    HeaderMap() = default;
    HeaderMap(const HeaderMap&) = default;
    HeaderMap& operator=(const HeaderMap&) = default;
    HeaderMap(HeaderMap&& other) noexcept
        : entries_(std::move(other.entries_)),
          knownHeaderMask_(other.knownHeaderMask_) {
        other.knownHeaderMask_ = 0;
    }
    HeaderMap& operator=(HeaderMap&& other) noexcept {
        if (this != &other) {
            entries_ = std::move(other.entries_);
            knownHeaderMask_ = other.knownHeaderMask_;
            other.knownHeaderMask_ = 0;
        }
        return *this;
    }

    static bool isValidHeaderName(std::string_view name) noexcept;
    static bool isValidHeaderValue(std::string_view value) noexcept;

    [[nodiscard]] bool set(std::string_view name, std::string_view value);
    [[nodiscard]] bool add(std::string_view name, std::string_view value);

    std::optional<std::string_view> get(std::string_view name) const noexcept;
    std::vector<std::string_view> getAll(std::string_view name) const;
    bool has(std::string_view name) const noexcept;
    void remove(std::string_view name) noexcept;
    void clear() noexcept {
        entries_.clear();
        knownHeaderMask_ = 0;
    }

    std::size_t size() const noexcept { return entries_.size(); }
    bool empty() const noexcept { return entries_.empty(); }
    const EntryList& entries() const noexcept { return entries_; }

private:
    friend class HttpParser;

    void addNormalizedUnchecked(std::string lowerName, std::string value);

    EntryList entries_;
    std::uint32_t knownHeaderMask_ = 0;
};

} // namespace httpserver

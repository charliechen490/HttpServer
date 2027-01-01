#pragma once

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace httpserver::test_util {

class TempDir {
public:
    TempDir() {
        std::error_code ec;
        const auto parent = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }

        std::string pattern = (parent / "httpserver_test_XXXXXX").string();
        if (::mkdtemp(pattern.data()) == nullptr) {
            return;
        }

        try {
            path_ = pattern;
        } catch (...) {
            (void)::rmdir(pattern.c_str());
            throw;
        }
    }

    ~TempDir() noexcept {
        if (valid()) {
            try {
                std::error_code ec;
                std::filesystem::remove_all(path_, ec);
            } catch (const std::bad_alloc&) {
                // Cleanup is best effort if directory traversal runs out of memory.
            }
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    bool valid() const noexcept { return !path_.empty(); }
    const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] bool writeFile(const std::filesystem::path& relative,
                                 std::string_view content) const {
        if (content.size() > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
            return false;
        }
        const auto file = path_ / relative;
        std::filesystem::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.close();
        return out.good();
    }

private:
    std::filesystem::path path_;
};

} // namespace httpserver::test_util

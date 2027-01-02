#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

namespace httpserver {

struct ReadFdResult {
    std::size_t bytesRead = 0;
    bool eof = false;
    bool budgetZero = false;
    int err = 0;
};

// Contiguous byte buffer with reader/writer cursors and no fixed prepend area.
// Strictly distinguishes storage_.size() (addressable writable region) from
// storage_.capacity() (allocated heap buffer).
class Buffer {
public:
    static constexpr std::size_t kInitialSize = 4096;
    static constexpr std::size_t kShrinkThreshold = 65536;
    static constexpr std::size_t kReadvExtraBufSize = 65536;

    Buffer() noexcept = default;
    explicit Buffer(std::size_t initialSize);

    std::size_t readableBytes() const noexcept { return writerIndex_ - readerIndex_; }
    std::size_t writableBytes() const noexcept { return storage_.size() - writerIndex_; }
    std::size_t prependableBytes() const noexcept { return readerIndex_; }
    std::size_t capacity() const noexcept { return storage_.capacity(); }
    std::size_t size() const noexcept { return storage_.size(); }
    bool empty() const noexcept { return readerIndex_ == writerIndex_; }

    // Strictly temporary read-only borrow. Any mutating call on this Buffer
    // (append, retrieve, retrieveAll, ensureWritableBytes, readFd, swap)
    // immediately invalidates the returned string_view.
    std::string_view readableView() const noexcept;

    void append(const char* data, std::size_t len);
    void append(std::string_view data);

    void retrieve(std::size_t len) noexcept;
    void retrieveAll() noexcept;

    void ensureWritableBytes(std::size_t len);
    char* writableData() noexcept {
        return storage_.empty() ? nullptr : storage_.data() + writerIndex_;
    }
    void commitWrite(std::size_t len) noexcept;
    void swap(Buffer& other) noexcept;

    // Scatter-read from fd using a stack-allocated 64 KiB extra buffer.
    // Returns budgetZero=true immediately when maxBytes==0 without calling readv()
    // to avoid misreporting a zero-length read as EOF.
    ReadFdResult readFd(int fd, std::size_t maxBytes);

private:
    void maybeShrinkIfEmpty() noexcept;

    std::vector<char> storage_;
    std::size_t readerIndex_ = 0;
    std::size_t writerIndex_ = 0;
};

} // namespace httpserver

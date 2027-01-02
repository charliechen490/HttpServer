#include "httpserver/net/buffer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <sys/uio.h>

namespace httpserver {

Buffer::Buffer(std::size_t initialSize) : storage_(initialSize) {}

std::string_view Buffer::readableView() const noexcept {
    if (empty()) {
        return {};
    }
    return std::string_view(storage_.data() + readerIndex_, readableBytes());
}

void Buffer::append(const char* data, std::size_t len) {
    if (len == 0) {
        return;
    }
    ensureWritableBytes(len);
    std::memcpy(storage_.data() + writerIndex_, data, len);
    writerIndex_ += len;
}

void Buffer::append(std::string_view data) {
    append(data.data(), data.size());
}

void Buffer::retrieve(std::size_t len) noexcept {
    if (len >= readableBytes()) {
        retrieveAll();
        return;
    }
    readerIndex_ += len;
}

void Buffer::retrieveAll() noexcept {
    readerIndex_ = 0;
    writerIndex_ = 0;
    maybeShrinkIfEmpty();
}

void Buffer::ensureWritableBytes(std::size_t len) {
    if (writableBytes() >= len) {
        return;
    }

    const std::size_t readable = readableBytes();
    if (prependableBytes() + writableBytes() >= len) {
        if (readable > 0) {
            std::memmove(storage_.data(), storage_.data() + readerIndex_, readable);
        }
        readerIndex_ = 0;
        writerIndex_ = readable;
        return;
    }

    if (len > std::numeric_limits<std::size_t>::max() - readable) {
        throw std::bad_alloc();
    }
    const std::size_t needed = readable + len;
    const std::size_t currentSize = storage_.size();
    const std::size_t doubled =
        currentSize <= std::numeric_limits<std::size_t>::max() / 2
            ? currentSize * 2
            : std::numeric_limits<std::size_t>::max();
    const std::size_t newSize = std::max({needed, kInitialSize, doubled});

    if (readerIndex_ > 0 && readable > 0) {
        std::memmove(storage_.data(), storage_.data() + readerIndex_, readable);
    }
    readerIndex_ = 0;
    writerIndex_ = readable;
    storage_.resize(newSize);
}

void Buffer::commitWrite(std::size_t len) noexcept {
    writerIndex_ += std::min(len, writableBytes());
}

void Buffer::swap(Buffer& other) noexcept {
    storage_.swap(other.storage_);
    std::swap(readerIndex_, other.readerIndex_);
    std::swap(writerIndex_, other.writerIndex_);
}

void Buffer::maybeShrinkIfEmpty() noexcept {
    if (empty() && storage_.capacity() > kShrinkThreshold) {
        try {
            std::vector<char>(kInitialSize).swap(storage_);
            readerIndex_ = 0;
            writerIndex_ = 0;
        } catch (const std::bad_alloc&) {
            // Keep cleared existing storage rather than terminating under noexcept.
        }
    }
}

ReadFdResult Buffer::readFd(int fd, std::size_t maxBytes) {
    // Zero-budget guard: never invoke readv() with 0 total length, which would
    // return 0 and be misclassified as TCP EOF.
    if (maxBytes == 0) {
        return ReadFdResult{0, false, true, 0};
    }

    char extraBuf[kReadvExtraBufSize];
    const std::size_t stepBudget = std::min(maxBytes, sizeof(extraBuf));
    const std::size_t writable = writableBytes();
    const std::size_t vec0Len = std::min(writable, stepBudget);

    struct iovec vec[2]{};
    int iovCnt = 1;
    if (vec0Len == 0) {
        vec[0].iov_base = extraBuf;
        vec[0].iov_len = stepBudget;
        iovCnt = 1;
    } else if (vec0Len == stepBudget) {
        vec[0].iov_base = storage_.data() + writerIndex_;
        vec[0].iov_len = vec0Len;
        iovCnt = 1;
    } else {
        vec[0].iov_base = storage_.data() + writerIndex_;
        vec[0].iov_len = vec0Len;
        vec[1].iov_base = extraBuf;
        vec[1].iov_len = stepBudget - vec0Len;
        iovCnt = 2;
    }

    ssize_t n = 0;
    do {
        n = ::readv(fd, vec, iovCnt);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        return ReadFdResult{0, false, false, errno};
    }
    if (n == 0) {
        return ReadFdResult{0, true, false, 0};
    }

    const std::size_t bytes = static_cast<std::size_t>(n);
    if (vec0Len == 0) {
        append(extraBuf, bytes);
    } else if (bytes <= vec0Len) {
        writerIndex_ += bytes;
    } else {
        writerIndex_ += vec0Len;
        append(extraBuf, bytes - vec0Len);
    }

    return ReadFdResult{bytes, false, false, 0};
}

} // namespace httpserver

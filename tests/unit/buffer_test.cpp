#include "httpserver/net/buffer.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace {

struct FdPair {
    int fds[2]{-1, -1};

    FdPair() {
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) != 0) {
            fds[0] = -1;
            fds[1] = -1;
        }
    }

    ~FdPair() {
        if (fds[0] >= 0) {
            ::close(fds[0]);
        }
        if (fds[1] >= 0) {
            ::close(fds[1]);
        }
    }

    FdPair(const FdPair&) = delete;
    FdPair& operator=(const FdPair&) = delete;

    void closeWriter() {
        if (fds[1] >= 0) {
            ::close(fds[1]);
            fds[1] = -1;
        }
    }

    int reader() const noexcept { return fds[0]; }
    int writer() const noexcept { return fds[1]; }
};

void writeAll(int fd, const std::string& data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

TEST(BufferTest, DefaultConstructsLazilyWithZeroHeapAllocation) {
    httpserver::Buffer buf;
    EXPECT_EQ(buf.readableBytes(), 0U);
    EXPECT_EQ(buf.prependableBytes(), 0U);
    EXPECT_EQ(buf.writableBytes(), 0U);
    EXPECT_EQ(buf.size(), 0U);
    EXPECT_EQ(buf.capacity(), 0U);
    EXPECT_EQ(buf.writableData(), nullptr);
    EXPECT_TRUE(buf.empty());
    EXPECT_TRUE(buf.readableView().empty());

    // Zero-length operations and retrieveAll must not trigger heap allocation.
    buf.append("", 0);
    buf.append(std::string_view{});
    buf.ensureWritableBytes(0);
    buf.retrieve(0);
    buf.retrieveAll();
    EXPECT_EQ(buf.size(), 0U);
    EXPECT_EQ(buf.capacity(), 0U);

    // Explicit initialSize=0 also remains lazy, while non-zero pre-allocates.
    httpserver::Buffer explicitZero(0);
    EXPECT_EQ(explicitZero.size(), 0U);
    EXPECT_EQ(explicitZero.capacity(), 0U);

    httpserver::Buffer preallocated(128);
    EXPECT_EQ(preallocated.size(), 128U);
    EXPECT_EQ(preallocated.writableBytes(), 128U);
    EXPECT_NE(preallocated.writableData(), nullptr);
}

TEST(BufferTest, FirstWriteAllocatesDefaultInitialCapacityAndCompactsWithoutReallocation) {
    httpserver::Buffer buf;
    ASSERT_EQ(buf.capacity(), 0U);

    const std::string first(3000, 'A');
    buf.append(first);
    EXPECT_EQ(buf.size(), httpserver::Buffer::kInitialSize);
    EXPECT_GE(buf.capacity(), httpserver::Buffer::kInitialSize);
    const std::size_t initialCapacity = buf.capacity();
    EXPECT_EQ(buf.readableBytes(), 3000U);
    EXPECT_EQ(buf.writableBytes(), 1096U);
    EXPECT_EQ(buf.readableView(), first);

    buf.retrieve(2500);
    EXPECT_EQ(buf.prependableBytes(), 2500U);
    EXPECT_EQ(buf.readableBytes(), 500U);
    EXPECT_EQ(buf.writableBytes(), 1096U);

    // 2500 prependable + 1096 writable = 3596 >= 3000 -> must compact, not grow.
    const std::string second(3000, 'B');
    buf.append(second);
    EXPECT_EQ(buf.capacity(), initialCapacity);
    EXPECT_EQ(buf.size(), httpserver::Buffer::kInitialSize);
    EXPECT_EQ(buf.prependableBytes(), 0U);
    EXPECT_EQ(buf.readableBytes(), 3500U);
    EXPECT_EQ(buf.readableView(), std::string(500, 'A') + second);
}

TEST(BufferTest, DirectWritableSliceSupportsZeroCopyWriteAndClampsCommit) {
    httpserver::Buffer buf;
    buf.ensureWritableBytes(16);
    ASSERT_GE(buf.writableBytes(), 16U);
    ASSERT_NE(buf.writableData(), nullptr);

    const std::string msg = "direct-slice-io!";
    std::memcpy(buf.writableData(), msg.data(), msg.size());
    buf.commitWrite(msg.size());
    EXPECT_EQ(buf.readableView(), msg);

    // Overflowing commitWrite is clamped to remaining writableBytes without UB.
    const std::size_t remainingWritable = buf.writableBytes();
    buf.commitWrite(remainingWritable + 9999);
    EXPECT_EQ(buf.writableBytes(), 0U);
    EXPECT_EQ(buf.readableBytes(), msg.size() + remainingWritable);
}

TEST(BufferTest, EnsureWritableBytesGuardsAgainstSizeOverflow) {
    httpserver::Buffer buf;
    buf.append("abc");
    EXPECT_THROW(
        buf.ensureWritableBytes(std::numeric_limits<std::size_t>::max()),
        std::bad_alloc);
    EXPECT_EQ(buf.readableView(), "abc");
}

TEST(BufferTest, GrowsWhenNeededWithoutExceedingSizeInvariant) {
    httpserver::Buffer buf;
    const std::string payload(10000, 'X');
    buf.append(payload);

    EXPECT_EQ(buf.readableBytes(), payload.size());
    EXPECT_EQ(buf.readableBytes() + buf.writableBytes() + buf.prependableBytes(), buf.size());
    EXPECT_LE(buf.size(), buf.capacity());
    EXPECT_EQ(buf.readableView(), payload);
}

TEST(BufferTest, EmptyBufferAboveShrinkThresholdReleasesExcessHeapViaSwap) {
    httpserver::Buffer buf;
    const std::string large(httpserver::Buffer::kShrinkThreshold + 4096, 'Z');
    buf.append(large);
    ASSERT_GT(buf.capacity(), httpserver::Buffer::kShrinkThreshold);

    buf.retrieveAll();
    EXPECT_EQ(buf.readableBytes(), 0U);
    EXPECT_EQ(buf.prependableBytes(), 0U);
    EXPECT_LE(buf.capacity(), httpserver::Buffer::kShrinkThreshold);
    EXPECT_EQ(buf.size(), httpserver::Buffer::kInitialSize);

    // Also verify partial-to-empty retrieve triggers shrink.
    buf.append(large);
    ASSERT_GT(buf.capacity(), httpserver::Buffer::kShrinkThreshold);
    buf.retrieve(large.size());
    EXPECT_EQ(buf.readableBytes(), 0U);
    EXPECT_EQ(buf.size(), httpserver::Buffer::kInitialSize);
    EXPECT_LE(buf.capacity(), httpserver::Buffer::kShrinkThreshold);
}

TEST(BufferTest, ReadFdZeroBudgetGuardDoesNotReportEof) {
    FdPair pair;
    ASSERT_GE(pair.reader(), 0);
    pair.closeWriter();

    httpserver::Buffer buf;
    const httpserver::ReadFdResult res = buf.readFd(pair.reader(), 0);
    EXPECT_TRUE(res.budgetZero);
    EXPECT_FALSE(res.eof);
    EXPECT_EQ(res.bytesRead, 0U);
    EXPECT_EQ(res.err, 0);
    EXPECT_EQ(buf.capacity(), 0U);
}

TEST(BufferTest, ReadFdHandlesSingleExtraBufIovecWhenWritableIsZero) {
    FdPair pair;
    ASSERT_GE(pair.reader(), 0);

    httpserver::Buffer buf;
    const std::string prefill(httpserver::Buffer::kInitialSize, 'P');
    buf.append(prefill);
    ASSERT_EQ(buf.writableBytes(), 0U);

    const std::string incoming = "hello-extrabuf";
    writeAll(pair.writer(), incoming);

    const httpserver::ReadFdResult res = buf.readFd(pair.reader(), incoming.size());
    EXPECT_FALSE(res.budgetZero);
    EXPECT_FALSE(res.eof);
    EXPECT_EQ(res.err, 0);
    EXPECT_EQ(res.bytesRead, incoming.size());
    EXPECT_EQ(buf.readableView(), prefill + incoming);
}

TEST(BufferTest, ReadFdCapsScatterReadAtBudgetAndSixtyFourKiB) {
    FdPair pair;
    ASSERT_GE(pair.reader(), 0);

    // Leave 100 bytes writable so two-iovec scatter path is exercised.
    httpserver::Buffer buf;
    buf.append(std::string(httpserver::Buffer::kInitialSize - 100, 'A'));
    ASSERT_EQ(buf.writableBytes(), 100U);

    const std::string chunk(500, 'B');
    writeAll(pair.writer(), chunk);

    const httpserver::ReadFdResult res1 = buf.readFd(pair.reader(), 250);
    EXPECT_FALSE(res1.budgetZero);
    EXPECT_FALSE(res1.eof);
    EXPECT_EQ(res1.err, 0);
    EXPECT_EQ(res1.bytesRead, 250U);

    const httpserver::ReadFdResult res2 = buf.readFd(pair.reader(), 1000);
    EXPECT_EQ(res2.err, 0);
    EXPECT_EQ(res2.bytesRead, 250U);
    EXPECT_EQ(buf.readableView().substr(httpserver::Buffer::kInitialSize - 100), chunk);

    // Verify 64 KiB single-step cap even when caller supplies a larger budget.
    buf.retrieveAll();
    const std::size_t bigSize = httpserver::Buffer::kReadvExtraBufSize + 4096;
    const std::string big(bigSize, 'C');
    int sndBuf = 256 * 1024;
    ::setsockopt(pair.writer(), SOL_SOCKET, SO_SNDBUF, &sndBuf, sizeof(sndBuf));
    int rcvBuf = 256 * 1024;
    ::setsockopt(pair.reader(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    std::size_t sent = 0;
    while (sent < big.size()) {
        const ssize_t n = ::send(pair.writer(), big.data() + sent, big.size() - sent, MSG_NOSIGNAL);
        ASSERT_GT(n, 0);
        sent += static_cast<std::size_t>(n);
    }

    const httpserver::ReadFdResult res3 = buf.readFd(pair.reader(), bigSize);
    EXPECT_EQ(res3.err, 0);
    EXPECT_LE(res3.bytesRead, httpserver::Buffer::kReadvExtraBufSize);
    EXPECT_GT(res3.bytesRead, 0U);
}

TEST(BufferTest, ReadFdReportsTrueEofWhenPeerCloses) {
    FdPair pair;
    ASSERT_GE(pair.reader(), 0);
    pair.closeWriter();

    httpserver::Buffer buf;
    const httpserver::ReadFdResult res = buf.readFd(pair.reader(), 1024);
    EXPECT_FALSE(res.budgetZero);
    EXPECT_TRUE(res.eof);
    EXPECT_EQ(res.bytesRead, 0U);
    EXPECT_EQ(res.err, 0);
    EXPECT_EQ(buf.capacity(), 0U);
}

TEST(BufferTest, ReadFdLazilyAllocatesOnFirstDataRead) {
    FdPair pair;
    ASSERT_GE(pair.reader(), 0);

    httpserver::Buffer buf;
    ASSERT_EQ(buf.capacity(), 0U);

    // EAGAIN on an empty lazy buffer must not allocate heap storage.
    const httpserver::ReadFdResult wouldBlock = buf.readFd(pair.reader(), 1024);
    EXPECT_EQ(wouldBlock.bytesRead, 0U);
    EXPECT_FALSE(wouldBlock.eof);
    EXPECT_TRUE(wouldBlock.err == EAGAIN || wouldBlock.err == EWOULDBLOCK);
    EXPECT_EQ(buf.capacity(), 0U);

    const std::string payload = "lazy-first-read";
    writeAll(pair.writer(), payload);

    const httpserver::ReadFdResult res = buf.readFd(pair.reader(), 1024);
    EXPECT_EQ(res.err, 0);
    EXPECT_FALSE(res.eof);
    EXPECT_EQ(res.bytesRead, payload.size());
    EXPECT_EQ(buf.readableView(), payload);
    EXPECT_EQ(buf.size(), httpserver::Buffer::kInitialSize);
}

} // namespace

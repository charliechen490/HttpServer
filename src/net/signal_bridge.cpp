#include "httpserver/net/signal_bridge.h"

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <unistd.h>

namespace httpserver {

SignalBridge::~SignalBridge() noexcept {
    close();
}

bool SignalBridge::init() noexcept {
    if (valid()) {
        return false;
    }

    int fds[2]{-1, -1};
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) {
        return false;
    }

    readFd_ = fds[0];
    writeFd_.store(fds[1], std::memory_order_release);
    stopped_.store(false, std::memory_order_release);
    return true;
}

void SignalBridge::writeSignalByte(int writeFd, int signum) noexcept {
    if (writeFd < 0) {
        return;
    }
    const int savedErrno = errno;
    const unsigned char byte = static_cast<unsigned char>(signum & 0xFF);
    for (;;) {
        const ssize_t n = ::write(writeFd, &byte, sizeof(byte));
        if (n == static_cast<ssize_t>(sizeof(byte))) {
            break;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        // EAGAIN/EWOULDBLOCK means a wake byte is already queued in the pipe.
        break;
    }
    errno = savedErrno;
}

void SignalBridge::notify(int signum) const noexcept {
    const int fd = writeFd_.load(std::memory_order_relaxed);
    writeSignalByte(fd, signum);
}

bool SignalBridge::drain(int* outSignum) noexcept {
    if (readFd_ < 0) {
        return false;
    }
    bool received = false;
    unsigned char lastByte = 0;
    unsigned char buf[64];
    for (;;) {
        const ssize_t n = ::read(readFd_, buf, sizeof(buf));
        if (n > 0) {
            received = true;
            lastByte = buf[static_cast<std::size_t>(n) - 1U];
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    if (received && outSignum != nullptr) {
        *outSignum = static_cast<int>(lastByte);
    }
    return received;
}

SignalWaitResult SignalBridge::wait(std::chrono::milliseconds timeout, int* outSignum) noexcept {
    if (stopped_.load(std::memory_order_acquire) || readFd_ < 0) {
        return SignalWaitResult::kClosed;
    }

    const bool infinite = (timeout.count() < 0);
    const auto deadline =
        infinite ? std::chrono::steady_clock::time_point::max()
                 : std::chrono::steady_clock::now() + timeout;

    for (;;) {
        if (stopped_.load(std::memory_order_acquire)) {
            return SignalWaitResult::kClosed;
        }

        int pollMs = -1;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return SignalWaitResult::kTimeout;
            }
            const auto remainingNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count();
            const auto remainingMs = (remainingNs + 999'999) / 1'000'000;
            pollMs = (remainingMs >= std::numeric_limits<int>::max())
                         ? std::numeric_limits<int>::max()
                         : static_cast<int>(remainingMs);
        }

        struct pollfd pfd{};
        pfd.fd = readFd_;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, pollMs);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return SignalWaitResult::kClosed;
        }
        if (rc == 0) {
            if (stopped_.load(std::memory_order_acquire)) {
                return SignalWaitResult::kClosed;
            }
            return SignalWaitResult::kTimeout;
        }
        if ((pfd.revents & POLLIN) != 0) {
            const bool gotByte = drain(outSignum);
            if (stopped_.load(std::memory_order_acquire)) {
                return SignalWaitResult::kClosed;
            }
            if (gotByte) {
                return SignalWaitResult::kSignaled;
            }
            continue;
        }
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            return SignalWaitResult::kClosed;
        }
    }
}

void SignalBridge::stop() noexcept {
    stopped_.store(true, std::memory_order_release);
    notify(0);
}

void SignalBridge::close() noexcept {
    stop();
    const int wfd = writeFd_.exchange(-1, std::memory_order_acq_rel);
    if (wfd >= 0) {
        ::close(wfd);
    }
    if (readFd_ >= 0) {
        ::close(readFd_);
        readFd_ = -1;
    }
}

} // namespace httpserver

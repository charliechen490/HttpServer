#include "net/socket_ops.h"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <type_traits>
#include <unistd.h>

namespace httpserver::detail::socket_ops {

UniqueFd createListenSocket(std::string_view host,
                            std::uint16_t port,
                            int backlog,
                            std::uint16_t& outBoundPort,
                            int& outErrno) {
    outBoundPort = 0;
    outErrno = 0;

    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!fd) {
        outErrno = errno;
        return {};
    }

    int opt = 1;
    if (::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        outErrno = errno;
        return {};
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (host.empty() || host == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        const std::string hostStr(host);
        const int rc = ::inet_pton(AF_INET, hostStr.c_str(), &addr.sin_addr);
        if (rc != 1) {
            outErrno = (rc == 0) ? EINVAL : errno;
            return {};
        }
    }

    if (::bind(fd.get(), reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        outErrno = errno;
        return {};
    }

    if (::listen(fd.get(), backlog) != 0) {
        outErrno = errno;
        return {};
    }

    struct sockaddr_in localAddr{};
    socklen_t localLen = sizeof(localAddr);
    if (::getsockname(fd.get(), reinterpret_cast<struct sockaddr*>(&localAddr), &localLen) != 0) {
        outErrno = errno;
        return {};
    }
    outBoundPort = ntohs(localAddr.sin_port);
    return fd;
}

UniqueFd acceptNonBlocking(int listenFd, int& outErrno) {
    outErrno = 0;
    int connFd = -1;
    do {
        connFd = ::accept4(listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    } while (connFd < 0 && errno == EINTR);

    if (connFd < 0) {
        outErrno = errno;
        return {};
    }
    UniqueFd fd(connFd);
    int nodelay = 1;
    (void)::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    return fd;
}

ssize_t sendNoSignal(int fd, const void* data, std::size_t len, int& outErrno) {
    outErrno = 0;
    ssize_t n = 0;
    do {
        n = ::send(fd, data, len, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        outErrno = errno;
    }
    return n;
}

ssize_t recvDiscard(int fd, void* buf, std::size_t len, int& outErrno) noexcept {
    outErrno = 0;
    ssize_t n = 0;
    do {
        n = ::recv(fd, buf, len, 0);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        outErrno = errno;
    }
    return n;
}

bool checkNofileLimit(std::size_t maxConnections,
                      std::size_t reservedFds,
                      std::size_t* outSoftLimit,
                      int* outErrno) noexcept {
    if (outSoftLimit != nullptr) {
        *outSoftLimit = 0;
    }
    if (outErrno != nullptr) {
        *outErrno = 0;
    }
    struct rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        if (outErrno != nullptr) {
            *outErrno = errno;
        }
        return false;
    }
    if (rl.rlim_cur == RLIM_INFINITY) {
        return true;
    }
    const std::size_t softLimit = static_cast<std::size_t>(rl.rlim_cur);
    if (outSoftLimit != nullptr) {
        *outSoftLimit = softLimit;
    }
    if (reservedFds >= softLimit) {
        return false;
    }
    return maxConnections <= softLimit - reservedFds;
}

void shutdownWrite(int fd) noexcept {
    ::shutdown(fd, SHUT_WR);
}

int getSocketError(int fd) noexcept {
    int err = 0;
    socklen_t len = sizeof(err);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
        return errno;
    }
    return err;
}

UniqueFd createEventFd(int& outErrno) {
    outErrno = 0;
    const int fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) {
        outErrno = errno;
        return {};
    }
    return UniqueFd(fd);
}

void drainEventFd(int fd) noexcept {
    std::uint64_t value = 0;
    for (;;) {
        const ssize_t n = ::read(fd, &value, sizeof(value));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
    }
}

void notifyEventFd(int fd) noexcept {
    constexpr std::uint64_t kOne = 1;
    for (;;) {
        const ssize_t n = ::write(fd, &kOne, sizeof(kOne));
        if (n == static_cast<ssize_t>(sizeof(kOne))) {
            return;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        // EAGAIN means the counter is saturated and a wakeup is already pending.
        return;
    }
}

std::string errnoToString(int err) {
    std::array<char, 256> buf{};
    auto rc = ::strerror_r(err, buf.data(), buf.size());
    if constexpr (std::is_pointer_v<decltype(rc)>) {
        return rc != nullptr ? std::string(rc) : ("errno " + std::to_string(err));
    } else {
        return rc == 0 ? std::string(buf.data()) : ("errno " + std::to_string(err));
    }
}

} // namespace httpserver::detail::socket_ops

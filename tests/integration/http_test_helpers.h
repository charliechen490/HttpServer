#pragma once

#include "httpserver/net/server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

namespace httpserver::test_util {

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    void reset(int next = -1) noexcept {
        if (fd >= 0) {
            ::close(fd);
        }
        fd = next;
    }
};

inline int connectLoopback(std::uint16_t port, int rcvBufBytes = 0, int timeoutSec = 5) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct timeval tv{};
    tv.tv_sec = timeoutSec;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (rcvBufBytes > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBufBytes, sizeof(rcvBufBytes));
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

inline bool sendAll(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n =
            ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

struct RawHttpResponse {
    std::string headerBlock;
    std::string body;
};

inline std::string extractHeaderValue(const std::string& headerBlock, std::string_view lowerName) {
    const std::string needle = std::string(lowerName) + ": ";
    const std::size_t pos = headerBlock.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + needle.size();
    const std::size_t end = headerBlock.find("\r\n", start);
    if (end == std::string::npos) {
        return {};
    }
    return headerBlock.substr(start, end - start);
}

inline bool readHttpResponse(int fd, std::string& carry, bool expectBody, RawHttpResponse& out) {
    out = RawHttpResponse{};
    std::size_t headerEnd = std::string::npos;
    char buf[8192];

    while ((headerEnd = carry.find("\r\n\r\n")) == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            carry.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }

    out.headerBlock = carry.substr(0, headerEnd + 4);
    carry.erase(0, headerEnd + 4);

    if (!expectBody) {
        return true;
    }

    std::size_t contentLength = 0;
    const std::string key = "content-length: ";
    const std::size_t clPos = out.headerBlock.find(key);
    if (clPos != std::string::npos) {
        const std::size_t valStart = clPos + key.size();
        const std::size_t valEnd = out.headerBlock.find("\r\n", valStart);
        if (valEnd == std::string::npos) {
            return false;
        }
        contentLength = static_cast<std::size_t>(
            std::stoull(out.headerBlock.substr(valStart, valEnd - valStart)));
    }

    while (carry.size() < contentLength) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            carry.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }

    out.body = carry.substr(0, contentLength);
    carry.erase(0, contentLength);
    return true;
}

inline bool waitForEof(int fd) {
    char buf[256];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            return true;
        }
        if (n > 0) {
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
}

inline bool waitUntilActiveConnectionsZero(const httpserver::Server& server,
                                           std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (server.activeConnections() == 0) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return server.activeConnections() == 0;
}

} // namespace httpserver::test_util

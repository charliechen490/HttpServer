#include "net/socket_ops.h"
#include "net/unique_fd.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

namespace {

using httpserver::detail::UniqueFd;
namespace socket_ops = httpserver::detail::socket_ops;

UniqueFd connectLoopbackBlocking(std::uint16_t port) {
    UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!fd) {
        return {};
    }
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        return {};
    }
    int rc = -1;
    do {
        rc = ::connect(fd.get(), reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr));
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        return {};
    }
    return fd;
}

TEST(SocketOpsTest, AcceptNonBlockingEnablesTcpNoDelayAndSocketFlags) {
    std::uint16_t port = 0;
    int err = 0;
    UniqueFd listenFd = socket_ops::createListenSocket("127.0.0.1", 0, 16, port, err);
    ASSERT_TRUE(listenFd) << socket_ops::errnoToString(err);
    ASSERT_GT(port, 0);

    UniqueFd clientFd = connectLoopbackBlocking(port);
    ASSERT_TRUE(clientFd);

    struct pollfd pfd{};
    pfd.fd = listenFd.get();
    pfd.events = POLLIN;
    int ready = -1;
    do {
        ready = ::poll(&pfd, 1, 2000);
    } while (ready < 0 && errno == EINTR);
    ASSERT_GT(ready, 0);

    UniqueFd acceptedFd = socket_ops::acceptNonBlocking(listenFd.get(), err);
    ASSERT_TRUE(acceptedFd) << socket_ops::errnoToString(err);
    EXPECT_EQ(err, 0);

    int nodelay = 0;
    socklen_t optLen = sizeof(nodelay);
    ASSERT_EQ(::getsockopt(acceptedFd.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, &optLen), 0);
    EXPECT_NE(nodelay, 0);

    const int fl = ::fcntl(acceptedFd.get(), F_GETFL, 0);
    ASSERT_GE(fl, 0);
    EXPECT_NE(fl & O_NONBLOCK, 0);

    const int fdFlags = ::fcntl(acceptedFd.get(), F_GETFD, 0);
    ASSERT_GE(fdFlags, 0);
    EXPECT_NE(fdFlags & FD_CLOEXEC, 0);
}

} // namespace

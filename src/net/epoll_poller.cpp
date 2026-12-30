#include "net/epoll_poller.h"

#include <cerrno>

namespace httpserver::detail {
namespace {

constexpr std::size_t kInitialEventBufferSize = 64;

} // namespace

EpollPoller::EpollPoller()
    : epollFd_(::epoll_create1(EPOLL_CLOEXEC)),
      rawEvents_(kInitialEventBufferSize) {}

bool EpollPoller::add(int fd, ConnId id, std::uint32_t events) noexcept {
    struct epoll_event ev{};
    ev.events = events;
    ev.data.u64 = id;
    return ::epoll_ctl(epollFd_.get(), EPOLL_CTL_ADD, fd, &ev) == 0;
}

bool EpollPoller::modify(int fd, ConnId id, std::uint32_t events) noexcept {
    struct epoll_event ev{};
    ev.events = events;
    ev.data.u64 = id;
    return ::epoll_ctl(epollFd_.get(), EPOLL_CTL_MOD, fd, &ev) == 0;
}

bool EpollPoller::remove(int fd) noexcept {
    return ::epoll_ctl(epollFd_.get(), EPOLL_CTL_DEL, fd, nullptr) == 0;
}

int EpollPoller::poll(int timeoutMs, std::vector<PollerEvent>& outEvents) {
    outEvents.clear();
    const int n = ::epoll_wait(
        epollFd_.get(),
        rawEvents_.data(),
        static_cast<int>(rawEvents_.size()),
        timeoutMs);
    if (n < 0 && errno == EINTR) {
        // Return immediately so EventLoop rechecks absolute deadlines.
        return 0;
    }

    if (n <= 0) {
        return n;
    }

    const std::size_t count = static_cast<std::size_t>(n);
    outEvents.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        outEvents.push_back(PollerEvent{rawEvents_[i].data.u64, rawEvents_[i].events});
    }

    if (count == rawEvents_.size()) {
        rawEvents_.resize(rawEvents_.size() * 2);
    }
    return n;
}

} // namespace httpserver::detail

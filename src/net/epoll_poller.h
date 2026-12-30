#pragma once

#include "httpserver/net/types.h"
#include "net/unique_fd.h"

#include <cstdint>
#include <sys/epoll.h>
#include <vector>

namespace httpserver::detail {

inline constexpr std::uint32_t kEventRead = EPOLLIN;
inline constexpr std::uint32_t kEventWrite = EPOLLOUT;
inline constexpr std::uint32_t kEventRdHup = EPOLLRDHUP;
inline constexpr std::uint32_t kEventErr = EPOLLERR;
inline constexpr std::uint32_t kEventHup = EPOLLHUP;

struct PollerEvent {
    ConnId id = kInvalidConnId;
    std::uint32_t events = 0;
};

// Pure Linux epoll wrapper fixed to Level-Triggered (LT) mode.
// Never sets EPOLLET or EPOLLONESHOT, and stores only ConnId in data.u64.
class EpollPoller {
public:
    EpollPoller();

    bool valid() const noexcept { return static_cast<bool>(epollFd_); }

    bool add(int fd, ConnId id, std::uint32_t events) noexcept;
    bool modify(int fd, ConnId id, std::uint32_t events) noexcept;
    bool remove(int fd) noexcept;

    int poll(int timeoutMs, std::vector<PollerEvent>& outEvents);

private:
    UniqueFd epollFd_;
    std::vector<struct epoll_event> rawEvents_;
};

} // namespace httpserver::detail

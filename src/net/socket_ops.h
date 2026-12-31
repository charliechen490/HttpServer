#pragma once

#include "net/unique_fd.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace httpserver::detail::socket_ops {

UniqueFd createListenSocket(std::string_view host,
                            std::uint16_t port,
                            int backlog,
                            std::uint16_t& outBoundPort,
                            int& outErrno);

UniqueFd acceptNonBlocking(int listenFd, int& outErrno);

// Always passes MSG_NOSIGNAL to suppress SIGPIPE on Linux.
ssize_t sendNoSignal(int fd, const void* data, std::size_t len, int& outErrno);

ssize_t recvDiscard(int fd, void* buf, std::size_t len, int& outErrno) noexcept;

bool checkNofileLimit(std::size_t maxConnections,
                      std::size_t reservedFds,
                      std::size_t* outSoftLimit = nullptr,
                      int* outErrno = nullptr) noexcept;

void shutdownWrite(int fd) noexcept;

int getSocketError(int fd) noexcept;

UniqueFd createEventFd(int& outErrno);
void drainEventFd(int fd) noexcept;
void notifyEventFd(int fd) noexcept;

std::string errnoToString(int err);

} // namespace httpserver::detail::socket_ops

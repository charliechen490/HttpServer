#pragma once

#include <cstddef>
#include <sys/types.h>

namespace httpserver::detail {

using StaticFileOpenAtHook = int (*)(int dirFd, const char* name, int flags) noexcept;
using StaticFileReadHook = ssize_t (*)(int fd, char* buf, std::size_t count) noexcept;

StaticFileOpenAtHook exchangeStaticFileOpenAtHookForTest(StaticFileOpenAtHook hook) noexcept;
StaticFileReadHook exchangeStaticFileReadHookForTest(StaticFileReadHook hook) noexcept;

class ScopedStaticFileSyscallHooks {
public:
    ScopedStaticFileSyscallHooks(StaticFileOpenAtHook openAtHook,
                                 StaticFileReadHook readHook = nullptr) noexcept
        : prevOpenAt_(exchangeStaticFileOpenAtHookForTest(openAtHook)),
          prevRead_(exchangeStaticFileReadHookForTest(readHook)) {}

    ~ScopedStaticFileSyscallHooks() {
        (void)exchangeStaticFileReadHookForTest(prevRead_);
        (void)exchangeStaticFileOpenAtHookForTest(prevOpenAt_);
    }

    ScopedStaticFileSyscallHooks(const ScopedStaticFileSyscallHooks&) = delete;
    ScopedStaticFileSyscallHooks& operator=(const ScopedStaticFileSyscallHooks&) = delete;

private:
    StaticFileOpenAtHook prevOpenAt_;
    StaticFileReadHook prevRead_;
};

} // namespace httpserver::detail

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace httpserver {

enum class SignalWaitResult : std::uint8_t {
    kSignaled,
    kTimeout,
    kClosed,
};

// Optional, decoupled application-layer self-pipe signal bridge backed by
// pipe2(O_NONBLOCK | O_CLOEXEC). Keeps OS/signal lifecycle outside core Server:
// applications install their own signal handler invoking notify()/writeSignalByte(),
// wait via wait() or poll readFd(), and invoke Server::stop().
//
// Lifecycle rule: callers must uninstall any signal handler referencing this bridge
// (or its writeFd()) before calling close() or destroying the instance.
class SignalBridge {
public:
    SignalBridge() noexcept = default;
    ~SignalBridge() noexcept;

    SignalBridge(const SignalBridge&) = delete;
    SignalBridge& operator=(const SignalBridge&) = delete;
    SignalBridge(SignalBridge&&) = delete;
    SignalBridge& operator=(SignalBridge&&) = delete;

    // Creates the non-blocking, close-on-exec self-pipe. Returns false on failure
    // or if already initialized.
    [[nodiscard]] bool init() noexcept;

    bool valid() const noexcept { return readFd_ >= 0 && writeFd_.load(std::memory_order_relaxed) >= 0; }
    int readFd() const noexcept { return readFd_; }
    int writeFd() const noexcept { return writeFd_.load(std::memory_order_relaxed); }

    // Async-signal-safe helper writing a single signal byte to writeFd.
    // Preserves errno and ignores EAGAIN/EWOULDBLOCK when the pipe is full.
    static void writeSignalByte(int writeFd, int signum) noexcept;

    // Async-signal-safe notification on this bridge instance.
    void notify(int signum = 0) const noexcept;

    // Non-blocking drain of all queued signal bytes. Returns true if at least one
    // byte was read and stores the last byte read in *outSignum (when non-null).
    bool drain(int* outSignum = nullptr) noexcept;

    // Waits until a signal byte arrives, stop() is called, or timeout expires.
    // A negative timeout waits indefinitely.
    SignalWaitResult wait(std::chrono::milliseconds timeout = std::chrono::milliseconds{-1},
                          int* outSignum = nullptr) noexcept;

    // Marks the bridge stopped and wakes any thread blocked in wait() without
    // closing descriptors underneath poll(). Safe to call repeatedly.
    void stop() noexcept;

    // Calls stop() and closes both pipe descriptors. Must not race with wait() or
    // an active signal handler still calling notify()/writeSignalByte().
    void close() noexcept;

private:
    static_assert(std::atomic<int>::is_always_lock_free,
                  "SignalBridge requires lock-free atomic<int> for async-signal-safety");

    int readFd_ = -1;
    std::atomic<int> writeFd_{-1};
    std::atomic<bool> stopped_{false};
};

} // namespace httpserver

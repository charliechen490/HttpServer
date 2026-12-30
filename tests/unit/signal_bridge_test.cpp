#include "httpserver/net/signal_bridge.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <errno.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

namespace {

using httpserver::SignalBridge;
using httpserver::SignalWaitResult;

std::atomic<int> gSignalWriteFd{-1};

void testSignalHandler(int signum) {
    SignalBridge::writeSignalByte(gSignalWriteFd.load(std::memory_order_relaxed), signum);
}

TEST(SignalBridgeUnitTest, InitCreatesNonBlockingCloseOnExecPipe) {
    SignalBridge bridge;
    EXPECT_FALSE(bridge.valid());
    ASSERT_TRUE(bridge.init());
    EXPECT_TRUE(bridge.valid());
    EXPECT_GE(bridge.readFd(), 0);
    EXPECT_GE(bridge.writeFd(), 0);

    const int readFlags = ::fcntl(bridge.readFd(), F_GETFL);
    const int writeFlags = ::fcntl(bridge.writeFd(), F_GETFL);
    ASSERT_GE(readFlags, 0);
    ASSERT_GE(writeFlags, 0);
    EXPECT_NE(readFlags & O_NONBLOCK, 0);
    EXPECT_NE(writeFlags & O_NONBLOCK, 0);

    const int readFdFlags = ::fcntl(bridge.readFd(), F_GETFD);
    const int writeFdFlags = ::fcntl(bridge.writeFd(), F_GETFD);
    ASSERT_GE(readFdFlags, 0);
    ASSERT_GE(writeFdFlags, 0);
    EXPECT_NE(readFdFlags & FD_CLOEXEC, 0);
    EXPECT_NE(writeFdFlags & FD_CLOEXEC, 0);
}

TEST(SignalBridgeUnitTest, WaitTimesOutWhenNoSignalSent) {
    SignalBridge bridge;
    ASSERT_TRUE(bridge.init());

    int sig = -1;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(bridge.wait(std::chrono::milliseconds(30), &sig), SignalWaitResult::kTimeout);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_GE(elapsed, std::chrono::milliseconds(20));
}

TEST(SignalBridgeUnitTest, NotifyAndDrainRoundTripsAndPreservesErrno) {
    SignalBridge bridge;
    ASSERT_TRUE(bridge.init());

    errno = EADDRINUSE;
    bridge.notify(SIGTERM);
    EXPECT_EQ(errno, EADDRINUSE);

    int sig = -1;
    ASSERT_TRUE(bridge.drain(&sig));
    EXPECT_EQ(sig, SIGTERM);
    EXPECT_FALSE(bridge.drain(&sig));
}

TEST(SignalBridgeUnitTest, PosixSigactionHandlerWakesWaitThread) {
    SignalBridge bridge;
    ASSERT_TRUE(bridge.init());

    gSignalWriteFd.store(bridge.writeFd(), std::memory_order_release);
    struct sigaction sa{};
    sa.sa_handler = testSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    struct sigaction oldSa{};
    ASSERT_EQ(::sigaction(SIGUSR1, &sa, &oldSa), 0);

    int receivedSig = -1;
    SignalWaitResult result = SignalWaitResult::kTimeout;
    std::thread waiter([&]() {
        result = bridge.wait(std::chrono::milliseconds(2000), &receivedSig);
    });

    ASSERT_EQ(::kill(::getpid(), SIGUSR1), 0);
    waiter.join();

    EXPECT_EQ(::sigaction(SIGUSR1, &oldSa, nullptr), 0);
    gSignalWriteFd.store(-1, std::memory_order_release);

    EXPECT_EQ(result, SignalWaitResult::kSignaled);
    EXPECT_EQ(receivedSig, SIGUSR1);
}

TEST(SignalBridgeUnitTest, StopUnblocksWaitThreadCleanly) {
    SignalBridge bridge;
    ASSERT_TRUE(bridge.init());

    SignalWaitResult result = SignalWaitResult::kTimeout;
    std::thread waiter([&]() {
        result = bridge.wait(std::chrono::milliseconds(5000));
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    bridge.stop();
    waiter.join();

    EXPECT_EQ(result, SignalWaitResult::kClosed);
    // Repeated stop/close must be safe and idempotent.
    bridge.stop();
    bridge.close();
    EXPECT_FALSE(bridge.valid());
}

TEST(SignalBridgeUnitTest, WriteSignalByteHandlesInvalidFdAndSaturatedPipe) {
    errno = ENOENT;
    SignalBridge::writeSignalByte(-1, SIGINT);
    EXPECT_EQ(errno, ENOENT);

    SignalBridge bridge;
    ASSERT_TRUE(bridge.init());
    // Fill non-blocking pipe until EAGAIN; writeSignalByte must not block or clobber errno.
    for (int i = 0; i < 131072; ++i) {
        errno = EPERM;
        SignalBridge::writeSignalByte(bridge.writeFd(), SIGUSR1);
        ASSERT_EQ(errno, EPERM);
    }
    int sig = -1;
    EXPECT_TRUE(bridge.drain(&sig));
    EXPECT_EQ(sig, SIGUSR1);
}

} // namespace

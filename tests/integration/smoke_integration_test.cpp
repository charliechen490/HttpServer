#include "httpserver/build_info.h"

#include <gtest/gtest.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifdef HTTPSERVER_DEMO_BIN
struct CommandResult {
    int exitCode = -1;
    std::string stdoutData;
};

CommandResult runDemoWithArg(const char* arg) {
    int pipeFds[2]{-1, -1};
    if (pipe(pipeFds) != 0) {
        return CommandResult{-1, ""};
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(pipeFds[0]);
        close(pipeFds[1]);
        return CommandResult{-1, ""};
    }

    if (pid == 0) {
        close(pipeFds[0]);
        if (dup2(pipeFds[1], STDOUT_FILENO) < 0) {
            _exit(127);
        }
        close(pipeFds[1]);

        char prog[] = HTTPSERVER_DEMO_BIN;
        char flag[64]{};
        std::size_t idx = 0;
        while (arg[idx] != '\0' && idx + 1 < sizeof(flag)) {
            flag[idx] = arg[idx];
            ++idx;
        }
        flag[idx] = '\0';
        char* const argv[] = {prog, flag, nullptr};
        execv(prog, argv);
        _exit(127);
    }

    close(pipeFds[1]);
    std::string output;
    char buf[256];
    for (;;) {
        const ssize_t n = read(pipeFds[0], buf, sizeof(buf));
        if (n > 0) {
            output.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(pipeFds[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    CommandResult result;
    if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    }
    result.stdoutData = std::move(output);
    return result;
}
#endif

TEST(SmokeIntegrationTest, DemoVersionFlagOutputsBuildMetadata) {
#ifndef HTTPSERVER_DEMO_BIN
    GTEST_SKIP() << "HTTPSERVER_BUILD_EXAMPLES is OFF";
#else
    const CommandResult res = runDemoWithArg("--version");
    ASSERT_EQ(res.exitCode, 0);

    const std::string expected = httpserver::formatBuildInfo() + "\n";
    EXPECT_EQ(res.stdoutData, expected);

    const httpserver::BuildInfo info = httpserver::buildInfo();
    EXPECT_NE(res.stdoutData.find("Build: " + std::string(info.buildType)), std::string::npos);
    EXPECT_NE(res.stdoutData.find(std::string(info.compilerId)), std::string::npos);
    EXPECT_NE(res.stdoutData.find("Sanitizers: " + std::string(info.sanitizers)), std::string::npos);
#endif
}

TEST(SmokeIntegrationTest, MultithreadedSyncAndHeapLifecycleCleanUnderSanitizers) {
    constexpr std::size_t kThreadCount = 4;
    constexpr std::size_t kItemsPerThread = 100;

    std::promise<void> startPromise;
    std::shared_future<void> startGate = startPromise.get_future().share();

    std::mutex mutex;
    std::vector<std::unique_ptr<std::uint64_t>> collected;
    collected.reserve(kThreadCount * kItemsPerThread);

    std::vector<std::thread> threads;
    threads.reserve(kThreadCount);
    for (std::size_t t = 0; t < kThreadCount; ++t) {
        threads.emplace_back([t, startGate, &mutex, &collected]() {
            startGate.wait();
            for (std::size_t i = 1; i <= kItemsPerThread; ++i) {
                auto value = std::make_unique<std::uint64_t>(
                    static_cast<std::uint64_t>(t * kItemsPerThread + i));
                std::lock_guard<std::mutex> lock(mutex);
                collected.push_back(std::move(value));
            }
        });
    }

    startPromise.set_value();
    for (std::thread& th : threads) {
        th.join();
    }

    ASSERT_EQ(collected.size(), kThreadCount * kItemsPerThread);
    const std::uint64_t actualSum = std::accumulate(
        collected.begin(),
        collected.end(),
        std::uint64_t{0},
        [](std::uint64_t acc, const std::unique_ptr<std::uint64_t>& ptr) {
            return acc + *ptr;
        });

    const std::uint64_t n = static_cast<std::uint64_t>(kThreadCount * kItemsPerThread);
    const std::uint64_t expectedSum = n * (n + 1) / 2;
    EXPECT_EQ(actualSum, expectedSum);
}

} // namespace

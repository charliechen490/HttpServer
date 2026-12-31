# 指南：接入 SignalBridge 实现 SIGINT/SIGTERM 优雅停机

把 POSIX `SIGINT`/`SIGTERM` 信号安全桥接到 [`Server::stop()`](../api/net.md#server) 与 [`Server::wait()`](../api/net.md#server)，并保持最外层 [`AsyncLogger`](../api/observability.md#asynclogger) 的正确销毁顺序。

## 前置知识

- [Drain Window 与三阶段非阻塞优雅停机](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)
- [双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)

## 步骤 1：保存写端 fd 并编写异步信号安全处理器

用 `std::atomic<int>` 持有 [`SignalBridge`](../api/net.md#signalbridge) 的写端 fd，信号处理器内只调用 [`SignalBridge::writeSignalByte()`](../api/net.md#signalbridge)。

<details>
<summary>展开头文件</summary>

```cpp fold-preamble
#include "httpserver/net/signal_bridge.h"

#include <atomic>
```

</details>

```cpp
static std::atomic<int> gSignalWriteFd{-1};

extern "C" void onPosixSignal(int signum) noexcept {
    const int fd = gSignalWriteFd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        httpserver::SignalBridge::writeSignalByte(fd, signum);
    }
}
```

## 步骤 2：在最外层启动 [`AsyncLogger`](../api/observability.md#asynclogger) 并在内层运行 [`Server`](../api/net.md#server)

在信号到达后调用 [`Server::stop()`](../api/net.md#server) 进入 [Drain Window](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)，并按固定顺序收尾：`server.stop()` → `server.wait()` → 销毁 [`Server`](../api/net.md#server) → 恢复信号处理器并关闭 [`SignalBridge`](../api/net.md#signalbridge) → `logger->stop()`。

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/log/async_logger.h"
#include "httpserver/net/server.h"
#include "httpserver/net/signal_bridge.h"

#include <chrono>
#include <memory>

void runServerScoped(httpserver::SignalBridge& bridge,
                     std::shared_ptr<httpserver::AsyncLogger> logger) {
```

</details>

```cpp
    {
        httpserver::ServerConfig srvCfg;
        srvCfg.host = "127.0.0.1";
        srvCfg.port = 8080;
        srvCfg.drainTimeout = std::chrono::milliseconds{5000};
        srvCfg.logger = logger;

        httpserver::Server server(srvCfg);
        if (server.start()) {
            int signum = 0;
            if (bridge.wait(std::chrono::milliseconds{-1}, &signum) ==
                httpserver::SignalWaitResult::kSignaled) {
                server.stop();
                server.wait();
            }
        }
    }
    bridge.close();
    logger->stop();
}
```

## 完整示例

```cpp
#include "httpserver/log/async_logger.h"
#include "httpserver/net/server.h"
#include "httpserver/net/signal_bridge.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <string>

namespace {
std::atomic<int> gWriteFd{-1};

void handleSignal(int signum) noexcept {
    const int fd = gWriteFd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        httpserver::SignalBridge::writeSignalByte(fd, signum);
    }
}
} // namespace

int main() {
    httpserver::AsyncLoggerConfig logCfg;
    auto logger = std::make_shared<httpserver::AsyncLogger>(logCfg);
    std::string err;
    if (!logger->start(&err)) {
        std::cerr << "Logger start failed: " << err << '\n';
        return 1;
    }

    httpserver::SignalBridge bridge;
    if (!bridge.init()) {
        logger->stop();
        return 1;
    }

    gWriteFd.store(bridge.writeFd(), std::memory_order_release);
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    {
        httpserver::ServerConfig srvCfg;
        srvCfg.host = "127.0.0.1";
        srvCfg.port = 8080;
        srvCfg.ioThreads = 2;
        srvCfg.drainTimeout = std::chrono::milliseconds{5000};
        srvCfg.logger = logger;

        httpserver::Server server(srvCfg);
        (void)server.Get("/ping", [](httpserver::RequestContext& ctx) {
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("pong");
        });

        if (server.start()) {
            logger->info("Server started");
            int signum = 0;
            const httpserver::SignalWaitResult res =
                bridge.wait(std::chrono::milliseconds{-1}, &signum);
            if (res == httpserver::SignalWaitResult::kSignaled) {
                logger->info("Signal received, entering Drain Window");
                server.stop();
                server.wait();
            }
        }
    }

    // 先卸载信号处理器，再关闭 SignalBridge，最后停止最外层日志
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
    gWriteFd.store(-1, std::memory_order_release);
    bridge.close();

    logger->stop();
    return 0;
}
```

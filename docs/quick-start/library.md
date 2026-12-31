# Quick Start：C++17 库模式

链接 `httpserver::core`，编译并运行一个监听 `127.0.0.1:8080`、响应 `GET /ping` 的最小 HTTP/1.1 服务。

## 前置环境

- Linux 环境（推荐 Ubuntu 24.04，需支持 `epoll`、`eventfd` 与 OpenSSL 3.0+）；macOS 宿主机可通过仓库内置的 `./scripts/dev-container.sh` 在 Ubuntu 24.04 容器内构建与运行。
- CMake 3.25+、Ninja、Clang（或 GCC 13+）与 OpenSSL 3 开发头文件。

## 步骤 1：在 CMake 中引入 `httpserver::core`

将仓库作为子目录加入工程，并链接静态库目标 `httpserver::core`：

```cmake
add_subdirectory(HttpServer)

add_executable(my_server main.cpp)
target_link_libraries(my_server PRIVATE httpserver::core)
```

`httpserver::core` 已通过 `PUBLIC` 导出 `include/` 目录并按 `PRIVATE` 链接 OpenSSL 3 与线程库。下游无需引入 OpenSSL 或 Linux 私有头。

## 步骤 2：配置 [`ServerConfig`](../api/net.md#serverconfig) 并注册路由

创建一个 [`Server`](../api/net.md#server)，在调用 [`Server::start()`](../api/net.md#server) 前注册路由处理器（[`Handler`](../api/http.md#handler)）。关于启动前冻结与 Main/Sub Reactor 线程模型，见[概览与 Main/Sub Reactor 线程模型](../learn/01-overview-and-reactor.md#server-lifecycle-and-freeze)。

<details>
<summary>展开头文件</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

#include <iostream>
```

</details>

```cpp
int main() {
    httpserver::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 8080;
    config.ioThreads = 2;

    httpserver::Server server(config);
    if (!server.Get("/ping", [](httpserver::RequestContext& ctx) {
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", "text/plain; charset=utf-8");
            ctx.response.setBody("pong");
        })) {
        return 1;
    }

    if (!server.start()) {
        return 1;
    }
    std::cout << "Listening on http://127.0.0.1:" << server.boundPort() << '\n';
    server.wait();
    return 0;
}
```

## 步骤 3：构建并验证请求

在仓库内直接编译并运行测试套件以确认环境就绪：

```bash
./scripts/dev-container.sh bash -lc '
  cmake --preset debug &&
  cmake --build --preset debug &&
  ctest --preset debug --output-on-failure
'
```

服务启动后，在另一终端发送请求：

```bash
curl -i http://127.0.0.1:8080/ping
```

预期响应：

```http
HTTP/1.1 200 OK
content-type: text/plain; charset=utf-8
connection: keep-alive
content-length: 4

pong
```

## 完整示例

下面的单文件示例配置了 [`ServerConfig`](../api/net.md#serverconfig)、[`Server`](../api/net.md#server)、[`RequestContext`](../api/http.md#requestcontext)、[`HttpStatus`](../api/http.md#httpstatus) 与[路径参数提取](../learn/02-http-and-routing.md#request-context-and-router)：

```cpp
#include "httpserver/net/server.h"

#include <iostream>
#include <string>

int main() {
    httpserver::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 8080;
    config.ioThreads = 2;

    httpserver::Server server(config);

    if (!server.Get("/ping", [](httpserver::RequestContext& ctx) {
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", "text/plain; charset=utf-8");
            ctx.response.setBody("pong");
        })) {
        return 1;
    }

    if (!server.Get("/users/:id", [](httpserver::RequestContext& ctx) {
            const auto id = ctx.params.get("id").value_or("unknown");
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            (void)ctx.response.setHeader("Content-Type", "text/plain; charset=utf-8");
            ctx.response.setBody("user=" + std::string(id));
        })) {
        return 1;
    }

    if (!server.start()) {
        std::cerr << "Failed to start server\n";
        return 1;
    }

    std::cout << "Listening on http://127.0.0.1:" << server.boundPort() << '\n';
    server.wait();
    return 0;
}
```

## 下一步

- 系统学习线程模型与并发不变量：[概览与 Main/Sub Reactor 线程模型](../learn/01-overview-and-reactor.md)
- 添加 HTTPS 证书：[为服务启用 HTTPS 与本地自签证书](../guides/enable-https.md)
- 接入信号优雅停机：[接入 SignalBridge 实现 SIGINT/SIGTERM 优雅停机](../guides/graceful-shutdown-and-signals.md)

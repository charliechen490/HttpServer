# 指南：将慢业务或静态文件卸载到 Worker Pool

配置有界 [Worker Pool](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)，将慢计算路由与静态文件路由从 [Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop) 卸载到 Worker Pool，并接入协作式取消检查。

## 前置知识

- [Main Loop 与 Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)
- [Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)
- [挂载于 Worker Pool 的安全静态文件服务](../learn/04-concurrency-and-shutdown.md#static-file-security)

## 步骤 1：在 [`ServerConfig`](../api/net.md#serverconfig) 中启用 Worker Pool 与 Offload Quota

配置 `workerThreads > 0`、`maxOutstandingTasks` 与 `workerTimeout`。

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

#include <chrono>

httpserver::ServerConfig makeWorkerServerConfig() {
```

</details>

```cpp
    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 8080;
    cfg.ioThreads = 2;
    cfg.workerThreads = 4;
    cfg.maxOutstandingTasks = 512;
    cfg.workerTimeout = std::chrono::milliseconds{10000};
    return cfg;
}
```

## 步骤 2：以 [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode) 注册慢路由

在长耗时循环内定期检查 [`RequestContext::isCancelled()`](../api/http.md#requestcontext)。

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

#include <chrono>
#include <thread>

bool addSlowRoute(httpserver::Server& server) {
```

</details>

```cpp
    return server.Get(
        "/api/report",
        [](httpserver::RequestContext& ctx) {
            for (int step = 0; step < 50; ++step) {
                if (ctx.isCancelled()) {
                    ctx.response.setStatus(httpserver::HttpStatus::kServiceUnavailable);
                    ctx.response.setBody("cancelled");
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("report-ready");
        },
        httpserver::ExecMode::kWorkerPool);
}
```

## 步骤 3：挂载 [`StaticFileHandler`](../api/http.md#staticfilehandler)

使用 [`StaticFileConfig`](../api/http.md#staticfileconfig) 创建处理器，并将固定首页与通配路径注册到 [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode)。

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/http/static_file_handler.h"
#include "httpserver/net/server.h"

#include <string>

bool addStaticRoutes(httpserver::Server& server, const std::string& publicDir) {
```

</details>

```cpp
    httpserver::StaticFileConfig staticCfg;
    staticCfg.rootDir = publicDir;
    staticCfg.paramName = "filepath";

    std::string err;
    auto staticFiles = httpserver::StaticFileHandler::create(staticCfg, &err);
    if (!staticFiles) {
        return false;
    }

    return server.Get("/",
                      staticFiles->makeFixedFileHandler("index.html"),
                      httpserver::ExecMode::kWorkerPool,
                      &err) &&
           server.Get("/static/*filepath",
                      staticFiles->makeHandler(),
                      httpserver::ExecMode::kWorkerPool,
                      &err);
}
```

## 完整示例

```cpp
#include "httpserver/http/static_file_handler.h"
#include "httpserver/net/server.h"

#include <chrono>
#include <iostream>
#include <string>
#include <thread>

int main() {
    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 8080;
    cfg.ioThreads = 2;
    cfg.workerThreads = 4;
    cfg.maxOutstandingTasks = 512;
    cfg.workerTimeout = std::chrono::milliseconds{10000};

    httpserver::Server server(cfg);

    // 快路径留在 Sub Loop
    if (!server.Get("/ping",
                    [](httpserver::RequestContext& ctx) {
                        ctx.response.setStatus(httpserver::HttpStatus::kOk);
                        ctx.response.setBody("pong");
                    },
                    httpserver::ExecMode::kIoLoop)) {
        return 1;
    }

    // 慢路径卸载到 Worker Pool
    if (!server.Get("/api/report",
                    [](httpserver::RequestContext& ctx) {
                        for (int step = 0; step < 50; ++step) {
                            if (ctx.isCancelled()) {
                                ctx.response.setStatus(
                                    httpserver::HttpStatus::kServiceUnavailable);
                                return;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        }
                        ctx.response.setStatus(httpserver::HttpStatus::kOk);
                        ctx.response.setBody("report-ready");
                    },
                    httpserver::ExecMode::kWorkerPool)) {
        return 1;
    }

    // 静态文件同样挂载在 Worker Pool
    httpserver::StaticFileConfig staticCfg;
    staticCfg.rootDir = "./public";
    std::string err;
    if (auto staticFiles = httpserver::StaticFileHandler::create(staticCfg, &err)) {
        if (!server.Get("/static/*filepath",
                        staticFiles->makeHandler(),
                        httpserver::ExecMode::kWorkerPool,
                        &err)) {
            std::cerr << "Route error: " << err << '\n';
            return 1;
        }
    }

    if (!server.start()) {
        std::cerr << "Failed to start server\n";
        return 1;
    }
    server.wait();
    return 0;
}
```

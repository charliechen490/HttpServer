# AGENTS.md

本文件是 `/Users/charlie/repos/HttpServer/` 工作区的 Agent 全局约束与一级导航入口。开始任何设计、编码或调研任务前，请先阅读本文件并按需沿着导航指针渐进查阅，避免无目的地扫描整个参考仓库。

## 项目定位与铁律

1. **只读参考仓库**：`Kama-HTTPServer/` 是**只读参考仓库**，严禁对其内部任何文件执行修改、新增、删除、格式化或 Git 提交操作。
2. **完全自研构建**：本项目的所有自研源码、构建脚本、测试与文档均在工作区根目录 `/Users/charlie/repos/HttpServer/` 下独立创建与维护（后续按模块规划建立自有目录，如 `include/`、`src/`、`tests/`、`CMakeLists.txt` 等）。
3. **借鉴架构、不照搬代码**：可以参考 `Kama-HTTPServer/` 的模块划分与分层思路，但**禁止直接复制粘贴其实现代码**。在设计或实现任何模块前，必须先查阅 `docs/reference/kama-pitfalls.md`，规避其已知缺陷、线程安全隐患与内存问题。

## 工作区结构

- `AGENTS.md`：本文件，Agent 全局约束与一级导航入口。
- `docs/INDEX.md`：全局导航指针总索引（文档地图、模块矩阵、符号速查、请求链路跳转）。
- `docs/reference/kama-architecture.md`：参考仓库架构、请求生命周期与六大核心模块 + 示例应用的文件/符号指针。
- `docs/reference/kama-pitfalls.md`：参考仓库已知缺陷、并发/内存隐患与自研避坑清单。
- `CMakeLists.txt` / `CMakePresets.json` / `cmake/`：自研 C++17 构建系统、四套 Ninja+Clang 预设（`debug`、`release`、`asan-ubsan`、`tsan`）及备用 `gcc-release` 预设。
- `docker/Dockerfile` / `scripts/dev-container.sh` / `scripts/gen-dev-cert.sh` / `scripts/verify-sanitizers.sh`：Ubuntu 24.04 Linux 开发容器、本地自签 TLS 证书生成与 Sanitizer 自动化验证脚本。
- `include/httpserver/` / `src/` / `examples/` / `tests/`：自研核心静态库 `httpserver_core`（别名 `httpserver::core`）、示例服务入口与 `unit`/`integration` 双层 GoogleTest 套件。
- `benchmarks/`：只读 Linux 裸机预检脚本（`preflight.sh`）、6 场景压测脚本（`scripts/`）、一键压测运行器（`run-benchmarks.sh`）与正式压测报告模板（`REPORT_TEMPLATE.md`）；原始结果目录 `benchmarks/results/` 已纳入 `.gitignore`。
- `Kama-HTTPServer/`：只读参考仓库（基于 Muduo + OpenSSL + MySQL Connector/C++ + nlohmann/json 的 HTTP 服务框架及五子棋示例）。

## 一级导航指针

| 任务 / 关注主题 | 先读指针文档 | 参考仓库核心入口路径 |
| --- | --- | --- |
| 全局概览 / 快速定位符号 | `docs/INDEX.md` | `Kama-HTTPServer/CMakeLists.txt` |
| HTTP 协议解析与服务器核心 (`HttpServer` / `HttpContext` / `HttpRequest` / `HttpResponse`) | `docs/reference/kama-architecture.md#1-http-核心与报文解析模块` | `Kama-HTTPServer/HttpServer/include/http/` |
| 静态与正则动态路由 (`Router` / `RouterHandler`) | `docs/reference/kama-architecture.md#2-路由模块-router` | `Kama-HTTPServer/HttpServer/include/router/` |
| 中间件链与 CORS (`Middleware` / `MiddlewareChain` / `CorsMiddleware`) | `docs/reference/kama-architecture.md#3-中间件模块-middleware` | `Kama-HTTPServer/HttpServer/include/middleware/` |
| 会话管理 (`Session` / `SessionManager` / `SessionStorage`) | `docs/reference/kama-architecture.md#4-会话管理模块-session` | `Kama-HTTPServer/HttpServer/include/session/` |
| SSL/TLS 安全通信 (`SslConfig` / `SslContext` / `SslConnection`) | `docs/reference/kama-architecture.md#5-ssltls-安全通信模块-ssl` | `Kama-HTTPServer/HttpServer/include/ssl/` |
| 数据库连接池与工具 (`DbConnectionPool` / `DbConnection` / `MysqlUtil` / `FileUtil` / `JsonUtil`) | `docs/reference/kama-architecture.md#6-数据库连接池与工具模块-utils` | `Kama-HTTPServer/HttpServer/include/utils/` |
| 业务应用接入示例 (`GomokuServer` + Handlers + 静态资源 + HTTPS 测试客户端) | `docs/reference/kama-architecture.md#7-示例应用与客户端-webapps--examples` | `Kama-HTTPServer/WebApps/GomokuServer/` |
| 自研设计前必读避坑清单 | `docs/reference/kama-pitfalls.md` | — |
| Linux 裸机预检、6 场景压测套件与报告模板 | `benchmarks/REPORT_TEMPLATE.md` | `benchmarks/preflight.sh`、`benchmarks/run-benchmarks.sh`、`benchmarks/scripts/` |

## Agent 协作与导航维护规范

1. **渐进式读取**：按 `AGENTS.md` → `docs/INDEX.md` → 具体文档/目标参考文件的顺序读取，只加载当前任务所需的上下文。
2. **同步维护导航指针**：每次新增自研模块、重要设计文档（如未来的 `docs/design/`）或调整目录结构时，同步更新 `AGENTS.md` 与 `docs/INDEX.md` 中的导航指针。
3. **跨平台提醒**：`Kama-HTTPServer/` 依赖 Linux 专属的 `muduo`（基于 `epoll`/`eventfd`/`timerfd`）以及硬编码的 Linux MySQL 头文件路径（`/usr/include/mysql-cppconn-8`、`/usr/include/mysql`）。当前开发宿主机为 macOS，在设计自研网络层与构建系统前，必须先与用户确认目标运行平台（macOS 本地 / Linux / 跨平台抽象）。

## Agent skills

### Issue tracker

Local markdown files under `.scratch/<feature-slug>/`. See `docs/agents/issue-tracker.md`.

### Triage labels

Default five canonical roles (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`). See `docs/agents/triage-labels.md`.

### Domain docs

Single-context layout (`GLOSSARY.md` + `docs/adr/` at repo root). See `docs/agents/domain.md`.

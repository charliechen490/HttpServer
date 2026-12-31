# AGENTS.md

`/Users/charlie/repos/HttpServer/` 的 Agent 全局约束与入口导航。本仓库是纯 Linux C++17 HTTP/HTTPS 服务框架（宿主机 macOS 通过 Docker Ubuntu 24.04 容器构建与测试）。

## 硬性约束

1. **`Kama-HTTPServer/` 严格只读**：不得对其内部任何文件执行修改、新增、删除、格式化或提交操作。
2. **完全自研实现**：自研源码、构建、测试与文档均维护在仓库根目录下；借鉴 `Kama-HTTPServer/` 架构前先核对 `docs/reference/kama-pitfalls.md`，不复制其实现代码。
3. **改动后同步检查与索引**：新增/重命名模块时同步更新 `docs/INDEX.md`；提交前运行 `./scripts/check.sh`。

## 常用命令（Build / Test / Check）

```bash
# 1. 静态护栏检查（macOS 宿主机快速运行；Linux/容器内加 --require-shellcheck）
./scripts/check.sh

# 2. 单容器快循环单测（debug 预设默认开启 -Werror，ccache 自动跨 worktree 复用）
./scripts/dev-container.sh bash -lc 'cmake --preset debug && cmake --build --preset debug --target httpserver_unit_tests && ctest --preset debug -R <TestSuite>'

# 3. 完整 Sanitizer 门禁（ASan+UBSan+LSan 与 TSan）及压测脚本冒烟
./scripts/dev-container.sh ./scripts/verify-sanitizers.sh --repeat=5
./scripts/dev-container.sh ./scripts/smoke-benchmarks.sh --build
```

## 导航指针

| 关注主题 | 查阅文档 |
| --- | --- |
| 自研模块路径索引（`net`/`transport`/`http`/`router`/`middleware`/`session`/`log`/`metrics`） | `docs/INDEX.md` |
| 核心领域术语与不可违背的架构决策 | `GLOSSARY.md`、`docs/adr/` |
| 代码评审判断规范（`/code-review` 必读；机械检查由 `scripts/check.sh` 负责） | `CODING_STANDARDS.md` |
| Linux 裸机预检、6 场景压测套件与报告模板 | `benchmarks/REPORT_TEMPLATE.md` |
| 只读参考仓库结构与避坑清单（仅在对照参考实现时读取） | `docs/reference/kama-pitfalls.md`、`docs/reference/kama-architecture.md` |

## Agent skills

### Issue tracker

Local markdown files under `.scratch/<feature-slug>/`. See `docs/agents/issue-tracker.md`.

### Triage labels

Default five canonical roles (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`). See `docs/agents/triage-labels.md`.

### Domain docs

Single-context layout (`GLOSSARY.md` + `docs/adr/` at repo root). See `docs/agents/domain.md`.

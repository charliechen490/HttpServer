# Audit Hardening & Hot-Path Optimization Spec

本目录记录基于全仓 `/ponytail-audit` 审计结果拆分出的 6 个端到端垂直切片工单，覆盖安全性与正确性加固、可观测性闭环、静态文件条件缓存以及热路径零拷贝与低分配优化。

## 依赖拓扑

- 可立即并行启动的独立工单：`01`、`02`、`03`、`04`
- `05` 依赖 `02`（确保在开启 `TCP_NODELAY` 后的稳定网络基线上评估吞吐/尾延迟）与 `03`（核心连接与事件循环热路径先落定指标与异常日志改动，避免冲突）
- `06` 依赖 `05`（在网络/缓冲层热路径定型后叠加 HTTP 解析、路由与中间件减分配，并统一做同机 ABBA 压测对照）

## 工单索引

1. `issues/01-session-isolation-memory-cap-and-expiry-consistency.md`
2. `issues/02-startup-fail-fast-tls-key-guard-and-tcp-nodelay.md`
3. `issues/03-observability-500-logging-injection-guard-and-max-conn-metric.md`
4. `issues/04-static-file-etag-304-eperm-and-error-helper-dedup.md`
5. `issues/05-io-tls-zero-copy-lazy-buffer-and-wakeup-coalescing.md`
6. `issues/06-http-request-router-allocation-and-hotpath-header-trim.md`

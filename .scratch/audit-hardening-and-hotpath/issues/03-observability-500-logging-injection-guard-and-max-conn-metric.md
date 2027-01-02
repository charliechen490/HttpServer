# 03: 可观测性闭环——异常 500 诊断日志、防日志引号注入与满载拒连指标

**What to build:** 消除生产排障中的三个可观测性盲区：I/O 线程与 **Worker Pool** 捕获业务或中间件未处理异常返回 `500` 时，同时记录包含脱敏路径与异常信息的 `ERROR` 日志并确保访问日志中间件不会因栈展开而漏记该次 `500` 请求；访问日志中双引号包裹的请求派生字段正确转义 `\` 与 `"`，阻断结构化日志伪造；**Main Loop** 因连接数达到 `maxConnections` 丢弃新 **Connection** 时递增单写者计数器并通过 Prometheus 指标端点导出。

**Blocked by:** None (can start immediately)

**Status:** ready-for-agent

## Acceptance Criteria

- [ ] 当 I/O 线程或 **Worker Pool** 中的中间件或路由处理器抛出 `std::exception` 或未知异常时，在保持向客户端返回干净 `500 Internal Server Error` 且有序关闭 **Connection** 的前提下，若已配置异步日志器则输出包含 HTTP 方法、脱敏路径与异常摘要的 `ERROR` 日志。
- [ ] 启用访问日志中间件时，下游抛出未处理异常仍会记录一条 `status=500` 的访问日志（不因异常栈展开而静默丢失），且不重复输出或破坏原有异常处理语义。
- [ ] 访问日志对写入双引号内的客户端字段（如 `ua="..."`）同时转义反斜杠与双引号，构造含 `"` 或 `\` 的 `User-Agent` 无法闭合引号或注入伪造的 `status=`/`path=` 字段。
- [ ] **Main Loop** 达到 `maxConnections` 拒绝接入新 **Connection** 时递增缓存行对齐的单写者计数器，在指标快照与 Prometheus `/metrics` 文本中以 `httpserver_rejected_max_connections_total` 导出。
- [ ] 补齐单元测试与集成测试覆盖上述 4 项行为，同步更新可观测性 API 文档并通过 `./scripts/check.sh`、Debug（`-Werror`）及 ASan/TSan 验证。

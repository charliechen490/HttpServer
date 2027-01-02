# 04: 静态文件条件缓存（ETag / 304）、EPERM 统一映射与底层错误工具去重

**What to build:** 补强静态文件服务的 HTTP 缓存效率与受限目录安全性，并清理核心库内重复的错误格式化样板代码：静态文件响应基于文件元数据输出弱 `ETag` 并支持 `If-None-Match` 条件请求直接返回无包体的 `304 Not Modified`；将 `EPERM` 纳入统一 `404 Not Found` 映射避免外部探测容器/ACL 受限路径误报 `500`；将网络与日志模块重复实现的 `strerror_r` 平台适配与错误输出辅助收拢到单一内部实现。

**Blocked by:** None (can start immediately)

**Status:** ready-for-agent

## Acceptance Criteria

- [ ] 静态文件服务对 `GET` 与 `HEAD` 正常响应输出基于文件修改时间与字节大小生成的弱 `ETag`（形如 `W/"<mtime>-<size>"`）。
- [ ] 当请求携带与当前文件匹配的 `If-None-Match`（支持单值、逗号列表及 `*`）时，`GET` 与 `HEAD` 均返回 `304 Not Modified` 且携带 `ETag`、不读取文件正文、不输出响应体；未匹配时按原有流程返回 `200 OK` 与完整正文。
- [ ] 目录遍历或打开目标文件返回 `EPERM` 时与 `EACCES` 同样映射为通用 `404 Not Found`，不产生 `500` 响应或 `status5xx` 指标污染。
- [ ] 网络与日志模块复用同一份内部 `errno` 字符串化与错误消息写入辅助函数，消除重复平台分支实现且保持零公开头污染。
- [ ] 补齐静态文件 `ETag`/`304` 与 `EPERM` 单元及集成测试，同步更新静态文件参考文档并通过 `./scripts/check.sh`、Debug（`-Werror`）与 ASan/TSan 门禁。

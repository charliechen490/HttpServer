# 11: 裸机评估响应序列化与路由匹配优化

**What to build:** 在可用的裸机 Linux 主机上分别评估响应序列化与路由匹配候选项，依据前后对照数据决定每项是否合入。

**Status:** needs-info

**待补信息**：可执行压测的裸机 Linux 主机或同机前后对照数据。报告格式见 [裸机压测报告模板](../../../benchmarks/REPORT_TEMPLATE.md)。

## Acceptance Criteria

- [ ] 以 `Connection::finalizeAndSendResponse()` 每次构造的 4 KiB `Buffer` 为基线，评估缓冲复用对分配和每连接驻留内存的影响。单独衡量 `HttpResponse::serializeTo()` 中用 `std::to_chars` 写入状态码与内容长度的效果。
- [ ] 对照 `Router::match()` 每次构造路径段 `std::vector` 的实现，评估使用路径游标移除静态路由分配的收益。保持空段、尾斜杠、参数及通配路由回退和方法分发语义。
- [ ] 用相同的裸机、Release 配置、客户端参数与 CPU 绑定重复跑基线和各候选项。记录吞吐、尾延迟、分配、驻留内存与错误数。仅合入收益超过轮间波动且通过相关功能回归的候选项。

## Comments

- 从工单 [10](10-post-correctness-dedup-and-hotpath-cleanup.md) 拆出。当前验证环境为 macOS Docker，裸机对照数据待补。

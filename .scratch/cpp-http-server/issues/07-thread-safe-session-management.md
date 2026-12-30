# 高并发线程安全 Session 管理与安全 Cookie 机制

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 03
Blocking-Links: [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md)

## Question

结合 [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md) 的多线程并发模型，并对照 `docs/reference/kama-pitfalls.md` 第 4 节，把 Session 模块打造成展示"共享可变状态高并发控制与线程安全"的标杆组件：

1. **分片并发存储（`MemorySessionStorage`）锁架构**：为避免全局单把互斥锁在高并发下成为争用瓶颈，采用固定桶数的**分片读写锁（Sharded `std::shared_mutex`）**还是其他并发结构？`SessionStorage` 抽象接口如何设计，使内存分片实现既高效又不泄露锁细节？
2. **单个 `Session` 对象的并发读写语义**：同一用户的多个并发请求（如页面同时发起多个 AJAX 请求落到不同 I/O 或工作线程）同时读写同一个 `Session` 实例时，是在 `Session` 内部持锁保护键值表（支持 `std::string` 或类型安全 `std::variant` 值？），还是采用快照/写回语义？修改或删除键值时如何与存储层同步刷新？
3. **过期淘汰策略**：采用"读取时惰性淘汰 + 分片轮询定时清理（复用 `EventLoop` 定时器或低频清理任务）"还是时间轮/最小堆索引？如何在不长时间锁死整个存储的前提下回收大批量过期会话？
4. **CSPRNG 会话 ID 与安全 Cookie 解析/下发**：使用 OpenSSL `RAND_bytes` / `RAND_priv_bytes`（具体多线程安全保证与返回值校验已从 TLS 调研 Ticket `02` 移交至本票核实）生成多少字节熵的 Session ID？如何编写严格的 `Cookie` 请求头键值解析器（精确按 `;` 与 `=` 切分并修剪 OWS 空白，防止 `mysessionId=` 子串误匹配）以及支持 `HttpOnly`、`Secure`、`SameSite`、`Max-Age`、`Path` 的 `Set-Cookie` 构建器？

## Answer

经两轮访谈、OpenSSL 3 官方 `RAND_priv_bytes(3)` 文档核实与并发锁序复核，高并发线程安全 **Session** 管理与安全 Cookie 架构契约收敛如下（同步在 `GLOSSARY.md` 补充 `Session` 词条，不新增 ADR）：

1. **分片并发存储（`MemorySessionStorage`）与精确 `activeSessions_` 原子 CAS 预占**：
   - **64 分片读写锁 + 防伪共享**：`MemorySessionStorage` 维护固定 `kShardCount = 64`（2 的幂）个分片，每个分片按 **`alignas(64)`** 缓存行对齐（消除多核 **Sub Loop** 与 **Worker Pool** 并发写锁时的 False Sharing），内部持有独立 `std::shared_mutex` + `std::unordered_map<std::string, std::shared_ptr<Session>>`；按 `hash(sessionId) & (kShardCount - 1)` 路由分片，读路径持 `std::shared_lock`，写/删/清理持 `std::unique_lock`。
   - **纯行为 `SessionStorage` 抽象接口**：对外仅暴露 `get(id)`、`put(id, session)`、`erase(id)`、`sweepShard(shardIdx, now, maxEvict)` 等行为方法，绝不向外部泄露锁或分片内部细节。
   - **严格 1-to-1 变更返回与 `maxSessions` 防泛洪**：默认 `maxSessions = 100,000`，配套原子计数 `activeSessions_`。`put()` 在分片 `unique_lock` 内采用 **`try_emplace` 仅插不覆**并返回 `bool inserted`；`erase()` 返回 `bool erased`；`sweepShard()` 返回精确 `size_t evicted`；读时惰性淘汰仅在 `unique_lock` 二次校验删除成功后扣减 `1`。创建新会话前通过原子 CAS 循环预占 `activeSessions_` 名额（触顶先顺手清扫目标分片再重试一次，仍满则拒建）；若后续 `put()` 返回 `false` 或失败则立即回滚预占名额，从数学上杜绝计数漂移与无符号下溢。

2. **单 `Session` 细粒度内部锁、无嵌套锁层级与 `regenerateId()` 锁序**：
   - **共享实例 + 严格无嵌套锁层级**：`MemorySessionStorage::get(id)` 在分片 `shared_lock` 下查到并拷贝 `std::shared_ptr<Session>` 后**立即释放分片锁**；**严禁持有分片锁期间获取 `Session::mutex`，亦严禁持有 `Session::mutex` 期间回查分片锁**，从结构上根除死锁。
   - **细粒度键值读写与防复活**：单个 `Session` 内部持独立 `mutable std::mutex` 保护 `std::unordered_map<std::string, std::string>` 键值表（首版值类型收敛为 `std::string`，且不额外增设单会话键值数/字节数配置项，靠 `maxSessions` 与 HTTP `maxBodyBytes` 兜底），同用户多并发 AJAX 请求修改不同 key 零 Lost Update，且彻底消除参考项目 `remove()`/`clear()` 漏刷存储的问题；所有写操作（`set`/`remove`/`clear`）须在持有 `Session::mutex` 时检查 `destroyed_`，已销毁则拒绝写入并返回 `false`。
   - **`regenerateId()` 安全单分片锁序（防 AB-BA 死锁与误踢用户）**：先生成新 ID 并用原子 CAS 预占名额（失败则原会话完好无损）→ 仅锁旧 `Session::mutex`，核验 `!destroyed_`、拷贝键值至以当前 `now` 重置 `createdAt`/`expiresAt = now + ttl` 的全新 `Session`（贴合登录提权语义）并置旧 `destroyed_ = true` → 释放旧锁 → `put(newId, newSession)` → `erase(oldId)`（`put` 失败则回滚预占名额）。

3. **单调时钟过期、CAS 门控滑动续期与 Main Loop 增量分片清理**：
   - **单调时钟与双期限**：全部过期时间基于 `std::chrono::steady_clock`（不受系统校时回拨影响），以 `std::atomic<int64_t>` 存毫秒时间戳 `expiresAtMs_`（无锁读检），并叠加可选绝对生命期上限 `maxLifetime`（默认 `24h`）。
   - **CAS 门控滑动续期与浏览器 `Max-Age` 同步**：访问命中且剩余寿命 `< ttl / 2` 时，计算 `newExpiry = min(now + ttl, createdAt + maxLifetime)`；仅当 `newExpiry > oldExpiry` **且剩余绝对生命期 `newExpiry - now >= 1s`**（防止整数秒截断成 `0` 误发 `Max-Age=0` 删掉仍在有效毫秒内的会话）时，经原子 CAS 更新 `expiresAtMs_`；仅**成功推进 `expiresAtMs_` 的那一次请求**在 `RequestContext` 打上续期下发标记，后置补发一次同步的 `Set-Cookie`（`Max-Age = min(ttl, remainingMaxLifetime)`），兼顾前后端一致与避免并发 AJAX 重复发 Cookie。
   - **惰性淘汰 + 复用 Main Loop 低频增量清理**：读路径命中过期会话时，释放 `shared_lock` 后重取分片 `unique_lock` 并**二次核验指针同一性与过期态**（防并发替换 ABA）后删除并扣减 `activeSessions_`；复用 **Main Loop** 既有定时器低频轮询清理（默认每 `1s` 扫 `4` 个分片、约 `16s` 轮完 64 分片，单分片严守 `maxEvict` 上限防突发批量过期阻塞 `accept`），**不新增后台清理线程**。

4. **OpenSSL 3 `RAND_priv_bytes` 会话 ID、严格 `Cookie` 解析与安全 `Set-Cookie`**：
   - **CSPRNG 会话 ID**：调用 OpenSSL 3 **`RAND_priv_bytes(buf, 32)`**（线程局部 `<private>` DRBG，与 `RAND_bytes` 隔离且多线程热路径免全局锁竞争）生成 **32 字节（256-bit 熵）** 编码为 **64 字符小写十六进制**；严格校验返回值 **`== 1`**（`0` / `-1` 均直接报错，绝不降级到 `std::mt19937`）。
   - **严格 `Cookie` 解析（RFC 6265 §5.4）**：遍历 `req.headers().getAll("cookie")`，按 `;` 拆 `cookie-pair`、按首个 `=` 拆键值并修剪两端 OWS，执行**精确全等键名匹配**（杜绝 `mysessionId=` 子串误匹配）；**若请求中出现多于 1 个同名 session Cookie，直接视为歧义拒绝加载**（防多 Path/子域与 cookie-tossing）；查表前先快速校验 64 字符小写十六进制合法格式，非法格式直接忽略不碰分片锁。
   - **安全 `Set-Cookie` 与防会话固定**：支持 `HttpOnly`（默认 `true`）、`Path`（默认 `"/"`）、`SameSite`（`Strict`/`Lax`/`None`，默认 `Lax`；**启动期 fail-fast 校验 `SameSite::None` 必须配合 `Secure == true`**）、`Secure`（HTTPS 默认 `true`，明文 HTTP 演示可配 `false`）、`Max-Age`，统一通过 `HeaderMap::add("set-cookie", ...)` 追加；销毁下发空值与 `Max-Age=0` 时**必须复用与创建完全一致的 `Path`/`HttpOnly`/`Secure`/`SameSite` 属性**；对客户端发来的未知 Session ID 绝不沿用建会话。

5. **可选 `SessionMiddleware` 懒加载接入、单态下发收口与停机销毁屏障**：
   - **懒加载 + 按需显式创建**：在 `RequestContext` 上新增会话访问入口（绑定 `SessionManager*` 与已加载的 `std::shared_ptr<Session>`）；挂载线程安全的全局 `SessionMiddleware` 后，仅当请求带合法格式 Cookie 且命中有效会话时才加载，**绝不为匿名或无效 Cookie 请求自动创建会话**（静态资源与压测接口零创建、零写锁争用）；业务按需显式调用 `createSession()` / `getOrCreateSession()` / `regenerateSession()` / `destroySession()`。
   - **单次请求单一 `CookieAction` 收口**：在 `RequestContext` 维护单一状态枚举（`Unchanged` / `EmitCookie` / `ClearCookie`）统一归并单次请求内的创建、轮换、滑动续期与注销，确保洋葱后置阶段最多只输出一条最终 `Set-Cookie`。
   - **停机生命周期屏障**：由 `Server` 持有 `std::shared_ptr<SessionManager>`（或确保宿主生命周期严格长于 `Server`）；停机时必须先取消 **Main Loop** 清理定时器，待所有 **Sub Loop** 与 **Worker Pool** 线程全部 `join()` 完成后，再销毁 `SessionManager` 与 `SessionStorage`。
   - **TSan/ASan 并发验收护栏**：将“同用户多线程并发对同一 `Session` 执行 `set`/`get`/`remove`/`regenerateId`/`destroy`，叠加并发 `sweepShard`、读时惰性过期、`maxSessions` 触顶抢占及优雅停机销毁屏障”列为本模块 GoogleTest + TSan/ASan 必测场景。

# 21: 64 分片线程安全 Session 管理、安全 Cookie 与 SessionMiddleware

**What to build:** 交付高并发缓存行对齐分片 **Session** 存储、单 **Session** 无嵌套细粒度锁、OpenSSL 3 CSPRNG 会话 ID、RFC 6265 严格 Cookie 解析与下发、基于 **Main Loop** 定时器的增量分片清理、懒加载 `SessionMiddleware` 以及停机销毁屏障接入。

**Blocked by:** 19: 三阶段优雅停机、Drain Window 与最外层销毁屏障

**Status:** done

- [x] `MemorySessionStorage` 实现纯行为 `SessionStorage` 接口（不泄露锁与分片细节），维护 `64` 个 `alignas(64)` `std::shared_mutex` 分片；`put()` 用 `try_emplace` 仅插不覆并返回 `inserted`，`erase()` 返回 `erased`，`sweepShard()` 返回精确 `evicted`；默认 `maxSessions = 100,000` 配合原子 CAS `activeSessions_` 预占（触顶先清扫目标分片重试一次，仍满拒建，插入失败回滚预占），实时计入 `Server::metricsSnapshot()`。
- [x] 读命中拷贝 `std::shared_ptr<Session>` 后立即释放分片锁，严禁分片锁与 **Session** 内部 `std::mutex` 互相嵌套；所有写操作锁内校验 `destroyed_` 防复活；`regenerateId()` 先生成新 ID 并预占名额，再仅锁旧会话核验未销毁、拷贝键值至以当前时刻重置 `createdAt`/`expiresAt` 的新会话并置旧 `destroyed_ = true`，释放旧锁后写入新 ID 再删除旧 ID（写入失败回滚预占）。
- [x] 过期时间基于 `steady_clock` 原子毫秒时间戳 `expiresAtMs_` 与绝对 `maxLifetime`（默认 `24h`）；命中且剩余寿命 `< ttl / 2` 时经原子 CAS 推进（仅当绝对剩余 `>= 1s` 时更新并当次补发同步 `Set-Cookie` 防误发 `Max-Age=0`）；读到过期项释放读锁重取写锁并二次校验指针同一性与过期态（防 ABA）后淘汰；复用 **Main Loop** 定时器低频增量轮询清理（默认每秒 `4` 分片、单分片严守 `maxEvict` 上限，零额外线程）；`SessionManager` 支持可选注入时钟可调用对象（默认 `steady_clock::now`）供 `unit` 层确定性验证。
- [x] 使用 OpenSSL 3 `RAND_priv_bytes(32)`（校验返回值 `== 1`）编码为 `64` 字符小写十六进制会话 ID；RFC 6265 严格 `Cookie` 解析器遍历多行头精确匹配键名、拒收同名重复 Cookie 并在触碰分片锁前校验 64 字符格式；`Set-Cookie` 默认 `HttpOnly`、`Path="/"`、`SameSite=Lax`（`SameSite=None` 未配 `Secure` 启动期 fail-fast），注销复用一致属性并通过 `HeaderMap::add` 追加。
- [x] 可选全局 `SessionMiddleware` 仅按合法有效 Cookie 懒加载（绝不为匿名或无效请求自动建会话），在 `RequestContext` 上以单一 `CookieAction`（`Unchanged`/`EmitCookie`/`ClearCookie`）收口至多输出一条 `Set-Cookie`；停机先取消 **Main Loop** 清理定时器，待全部 Loop 与 **Worker Pool** `join()` 后再销毁 `SessionManager` 与存储。
- [x] 确定性时钟 `unit` 测试与同用户高并发混合操作（并发 `set`/`get`/`remove`/`regenerateId`/`destroy` + 并发 `sweepShard` + `maxSessions` 触顶抢占 + 停机销毁屏障）`integration` 测试全部通过 `asan-ubsan` 与 `tsan`。

## Comments

- Implemented `include/httpserver/session/{cookie,session,session_storage,session_manager,session_middleware}.h` and `src/session/{cookie,session,memory_session_storage,session_manager,session_middleware}.cpp` with zero Linux/OpenSSL headers leaked into `include/httpserver/**` and zero `nlohmann/json` dependency in `httpserver_core`.
- Integrated `CookieAction` single-`Set-Cookie` state machine into `RequestContext`, `ServerConfig::sessionManager` validation and live `metricsSnapshot().activeSessions` reporting into `Server`, and incremental sweep timer (cancelled immediately on drain) into `MainLoop`.
- Added deterministic-clock unit tests in `tests/unit/session_and_cookie_test.cpp` and concurrent loopback integration tests in `tests/integration/session_integration_test.cpp`.
- Verified with `./scripts/dev-container.sh ./scripts/verify-sanitizers.sh --repeat=1` (ASan+UBSan+LSan & TSan, `-Werror`).

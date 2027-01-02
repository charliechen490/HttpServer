# Reference：Session 与 Cookie

本页记录 RFC 6265 Cookie 工具、线程安全 `Session`、64 分片 `SessionStorage`、`SessionManager` 与 `SessionMiddleware` 的全部公开导出。

---

## CookieSameSite

```cpp signature
#include "httpserver/session/cookie.h"

enum class CookieSameSite : std::uint8_t {
    kLax,
    kStrict,
    kNone,
};
```

`Set-Cookie` 的 `SameSite` 属性枚举。选择 `kNone` 时 `CookieConfig::secure` 必须为 `true`。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## CookieConfig

```cpp signature
#include "httpserver/session/cookie.h"

struct CookieConfig {
    std::string name = "SID";
    std::string path = "/";
    bool httpOnly = true;
    CookieSameSite sameSite = CookieSameSite::kLax;
    bool secure = false;
};
```

Session Cookie 属性配置。启用 HTTPS 的服务应将 `secure` 设为 `true`；注销时 `formatClearCookie()` 复用完全一致的属性以保证浏览器正确清除。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## CookieParseStatus

```cpp signature
#include "httpserver/session/cookie.h"

enum class CookieParseStatus : std::uint8_t {
    kAbsent,
    kFound,
    kInvalid,
};
```

`parseSessionCookie()` 的解析状态：`kAbsent` 未携带目标 Cookie，`kFound` 精确匹配到唯一合法的 64 字符小写十六进制会话 ID，`kInvalid` 出现同名重复 Cookie 或格式非法。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## CookieParseResult

```cpp signature
#include "httpserver/session/cookie.h"

struct CookieParseResult {
    CookieParseStatus status = CookieParseStatus::kAbsent;
    std::string value;
};
```

`parseSessionCookie()` 的返回值；仅当 `status == CookieParseStatus::kFound` 时 `value` 持有合法会话 ID。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## validateCookieConfig

```cpp signature
#include "httpserver/session/cookie.h"

bool validateCookieConfig(const CookieConfig& config, std::string* errorOut = nullptr);
```

校验 `CookieConfig` 属性合法性：`SameSite=None` 未配 `secure == true`，或 `name`/`path` 含非法字符时返回 `false` 并写入 `errorOut`。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## isValidSessionIdFormat

```cpp signature
#include "httpserver/session/cookie.h"

bool isValidSessionIdFormat(std::string_view id) noexcept;
```

严格校验字符串是否为 64 字符小写十六进制（`[0-9a-f]{64}`），在触及分片锁前过滤伪造与异常输入。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## parseSessionCookie

```cpp signature
#include "httpserver/session/cookie.h"

CookieParseResult parseSessionCookie(const HeaderMap& headers, std::string_view cookieName);
```

按 RFC 6265 遍历 `headers.getAll("cookie")` 的全部 `Cookie` 头，精确匹配 `cookieName`，将同名重复或不符合 64 字符小写十六进制格式的值判定为 `CookieParseStatus::kInvalid`。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## formatSetCookie

```cpp signature
#include "httpserver/session/cookie.h"

std::string formatSetCookie(const CookieConfig& config,
                            std::string_view sessionId,
                            std::int64_t maxAgeSeconds);
```

按 `config` 与 `maxAgeSeconds` 生成标准 `Set-Cookie` 头值。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## formatClearCookie

```cpp signature
#include "httpserver/session/cookie.h"

std::string formatClearCookie(const CookieConfig& config);
```

生成空值且 `Max-Age=0` 的注销用 `Set-Cookie` 头值，完整复用 `config` 的 `Path`、`HttpOnly`、`SameSite` 与 `Secure` 属性。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## Session

```cpp signature
#include "httpserver/session/session.h"

class Session {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kDefaultMaxDataBytes = 16U * 1024U;

    Session(std::string id,
            Clock::time_point createdAt,
            Clock::time_point expiresAt,
            std::unordered_map<std::string, std::string> initialData = {},
            std::size_t maxDataBytes = kDefaultMaxDataBytes);

    const std::string& id() const noexcept;
    Clock::time_point createdAt() const noexcept;
    Clock::time_point expiresAt() const noexcept;
    std::size_t maxDataBytes() const noexcept;
    std::size_t dataBytes() const noexcept;

    bool tryExtendExpiry(Clock::time_point expected, Clock::time_point newExpiry) noexcept;

    std::optional<std::string> get(const std::string& key) const;
    bool set(std::string key, std::string value);
    bool remove(const std::string& key);
    bool clear();

    bool isDestroyed() const noexcept;
    bool markDestroyed() noexcept;

    std::optional<std::unordered_map<std::string, std::string>> snapshotDataAndMarkDestroyed();
    std::unordered_map<std::string, std::string> snapshotData() const;
};
```

跨请求共享的线程安全单用户 Session 实例，不可拷贝。

- **并发纪律**：`id()`、`createdAt()` 与 `maxDataBytes()` 不可变；`expiresAt()` 与 `tryExtendExpiry()` 通过无锁原子毫秒时间戳访问；键值读写（`get`/`set`/`remove`/`clear`/`dataBytes`）与销毁状态由对象内部 `std::mutex` 保护，绝不与 `SessionStorage` 分片锁嵌套。
- **单会话字节配额**：`set()` 按键值总字节数计账（上限 `maxDataBytes()`，默认 `16 KiB`）；超出上限或发生溢出时返回 `false` 并保持已有键值不受破坏，`remove()` / `clear()` / 缩容更新会实时归还已占字节。
- **销毁语义**：`markDestroyed()` 或 `snapshotDataAndMarkDestroyed()` 将 Session 置为已销毁并立即清空内部键值容器（`dataBytes()` 归零）；后续 `set()` / `remove()` / `clear()` 均返回 `false`，`get()` 返回 `std::nullopt`，`snapshotData()` 返回空映射。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## SessionStorage

```cpp signature
#include "httpserver/session/session_storage.h"

class SessionStorage {
public:
    virtual ~SessionStorage() = default;

    virtual std::shared_ptr<Session> get(const std::string& id) const = 0;
    virtual bool put(std::shared_ptr<Session> session) = 0;
    virtual bool erase(const std::string& id) = 0;
    virtual bool removeIfSameAndExpired(
        const std::string& id,
        const std::shared_ptr<Session>& expected,
        Session::Clock::time_point now,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) = 0;
    virtual std::size_t sweepShard(
        std::size_t shardIdx,
        Session::Clock::time_point now,
        std::size_t maxEvict,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) = 0;

    virtual std::size_t shardIndexFor(const std::string& id) const noexcept = 0;
    virtual std::size_t shardCount() const noexcept = 0;
    virtual std::size_t activeSessions() const noexcept = 0;
};
```

纯行为的 Session 存储抽象接口，不暴露内部锁或容器实现细节。`put()` 必须保证只插不覆（`try_emplace` 语义）；`removeIfSameAndExpired()` 与 `sweepShard()` 统一按空闲 `expiresAt` 与可选绝对 `maxLifetime` 判定过期，前者额外执行指针身份双校验以防御并发 ABA。

`SessionStorage::activeSessions()` 统计存储条目，包含尚未移除的过期条目。进行中的结构变更全部完成后，计数与实际条目数一致。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## MemorySessionStorage

```cpp signature
#include "httpserver/session/session_storage.h"

class MemorySessionStorage final : public SessionStorage {
public:
    static constexpr std::size_t kShardCount = 64;

    MemorySessionStorage() = default;

    std::shared_ptr<Session> get(const std::string& id) const override;
    bool put(std::shared_ptr<Session> session) override;
    bool erase(const std::string& id) override;
    bool removeIfSameAndExpired(
        const std::string& id,
        const std::shared_ptr<Session>& expected,
        Session::Clock::time_point now,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override;
    std::size_t sweepShard(
        std::size_t shardIdx,
        Session::Clock::time_point now,
        std::size_t maxEvict,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override;

    std::size_t shardIndexFor(const std::string& id) const noexcept override;
    std::size_t shardCount() const noexcept override;
    std::size_t activeSessions() const noexcept override;
};
```

默认 64 分片缓存行对齐（`alignas(64)`）内存 `SessionStorage` 实现，每分片独立 `std::shared_mutex`，严禁在分片锁内获取 `Session` 内部锁。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## SessionConfig

```cpp signature
#include "httpserver/session/session_manager.h"

struct SessionConfig {
    using Clock = Session::Clock;
    using ClockFn = std::function<Clock::time_point()>;

    std::chrono::milliseconds ttl{std::chrono::hours{1}};
    std::chrono::milliseconds maxLifetime{std::chrono::hours{24}};
    std::size_t maxSessions = 100000;
    std::size_t maxSessionDataBytes = Session::kDefaultMaxDataBytes;
    std::size_t sweepShardsPerSecond = 4;
    std::size_t maxEvictPerShard = 256;
    CookieConfig cookie{};
    ClockFn clock;
};
```

`SessionManager` 的配置结构，包含空闲超时 `ttl`、绝对最长寿命 `maxLifetime`、全局 Session 上限 `maxSessions`、单会话键值总字节上限 `maxSessionDataBytes`（默认 `16 KiB`，启动期校验必须 `> 0`）、Main Loop 每秒清理分片数与单分片淘汰上限、Cookie 属性以及用于判断会话过期的可选时钟 `clock`，默认使用 `steady_clock::now`。启用后台清扫时，Main Loop 也会调用该时钟。自定义时钟必须支持并发调用。如果时钟抛出异常，Main Loop 会跳过本轮清扫并按自身单调时钟继续调度。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## SessionManager

```cpp signature
#include "httpserver/session/session_manager.h"

class SessionManager {
public:
    using Clock = Session::Clock;

    static bool validateConfig(const SessionConfig& config, std::string* errorOut = nullptr);
    static std::optional<std::string> generateSessionId();

    explicit SessionManager(SessionConfig config = {},
                            std::shared_ptr<SessionStorage> storage = nullptr);

    bool validateConfig(std::string* errorOut = nullptr) const;
    const SessionConfig& config() const noexcept;
    const CookieConfig& cookieConfig() const noexcept;

    Clock::time_point now() const;

    std::shared_ptr<Session> createSession(std::int64_t* outMaxAgeSeconds = nullptr);
    std::shared_ptr<Session> getSession(const std::string& id,
                                        bool* outShouldEmitCookie = nullptr,
                                        std::int64_t* outMaxAgeSeconds = nullptr);
    std::shared_ptr<Session> regenerateId(const std::shared_ptr<Session>& oldSession,
                                          std::int64_t* outNewMaxAgeSeconds = nullptr);
    bool destroySession(const std::shared_ptr<Session>& session);

    std::size_t sweepShard(std::size_t shardIdx, Clock::time_point now, std::size_t maxEvict);
    std::size_t sweepNextShards(Clock::time_point now, std::size_t count);

    std::size_t activeSessions() const noexcept;
    std::size_t shardCount() const noexcept;
};
```

线程安全 Session 管理器，不可拷贝。

传入已有存储前，调用方须等待进行中的结构变更完成。构造时，`SessionManager` 用存储的现有条目数初始化配额计数，默认空存储的初始计数为 `0`。接管期间，所有条目增删（包括 `put()`、`erase()`、惰性淘汰和分片清扫）都应经由该 `SessionManager` 实例以保持计数精确；同时内部采用饱和扣减、存储条目数下界对齐与静默期校准，即使发生外部存储修改也不会导致计数下溢或永久漂移。

`SessionManager::activeSessions()` 返回已占用的配额槽位数，包含尚未写入存储的预占槽位。

- **`generateSessionId()`**：使用 OpenSSL 3 `RAND_priv_bytes(32)` 生成 64 字符小写十六进制 ID，熵源失败返回 `std::nullopt`。
- **`createSession()`**：原子 CAS 预占 `maxSessions` 槽位（满时对目标分片执行一次按空闲与 `maxLifetime` 双条件淘汰的重试）；失败时自动回滚预占并返回空指针。
- **`getSession()`**：校验格式、ABA 安全惰性淘汰过期项，并在剩余寿命不足 `ttl / 2` 且有效剩余 `>= 1s` 时经 CAS 滑动续期。
- **`regenerateId()`**：无嵌套锁轮换 Session ID（重置 `createdAt` 与 `expiresAt`，保留单会话字节上限 `maxSessionDataBytes`）：先校验旧会话的存储归属、销毁状态和空闲/绝对过期，再为新会话预占槽位。满额时保留旧会话并返回空指针。预占后重新校验旧会话并移除其条目，归还旧槽位，再快照并清空旧会话数据、标毁旧会话并写入新会话。过期项经 ABA 安全淘汰。移除失败或写入失败时归还预占槽位。
- **`sweepNextShards()`**：按轮询游标增量清理指定数量的分片（统一按空闲 `expiresAt` 或绝对 `maxLifetime` 判定过期），由 Main Loop 定时驱动。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## SessionMiddleware

```cpp signature
#include "httpserver/session/session_middleware.h"

class SessionMiddleware final : public Middleware {
public:
    explicit SessionMiddleware(std::shared_ptr<SessionManager> manager);

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;
};
```

可选全局 Session 中间件。请求进入时仅在存在唯一合法 Cookie 且命中活跃 Session 时惰性绑定至 `RequestContext`，绝不为匿名/无效请求创建 Session；洋葱回溯时根据 `RequestContext::cookieAction()` 通过 `HeaderMap::add()` 至多输出一条 `Set-Cookie`。`manager` 为空或配置非法时 `validate()` 返回 `false`。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

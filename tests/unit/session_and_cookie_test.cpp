#include "httpserver/http/header_map.h"
#include "httpserver/http/request_context.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/session/cookie.h"
#include "httpserver/session/session.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/session/session_middleware.h"
#include "httpserver/session/session_storage.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>

namespace {

using httpserver::CookieConfig;
using httpserver::CookieParseResult;
using httpserver::CookieParseStatus;
using httpserver::CookieSameSite;
using httpserver::HeaderMap;

const std::string kValidIdA(64, 'a');
const std::string kValidIdB =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

TEST(CookieTest, ValidatesDefaultAndRejectsSameSiteNoneWithoutSecure) {
    CookieConfig cfg;
    std::string err;
    EXPECT_TRUE(httpserver::validateCookieConfig(cfg, &err)) << err;

    cfg.sameSite = CookieSameSite::kNone;
    cfg.secure = false;
    EXPECT_FALSE(httpserver::validateCookieConfig(cfg, &err));
    EXPECT_FALSE(err.empty());

    cfg.secure = true;
    err.clear();
    EXPECT_TRUE(httpserver::validateCookieConfig(cfg, &err)) << err;
}

TEST(CookieTest, RejectsInvalidCookieNameOrPath) {
    CookieConfig badName;
    badName.name = "SID;bad";
    EXPECT_FALSE(httpserver::validateCookieConfig(badName));

    CookieConfig emptyName;
    emptyName.name = "";
    EXPECT_FALSE(httpserver::validateCookieConfig(emptyName));

    CookieConfig badPathNoSlash;
    badPathNoSlash.path = "app";
    EXPECT_FALSE(httpserver::validateCookieConfig(badPathNoSlash));

    CookieConfig badPathSemi;
    badPathSemi.path = "/app;x";
    EXPECT_FALSE(httpserver::validateCookieConfig(badPathSemi));

    CookieConfig badPathCtrl;
    badPathCtrl.path = std::string("/app\r\n");
    EXPECT_FALSE(httpserver::validateCookieConfig(badPathCtrl));
}

TEST(CookieTest, ValidatesStrict64CharLowercaseHexFormat) {
    EXPECT_TRUE(httpserver::isValidSessionIdFormat(kValidIdA));
    EXPECT_TRUE(httpserver::isValidSessionIdFormat(kValidIdB));
    EXPECT_FALSE(httpserver::isValidSessionIdFormat(std::string(63, 'a')));
    EXPECT_FALSE(httpserver::isValidSessionIdFormat(std::string(65, 'a')));
    EXPECT_FALSE(httpserver::isValidSessionIdFormat(std::string(64, 'A')));
    EXPECT_FALSE(httpserver::isValidSessionIdFormat(std::string(63, 'a') + 'g'));
    EXPECT_FALSE(httpserver::isValidSessionIdFormat(""));
}

TEST(CookieTest, ParsesMultipleHeaderLinesWithOwsAndExactMatch) {
    HeaderMap headers;
    ASSERT_TRUE(headers.add("Cookie", "other=1; mySID=" + kValidIdA + "; foo=a=b"));
    ASSERT_TRUE(headers.add("cookie", " \t SID \t = \t " + kValidIdB + " \t ; trailing=ok"));

    const CookieParseResult res = httpserver::parseSessionCookie(headers, "SID");
    EXPECT_EQ(res.status, CookieParseStatus::kFound);
    EXPECT_EQ(res.value, kValidIdB);
}

TEST(CookieTest, AbsentWhenOnlySubstringNamePresent) {
    HeaderMap headers;
    ASSERT_TRUE(headers.add("Cookie", "mySID=" + kValidIdA + "; SID_extra=" + kValidIdB));

    const CookieParseResult res = httpserver::parseSessionCookie(headers, "SID");
    EXPECT_EQ(res.status, CookieParseStatus::kAbsent);
    EXPECT_TRUE(res.value.empty());
}

TEST(CookieTest, RejectsDuplicateCookieAcrossLinesAndSameLine) {
    HeaderMap sameLine;
    ASSERT_TRUE(sameLine.add("Cookie", "SID=" + kValidIdA + "; SID=" + kValidIdB));
    EXPECT_EQ(httpserver::parseSessionCookie(sameLine, "SID").status, CookieParseStatus::kInvalid);

    HeaderMap acrossLines;
    ASSERT_TRUE(acrossLines.add("Cookie", "SID=" + kValidIdA));
    ASSERT_TRUE(acrossLines.add("Cookie", "SID=" + kValidIdA));
    EXPECT_EQ(httpserver::parseSessionCookie(acrossLines, "SID").status,
              CookieParseStatus::kInvalid);
}

TEST(CookieTest, RejectsInvalidFormatBeforeLookup) {
    HeaderMap upperHex;
    ASSERT_TRUE(upperHex.add("Cookie", "SID=" + std::string(64, 'A')));
    EXPECT_EQ(httpserver::parseSessionCookie(upperHex, "SID").status, CookieParseStatus::kInvalid);

    HeaderMap shortVal;
    ASSERT_TRUE(shortVal.add("Cookie", "SID=deadbeef"));
    EXPECT_EQ(httpserver::parseSessionCookie(shortVal, "SID").status, CookieParseStatus::kInvalid);
}

TEST(CookieTest, FormatsSetCookieAndClearCookieWithMatchingAttributes) {
    CookieConfig cfg;
    cfg.name = "SESSION";
    cfg.path = "/api";
    cfg.httpOnly = true;
    cfg.sameSite = CookieSameSite::kStrict;
    cfg.secure = true;

    EXPECT_EQ(httpserver::formatSetCookie(cfg, kValidIdB, 1800),
              "SESSION=" + kValidIdB + "; Path=/api; Max-Age=1800; SameSite=Strict; Secure; HttpOnly");
    EXPECT_EQ(httpserver::formatClearCookie(cfg),
              "SESSION=; Path=/api; Max-Age=0; SameSite=Strict; Secure; HttpOnly");

    CookieConfig defaultCfg;
    EXPECT_EQ(httpserver::formatSetCookie(defaultCfg, kValidIdA, 60),
              "SID=" + kValidIdA + "; Path=/; Max-Age=60; SameSite=Lax; HttpOnly");
    EXPECT_EQ(httpserver::formatClearCookie(defaultCfg),
              "SID=; Path=/; Max-Age=0; SameSite=Lax; HttpOnly");
}

struct FakeClock {
    httpserver::Session::Clock::time_point current{std::chrono::seconds{1000}};

    httpserver::Session::Clock::time_point operator()() const noexcept { return current; }

    void advance(std::chrono::milliseconds delta) noexcept { current += delta; }
};

class SessionStorageProbe final : public httpserver::SessionStorage {
public:
    explicit SessionStorageProbe(std::shared_ptr<httpserver::MemorySessionStorage> inner)
        : inner_(std::move(inner)) {}

    std::shared_ptr<httpserver::Session> get(const std::string& id) const override {
        ++getCalls;
        return inner_->get(id);
    }

    bool put(std::shared_ptr<httpserver::Session> session) override {
        if (throwNextPut.exchange(false)) {
            throw std::runtime_error("injected put failure");
        }
        if (failNextPut.exchange(false)) {
            return false;
        }
        return inner_->put(std::move(session));
    }

    bool erase(const std::string& id) override {
        if (throwNextErase.exchange(false)) {
            throw std::runtime_error("injected erase failure");
        }
        return inner_->erase(id);
    }

    bool removeIfSameAndExpired(
        const std::string& id,
        const std::shared_ptr<httpserver::Session>& expected,
        httpserver::Session::Clock::time_point now,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override {
        return inner_->removeIfSameAndExpired(id, expected, now, maxLifetime);
    }

    std::size_t sweepShard(
        std::size_t shardIdx,
        httpserver::Session::Clock::time_point now,
        std::size_t maxEvict,
        std::optional<std::chrono::milliseconds> maxLifetime = std::nullopt) override {
        return inner_->sweepShard(shardIdx, now, maxEvict, maxLifetime);
    }

    std::size_t shardIndexFor(const std::string& id) const noexcept override {
        if (onShardIndex) {
            onShardIndex();
        }
        return inner_->shardIndexFor(id);
    }

    std::size_t shardCount() const noexcept override { return inner_->shardCount(); }

    std::size_t activeSessions() const noexcept override { return inner_->activeSessions(); }

    mutable std::atomic<std::size_t> getCalls{0};
    std::atomic<bool> failNextPut{false};
    std::atomic<bool> throwNextPut{false};
    std::atomic<bool> throwNextErase{false};
    std::function<void()> onShardIndex;

private:
    std::shared_ptr<httpserver::MemorySessionStorage> inner_;
};

TEST(SessionManagerTest, GeneratesUnique64CharLowercaseHexIds) {
    std::unordered_set<std::string> seen;
    for (int i = 0; i < 64; ++i) {
        const auto id = httpserver::SessionManager::generateSessionId();
        ASSERT_TRUE(id.has_value());
        EXPECT_TRUE(httpserver::isValidSessionIdFormat(*id));
        EXPECT_TRUE(seen.insert(*id).second);
    }
}

TEST(SessionManagerTest, RejectsInvalidIdBeforeTouchingStorage) {
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    auto counting = std::make_shared<SessionStorageProbe>(inner);
    httpserver::SessionManager manager({}, counting);

    EXPECT_EQ(manager.getSession("not-a-valid-session-id"), nullptr);
    EXPECT_EQ(manager.getSession(std::string(64, 'A')), nullptr);
    EXPECT_EQ(counting->getCalls.load(), 0U);
}

TEST(SessionManagerTest, SessionRejectsWritesAfterDestroy) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);

    auto s = manager.createSession();
    ASSERT_NE(s, nullptr);
    EXPECT_TRUE(s->set("user", "alice"));
    EXPECT_EQ(s->get("user"), "alice");

    EXPECT_TRUE(manager.destroySession(s));
    EXPECT_TRUE(s->isDestroyed());
    EXPECT_FALSE(s->set("user", "bob"));
    EXPECT_FALSE(s->remove("user"));
    EXPECT_FALSE(s->clear());
    EXPECT_FALSE(s->get("user").has_value());
    EXPECT_TRUE(s->snapshotData().empty());
    EXPECT_EQ(s->dataBytes(), 0U);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(manager.getSession(s->id()), nullptr);
}

TEST(SessionManagerTest, ValidatesMaxSessionDataBytesConfig) {
    httpserver::SessionConfig cfg;
    std::string err;
    EXPECT_GT(cfg.maxSessionDataBytes, 0U);
    EXPECT_EQ(cfg.maxSessionDataBytes, httpserver::Session::kDefaultMaxDataBytes);
    EXPECT_TRUE(httpserver::SessionManager::validateConfig(cfg, &err)) << err;

    cfg.maxSessionDataBytes = 0;
    EXPECT_FALSE(httpserver::SessionManager::validateConfig(cfg, &err));
    EXPECT_FALSE(err.empty());
}

TEST(SessionManagerTest, SessionEnforcesPerSessionDataByteQuota) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.maxSessionDataBytes = 16;
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);
    ASSERT_TRUE(manager.validateConfig());

    auto s = manager.createSession();
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->maxDataBytes(), 16U);
    EXPECT_EQ(s->dataBytes(), 0U);

    // 2 + 6 = 8 bytes
    EXPECT_TRUE(s->set("k1", "123456"));
    EXPECT_EQ(s->dataBytes(), 8U);

    // Inserting 2 + 7 = 9 bytes would reach 17 > 16: rejected without corrupting k1.
    EXPECT_FALSE(s->set("k2", "1234567"));
    EXPECT_FALSE(s->get("k2").has_value());
    EXPECT_EQ(s->get("k1"), "123456");
    EXPECT_EQ(s->dataBytes(), 8U);

    // Exact boundary: 8 + 8 = 16 bytes succeeds.
    EXPECT_TRUE(s->set("k2", "123456"));
    EXPECT_EQ(s->dataBytes(), 16U);

    // Updating existing key beyond cap is rejected and keeps previous value intact.
    EXPECT_FALSE(s->set("k1", "1234567"));
    EXPECT_EQ(s->get("k1"), "123456");
    EXPECT_EQ(s->dataBytes(), 16U);

    // Shrinking existing key frees bytes.
    EXPECT_TRUE(s->set("k1", "12"));
    EXPECT_EQ(s->get("k1"), "12");
    EXPECT_EQ(s->dataBytes(), 12U);

    // Removing a key frees both key and value bytes.
    EXPECT_TRUE(s->remove("k2"));
    EXPECT_EQ(s->dataBytes(), 4U);
    EXPECT_TRUE(s->set("k3", "0123456789"));
    EXPECT_EQ(s->dataBytes(), 16U);

    // Rotation preserves the configured quota and resets the old session's byte count.
    auto rotated = manager.regenerateId(s);
    ASSERT_NE(rotated, nullptr);
    EXPECT_EQ(s->dataBytes(), 0U);
    EXPECT_EQ(rotated->maxDataBytes(), 16U);
    EXPECT_EQ(rotated->dataBytes(), 16U);
    EXPECT_FALSE(rotated->set("x", "y"));
    EXPECT_EQ(rotated->get("k1"), "12");
    EXPECT_EQ(rotated->get("k3"), "0123456789");

    // clear() releases all accounted bytes.
    EXPECT_TRUE(rotated->clear());
    EXPECT_EQ(rotated->dataBytes(), 0U);
    EXPECT_TRUE(rotated->set("fresh", "0123456789a"));
    EXPECT_EQ(rotated->dataBytes(), 16U);
}

TEST(SessionManagerTest, MemoryStoragePutIsInsertOnlyAndRemoveIfSameGuardsAba) {
    const auto t0 = httpserver::Session::Clock::time_point{std::chrono::seconds{100}};
    httpserver::MemorySessionStorage storage;
    EXPECT_EQ(storage.shardCount(), 64U);

    auto s1 = std::make_shared<httpserver::Session>(kValidIdA, t0, t0 + std::chrono::seconds{10});
    auto s2 = std::make_shared<httpserver::Session>(kValidIdA, t0, t0 + std::chrono::seconds{20});

    EXPECT_TRUE(storage.put(s1));
    EXPECT_FALSE(storage.put(s2));
    EXPECT_EQ(storage.activeSessions(), 1U);
    EXPECT_EQ(storage.get(kValidIdA), s1);

    // Mismatched pointer identity must NOT evict s1 even when expired.
    EXPECT_FALSE(storage.removeIfSameAndExpired(kValidIdA, s2, t0 + std::chrono::seconds{15}));
    EXPECT_EQ(storage.activeSessions(), 1U);

    // Live session must NOT be evicted even with matching pointer.
    EXPECT_FALSE(storage.removeIfSameAndExpired(kValidIdA, s1, t0 + std::chrono::seconds{9}));
    EXPECT_EQ(storage.activeSessions(), 1U);

    // Matching pointer + expired evicts cleanly.
    EXPECT_TRUE(storage.removeIfSameAndExpired(kValidIdA, s1, t0 + std::chrono::seconds{10}));
    EXPECT_EQ(storage.activeSessions(), 0U);
    EXPECT_EQ(storage.get(kValidIdA), nullptr);
}

TEST(SessionManagerTest, SlidingRenewalWhenBelowHalfTtlAndPreventsMaxAgeZero) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::milliseconds{11500};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);

    std::int64_t initialMaxAge = 0;
    auto s = manager.createSession(&initialMaxAge);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(initialMaxAge, 10);

    // At +4s, remaining = 6s (>= 5s = ttl/2): no renewal.
    clock->advance(std::chrono::seconds{4});
    bool shouldEmit = false;
    std::int64_t renewedMaxAge = -1;
    ASSERT_NE(manager.getSession(s->id(), &shouldEmit, &renewedMaxAge), nullptr);
    EXPECT_FALSE(shouldEmit);

    // At +6s, remaining = 4s (< 5s): renews up to maxLifetime (+11.5s => remainingMax = 5.5s).
    clock->advance(std::chrono::seconds{2});
    ASSERT_NE(manager.getSession(s->id(), &shouldEmit, &renewedMaxAge), nullptr);
    EXPECT_TRUE(shouldEmit);
    EXPECT_EQ(renewedMaxAge, 5);
    EXPECT_EQ(s->expiresAt(),
              s->createdAt() + std::chrono::milliseconds{11500});

    // Immediate repeated read: already at maxLifetime, no duplicate Set-Cookie.
    shouldEmit = true;
    ASSERT_NE(manager.getSession(s->id(), &shouldEmit, &renewedMaxAge), nullptr);
    EXPECT_FALSE(shouldEmit);

    // Advance past maxLifetime - 1s: still valid for 500ms, never emits Max-Age=0.
    clock->advance(std::chrono::milliseconds{5000});
    shouldEmit = true;
    ASSERT_NE(manager.getSession(s->id(), &shouldEmit, &renewedMaxAge), nullptr);
    EXPECT_FALSE(shouldEmit);

    // Advance to maxLifetime: expired and lazily evicted.
    clock->advance(std::chrono::milliseconds{500});
    EXPECT_EQ(manager.getSession(s->id()), nullptr);
    EXPECT_EQ(manager.activeSessions(), 0U);
}

TEST(SessionManagerTest, SubSecondSessionsReportMaxAgeOneAndExpireAtTtl) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::milliseconds{800};
    cfg.maxLifetime = std::chrono::seconds{5};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);
    ASSERT_TRUE(manager.validateConfig());

    std::int64_t initialMaxAge = 0;
    auto s = manager.createSession(&initialMaxAge);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(initialMaxAge, 1);

    clock->advance(std::chrono::milliseconds{500});
    bool shouldEmit = true;
    ASSERT_EQ(manager.getSession(s->id(), &shouldEmit), s);
    EXPECT_FALSE(shouldEmit);

    std::int64_t rotatedMaxAge = 0;
    auto rotated = manager.regenerateId(s, &rotatedMaxAge);
    ASSERT_NE(rotated, nullptr);
    EXPECT_EQ(rotatedMaxAge, 1);

    clock->advance(std::chrono::milliseconds{799});
    EXPECT_EQ(manager.getSession(rotated->id()), rotated);
    clock->advance(std::chrono::milliseconds{1});
    EXPECT_EQ(manager.getSession(rotated->id()), nullptr);
}

TEST(SessionManagerTest, RegenerateIdResetsTimestampsCopiesDataAndDestroysOld) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{20};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);

    auto oldSess = manager.createSession();
    ASSERT_NE(oldSess, nullptr);
    ASSERT_TRUE(oldSess->set("role", "admin"));
    const std::string oldId = oldSess->id();
    const auto oldCreated = oldSess->createdAt();

    clock->advance(std::chrono::seconds{7});
    std::int64_t newMaxAge = 0;
    auto newSess = manager.regenerateId(oldSess, &newMaxAge);
    ASSERT_NE(newSess, nullptr);
    EXPECT_NE(newSess->id(), oldId);
    EXPECT_EQ(newMaxAge, 10);
    EXPECT_EQ(newSess->createdAt(), oldCreated + std::chrono::seconds{7});
    EXPECT_EQ(newSess->expiresAt(), newSess->createdAt() + std::chrono::seconds{10});
    EXPECT_EQ(newSess->get("role"), "admin");

    EXPECT_TRUE(oldSess->isDestroyed());
    EXPECT_FALSE(oldSess->set("role", "guest"));
    EXPECT_FALSE(oldSess->get("role").has_value());
    EXPECT_TRUE(oldSess->snapshotData().empty());
    EXPECT_EQ(manager.getSession(oldId), nullptr);
    EXPECT_EQ(manager.getSession(newSess->id()), newSess);
    EXPECT_EQ(manager.activeSessions(), 1U);

    // Regenerating an already-destroyed session fails without leaking quota.
    EXPECT_EQ(manager.regenerateId(oldSess), nullptr);
    EXPECT_EQ(manager.activeSessions(), 1U);
}

TEST(SessionManagerTest, RegenerateIdRejectsIdleExpiredAndEvictsQuota) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg, inner);

    auto oldSess = manager.createSession();
    ASSERT_NE(oldSess, nullptr);
    ASSERT_TRUE(oldSess->set("k", "v"));
    EXPECT_EQ(manager.activeSessions(), 1U);

    // Exact idle expiry boundary: currentNow == expiresAt.
    clock->advance(std::chrono::seconds{10});
    EXPECT_EQ(manager.regenerateId(oldSess), nullptr);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(inner->activeSessions(), 0U);
    EXPECT_EQ(inner->get(oldSess->id()), nullptr);
}

TEST(SessionManagerTest, RegenerateIdRejectsMaxLifetimeExpiredEvenBeforeIdleExpiry) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{15};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg, inner);

    auto oldSess = manager.createSession();
    ASSERT_NE(oldSess, nullptr);
    // Push idle expiry beyond maxLifetime to isolate the absolute maxLifetime boundary.
    ASSERT_TRUE(oldSess->tryExtendExpiry(oldSess->expiresAt(),
                                         oldSess->createdAt() + std::chrono::seconds{20}));

    clock->advance(std::chrono::seconds{15});
    ASSERT_LT(clock->current, oldSess->expiresAt());
    EXPECT_EQ(manager.regenerateId(oldSess), nullptr);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(inner->activeSessions(), 0U);
    EXPECT_EQ(inner->get(oldSess->id()), nullptr);
}

TEST(SessionManagerTest, RegenerateIdRejectsAbaReplacedSession) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.clock = [clock]() { return clock->operator()(); };
    auto stale = std::make_shared<httpserver::Session>(
        kValidIdA, clock->current, clock->current + cfg.ttl);
    auto replacement = std::make_shared<httpserver::Session>(
        kValidIdA, clock->current, clock->current + std::chrono::seconds{20});
    ASSERT_TRUE(replacement->set("owner", "new"));
    ASSERT_TRUE(inner->put(replacement));
    httpserver::SessionManager manager(cfg, inner);

    EXPECT_EQ(manager.regenerateId(stale), nullptr);
    clock->advance(std::chrono::seconds{11});
    EXPECT_EQ(manager.regenerateId(stale), nullptr);
    EXPECT_EQ(manager.getSession(kValidIdA), replacement);
    EXPECT_EQ(replacement->get("owner"), "new");
    EXPECT_EQ(manager.activeSessions(), 1U);
}

TEST(SessionManagerTest, RegenerateIdRejectsSessionExpiringDuringRotation) {
    for (const bool sweep : {false, true}) {
        SCOPED_TRACE(sweep);
        auto clock = std::make_shared<FakeClock>();
        auto inner = std::make_shared<httpserver::MemorySessionStorage>();
        auto storage = std::make_shared<SessionStorageProbe>(inner);
        httpserver::SessionConfig cfg;
        cfg.ttl = std::chrono::seconds{10};
        cfg.clock = [clock]() { return clock->operator()(); };
        httpserver::SessionManager manager(cfg, storage);
        auto old = manager.createSession();
        ASSERT_NE(old, nullptr);

        // Expire the old session while the new ID's quota shard is being selected.
        const auto oldShard = inner->shardIndexFor(old->id());
        storage->onShardIndex = [&]() {
            clock->advance(cfg.ttl);
            if (sweep) {
                EXPECT_EQ(manager.sweepShard(oldShard, clock->current, 1), 1U);
            }
        };
        EXPECT_EQ(manager.regenerateId(old), nullptr);
        EXPECT_FALSE(old->isDestroyed());
        EXPECT_EQ(manager.getSession(old->id()), nullptr);
        EXPECT_EQ(manager.activeSessions(), 0U);
    }
}

TEST(SessionManagerTest, RegenerateIdPreservesOldSessionWhenEraseThrows) {
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    auto storage = std::make_shared<SessionStorageProbe>(inner);
    httpserver::SessionManager manager({}, storage);
    auto old = manager.createSession();
    ASSERT_NE(old, nullptr);
    ASSERT_TRUE(old->set("owner", "alice"));

    storage->throwNextErase.store(true);
    EXPECT_THROW((void)manager.regenerateId(old), std::runtime_error);
    EXPECT_EQ(manager.getSession(old->id()), old);
    EXPECT_EQ(old->get("owner"), "alice");
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(inner->activeSessions(), 1U);
}

TEST(SessionManagerTest, VeryLongAbsoluteLifetimeDoesNotExpireLiveSessions) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::milliseconds::max();
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);

    auto old = manager.createSession();
    ASSERT_NE(old, nullptr);
    EXPECT_EQ(manager.getSession(old->id()), old);
    auto rotated = manager.regenerateId(old);
    ASSERT_NE(rotated, nullptr);
    clock->advance(cfg.ttl);
    EXPECT_EQ(manager.getSession(rotated->id()), nullptr);
    EXPECT_EQ(manager.activeSessions(), 0U);
}

TEST(SessionManagerTest, SessionDeadlinesRemainValidNearClockMaximum) {
    using Clock = httpserver::Session::Clock;
    auto clock = std::make_shared<FakeClock>();
    clock->current = Clock::time_point::max() - std::chrono::seconds{3};
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg);

    auto old = manager.createSession();
    ASSERT_NE(old, nullptr);
    EXPECT_EQ(manager.getSession(old->id()), old);
    clock->advance(std::chrono::seconds{1});
    EXPECT_NE(manager.regenerateId(old), nullptr);
    EXPECT_EQ(manager.activeSessions(), 1U);
}

TEST(SessionManagerTest, RegenerateIdCleansUpOldEntryAndQuotaOnPutFalseOrThrow) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    auto counting = std::make_shared<SessionStorageProbe>(inner);
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg, counting);

    // 1. storage_->put() returns false: old session destroyed, erased, and both slots released.
    auto s1 = manager.createSession();
    ASSERT_NE(s1, nullptr);
    ASSERT_TRUE(s1->set("k", "v1"));
    counting->failNextPut.store(true);
    EXPECT_EQ(manager.regenerateId(s1), nullptr);
    EXPECT_TRUE(s1->isDestroyed());
    EXPECT_EQ(inner->get(s1->id()), nullptr);
    EXPECT_EQ(manager.getSession(s1->id()), nullptr);
    EXPECT_EQ(inner->activeSessions(), 0U);
    EXPECT_EQ(manager.activeSessions(), 0U);

    // 2. storage_->put() throws: old session destroyed, erased, and both slots released.
    auto s2 = manager.createSession();
    ASSERT_NE(s2, nullptr);
    ASSERT_TRUE(s2->set("k", "v2"));
    counting->throwNextPut.store(true);
    EXPECT_THROW((void)manager.regenerateId(s2), std::runtime_error);
    EXPECT_TRUE(s2->isDestroyed());
    EXPECT_EQ(inner->get(s2->id()), nullptr);
    EXPECT_EQ(manager.getSession(s2->id()), nullptr);
    EXPECT_EQ(inner->activeSessions(), 0U);
    EXPECT_EQ(manager.activeSessions(), 0U);
}

TEST(SessionManagerTest, RegenerateIdAtMaxSessionsCapPreservesOldSession) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.maxSessions = 1;
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg, inner);

    auto s = manager.createSession();
    ASSERT_NE(s, nullptr);
    ASSERT_TRUE(s->set("user", "alice"));
    EXPECT_EQ(manager.activeSessions(), 1U);

    EXPECT_EQ(manager.regenerateId(s), nullptr);
    EXPECT_FALSE(s->isDestroyed());
    EXPECT_EQ(s->get("user"), "alice");
    EXPECT_TRUE(s->set("user", "bob"));
    EXPECT_EQ(manager.getSession(s->id()), s);
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(inner->activeSessions(), 1U);
}

TEST(SessionManagerTest, PrepopulatedStorageCountsTowardQuotaAndDestroyFreesSlot) {
    auto clock = std::make_shared<FakeClock>();
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.maxSessions = 2;
    cfg.clock = [clock]() { return clock->operator()(); };

    const auto expiresAt = clock->current + cfg.ttl;
    auto first = std::make_shared<httpserver::Session>(kValidIdA, clock->current, expiresAt);
    ASSERT_TRUE(storage->put(first));
    ASSERT_TRUE(storage->put(
        std::make_shared<httpserver::Session>(kValidIdB, clock->current, expiresAt)));

    httpserver::SessionManager manager(cfg, storage);
    EXPECT_EQ(manager.activeSessions(), cfg.maxSessions);
    EXPECT_EQ(manager.createSession(), nullptr);

    ASSERT_TRUE(manager.destroySession(first));
    EXPECT_EQ(manager.activeSessions(), cfg.maxSessions - 1);
    EXPECT_NE(manager.createSession(), nullptr);
    EXPECT_EQ(manager.activeSessions(), cfg.maxSessions);
}

TEST(SessionManagerTest, MaxSessionsCapRollsBackOnPutFailureAndSweepsWithinLimit) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();
    auto counting = std::make_shared<SessionStorageProbe>(inner);

    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.maxSessions = 3;
    cfg.maxEvictPerShard = 1;
    cfg.clock = [clock]() { return clock->operator()(); };

    // Preload two sessions in the same shard to exercise the sweep limit.
    const auto expiresAt = clock->current + cfg.ttl;
    ASSERT_TRUE(inner->put(
        std::make_shared<httpserver::Session>(kValidIdA, clock->current, expiresAt)));
    const std::size_t shard = inner->shardIndexFor(kValidIdA);
    std::string sameShardId;
    for (int attempt = 0; attempt < 2048 && sameShardId.empty(); ++attempt) {
        const auto candidate = httpserver::SessionManager::generateSessionId();
        ASSERT_TRUE(candidate.has_value());
        if (inner->shardIndexFor(*candidate) == shard) {
            sameShardId = *candidate;
        }
    }
    ASSERT_FALSE(sameShardId.empty());
    ASSERT_TRUE(inner->put(
        std::make_shared<httpserver::Session>(sameShardId, clock->current, expiresAt)));

    httpserver::SessionManager manager(cfg, counting);
    auto session = manager.createSession();
    ASSERT_NE(session, nullptr);
    EXPECT_EQ(manager.activeSessions(), 3U);

    // Cap reached while all live -> refused.
    EXPECT_EQ(manager.createSession(), nullptr);
    EXPECT_EQ(manager.activeSessions(), 3U);

    // Put failure rolls back reserved slot cleanly.
    ASSERT_TRUE(manager.destroySession(session));
    EXPECT_EQ(manager.activeSessions(), 2U);
    counting->failNextPut.store(true);
    EXPECT_EQ(manager.createSession(), nullptr);
    EXPECT_EQ(manager.activeSessions(), 2U);

    // Sweep shard honors maxEvict bound.
    clock->advance(std::chrono::seconds{11});
    EXPECT_EQ(manager.sweepShard(shard, clock->current, 1), 1U);
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(manager.sweepShard(shard, clock->current, 10), 1U);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(inner->activeSessions(), 0U);
}

TEST(SessionManagerTest, CreateRetriesOnceAfterSweepingExpiredTargetShard) {
    auto clock = std::make_shared<FakeClock>();
    auto inner = std::make_shared<httpserver::MemorySessionStorage>();

    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{5};
    cfg.maxLifetime = std::chrono::seconds{20};
    cfg.maxSessions = 1;
    cfg.maxEvictPerShard = 8;
    cfg.clock = [clock]() { return clock->operator()(); };
    httpserver::SessionManager manager(cfg, inner);

    auto first = manager.createSession();
    ASSERT_NE(first, nullptr);
    const std::size_t shard = inner->shardIndexFor(first->id());

    // Advance past first's TTL without reading it.
    clock->advance(std::chrono::seconds{6});

    // Retry creating sessions until one hashes to the same shard (usually ~64 tries).
    // If it hashes to a different shard, cap stays full and returns nullptr.
    // Once a retry targets the expired shard, the 1-shot sweep frees the slot and succeeds.
    std::shared_ptr<httpserver::Session> replacement;
    for (int attempt = 0; attempt < 2048 && !replacement; ++attempt) {
        replacement = manager.createSession();
    }
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(inner->shardIndexFor(replacement->id()), shard);
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(inner->activeSessions(), 1U);
}

TEST(SessionManagerTest, SweepShardEvictsMaxLifetimeExpiredSessionBeforeIdleExpiry) {
    auto clock = std::make_shared<FakeClock>();
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{15};
    cfg.maxSessions = 1;
    cfg.maxEvictPerShard = 8;
    cfg.clock = [clock]() { return clock->operator()(); };

    // Pre-populated session with an idle expiresAt far beyond maxLifetime.
    auto longIdle = std::make_shared<httpserver::Session>(
        kValidIdA, clock->current, clock->current + std::chrono::seconds{60});
    ASSERT_TRUE(storage->put(longIdle));
    const std::size_t shard = storage->shardIndexFor(kValidIdA);

    httpserver::SessionManager manager(cfg, storage);
    EXPECT_EQ(manager.activeSessions(), 1U);

    // Just before maxLifetime: must NOT be swept.
    clock->advance(std::chrono::seconds{14});
    EXPECT_EQ(manager.sweepShard(shard, clock->current, 8), 0U);
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(storage->activeSessions(), 1U);

    // At maxLifetime boundary (still < idle expiresAt): sweepShard must evict it.
    clock->advance(std::chrono::seconds{1});
    ASSERT_LT(clock->current, longIdle->expiresAt());
    EXPECT_EQ(manager.sweepShard(shard, clock->current, 8), 1U);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(storage->activeSessions(), 0U);
    EXPECT_EQ(storage->get(kValidIdA), nullptr);
}

TEST(SessionManagerTest, CreateOnDemandSweepEvictsMaxLifetimeExpiredSession) {
    auto clock = std::make_shared<FakeClock>();
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{15};
    cfg.maxSessions = 1;
    cfg.maxEvictPerShard = 8;
    cfg.clock = [clock]() { return clock->operator()(); };

    auto longIdle = std::make_shared<httpserver::Session>(
        kValidIdA, clock->current, clock->current + std::chrono::seconds{60});
    ASSERT_TRUE(storage->put(longIdle));
    const std::size_t shard = storage->shardIndexFor(kValidIdA);

    httpserver::SessionManager manager(cfg, storage);
    clock->advance(std::chrono::seconds{15});
    ASSERT_LT(clock->current, longIdle->expiresAt());

    std::shared_ptr<httpserver::Session> replacement;
    for (int attempt = 0; attempt < 2048 && !replacement; ++attempt) {
        replacement = manager.createSession();
    }
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(storage->shardIndexFor(replacement->id()), shard);
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(storage->activeSessions(), 1U);
    EXPECT_EQ(storage->get(kValidIdA), nullptr);
}

TEST(SessionManagerTest, CounterConsistencyGuardsAgainstExternalStorageMutations) {
    auto clock = std::make_shared<FakeClock>();
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{30};
    cfg.maxSessions = 2;
    cfg.clock = [clock]() { return clock->operator()(); };

    httpserver::SessionManager manager(cfg, storage);
    EXPECT_EQ(manager.activeSessions(), 0U);

    // 1. External put() after construction must not cause underflow on destroy or bypass maxSessions.
    auto ext1 = std::make_shared<httpserver::Session>(
        kValidIdA, clock->current, clock->current + cfg.ttl);
    auto ext2 = std::make_shared<httpserver::Session>(
        kValidIdB, clock->current, clock->current + cfg.ttl);
    ASSERT_TRUE(storage->put(ext1));
    EXPECT_EQ(manager.activeSessions(), 1U);
    ASSERT_TRUE(storage->put(ext2));
    EXPECT_EQ(manager.activeSessions(), 2U);
    EXPECT_EQ(manager.createSession(), nullptr);

    // Destroying externally inserted entries must never underflow activeSessions().
    EXPECT_TRUE(manager.destroySession(ext1));
    EXPECT_EQ(manager.activeSessions(), 1U);
    EXPECT_EQ(storage->activeSessions(), 1U);

    // Sweeping remaining externally inserted entry after expiry must reach 0 cleanly without underflow.
    clock->advance(cfg.ttl);
    EXPECT_EQ(manager.sweepShard(storage->shardIndexFor(kValidIdB), clock->current, 8), 1U);
    EXPECT_EQ(manager.activeSessions(), 0U);
    EXPECT_EQ(storage->activeSessions(), 0U);

    // 2. External erase() after managed create must not permanently drift or wedge maxSessions.
    auto managed1 = manager.createSession();
    auto managed2 = manager.createSession();
    ASSERT_NE(managed1, nullptr);
    ASSERT_NE(managed2, nullptr);
    EXPECT_EQ(manager.activeSessions(), 2U);
    EXPECT_EQ(manager.createSession(), nullptr);

    ASSERT_TRUE(storage->erase(managed1->id()));
    EXPECT_EQ(storage->activeSessions(), 1U);
    EXPECT_EQ(manager.activeSessions(), 1U);

    auto replacement = manager.createSession();
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(manager.activeSessions(), 2U);
    EXPECT_EQ(storage->activeSessions(), 2U);
}

TEST(SessionMiddlewareTest, LazyLoadsValidCookieAndEmitsAtMostOneSetCookie) {
    auto clock = std::make_shared<FakeClock>();
    httpserver::SessionConfig cfg;
    cfg.ttl = std::chrono::seconds{10};
    cfg.maxLifetime = std::chrono::seconds{60};
    cfg.clock = [clock]() { return clock->operator()(); };
    auto manager = std::make_shared<httpserver::SessionManager>(cfg);

    httpserver::MiddlewareChain chain;
    ASSERT_TRUE(chain.use(std::make_shared<httpserver::SessionMiddleware>(manager)));
    ASSERT_TRUE(chain.freeze());

    // 1. Anonymous request: never creates a session, emits zero Set-Cookie.
    {
        httpserver::RequestContext ctx;
        chain.execute(ctx, [](httpserver::RequestContext& c) {
            EXPECT_EQ(c.session(), nullptr);
            c.response.setStatus(httpserver::HttpStatus::kOk);
        });
        EXPECT_EQ(manager->activeSessions(), 0U);
        EXPECT_TRUE(ctx.response.headers().getAll("set-cookie").empty());
    }

    // 2. Invalid/duplicate cookie: never creates a session, emits zero Set-Cookie.
    {
        httpserver::RequestContext ctx;
        ASSERT_TRUE(ctx.request.headers().add("Cookie", "SID=bad"));
        chain.execute(ctx, [](httpserver::RequestContext& c) {
            EXPECT_EQ(c.session(), nullptr);
        });
        EXPECT_EQ(manager->activeSessions(), 0U);
        EXPECT_TRUE(ctx.response.headers().getAll("set-cookie").empty());
    }

    // 3. Explicit create in handler -> exactly 1 Set-Cookie.
    std::string sid;
    {
        httpserver::RequestContext ctx;
        chain.execute(ctx, [](httpserver::RequestContext& c) {
            auto s = c.createSession();
            ASSERT_NE(s, nullptr);
            ASSERT_TRUE(s->set("k", "v"));
        });
        const auto cookies = ctx.response.headers().getAll("set-cookie");
        ASSERT_EQ(cookies.size(), 1U);
        EXPECT_NE(cookies[0].find("Max-Age=10"), std::string_view::npos);
        EXPECT_NE(cookies[0].find("SameSite=Lax"), std::string_view::npos);
        EXPECT_NE(cookies[0].find("HttpOnly"), std::string_view::npos);

        const std::size_t eq = cookies[0].find('=');
        const std::size_t semi = cookies[0].find(';');
        sid = std::string(cookies[0].substr(eq + 1, semi - eq - 1));
    }

    // 4. Sliding renewal triggered AND handler rotates -> STILL exactly 1 Set-Cookie (new ID).
    std::string rotatedSid;
    clock->advance(std::chrono::seconds{6});
    {
        httpserver::RequestContext ctx;
        ASSERT_TRUE(ctx.request.headers().add("Cookie", "SID=" + sid));
        chain.execute(ctx, [&](httpserver::RequestContext& c) {
            ASSERT_NE(c.session(), nullptr);
            EXPECT_EQ(c.session()->get("k"), "v");
            auto rotated = c.regenerateSession();
            ASSERT_NE(rotated, nullptr);
            rotatedSid = rotated->id();
        });
        const auto cookies = ctx.response.headers().getAll("set-cookie");
        ASSERT_EQ(cookies.size(), 1U);
        EXPECT_NE(cookies[0].find(rotatedSid), std::string_view::npos);
    }

    // 5. Destroy emits exactly 1 clearing Set-Cookie with matching attributes.
    {
        httpserver::RequestContext ctx;
        ASSERT_TRUE(ctx.request.headers().add("Cookie", "SID=" + rotatedSid));
        chain.execute(ctx, [](httpserver::RequestContext& c) {
            ASSERT_NE(c.session(), nullptr);
            EXPECT_TRUE(c.destroySession());
        });
        const auto cookies = ctx.response.headers().getAll("set-cookie");
        ASSERT_EQ(cookies.size(), 1U);
        EXPECT_EQ(cookies[0], "SID=; Path=/; Max-Age=0; SameSite=Lax; HttpOnly");
        EXPECT_EQ(manager->activeSessions(), 0U);
    }
}

} // namespace

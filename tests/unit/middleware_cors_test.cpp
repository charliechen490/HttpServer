#include "httpserver/middleware/cors_middleware.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/session/session.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/session/session_middleware.h"
#include "httpserver/session/session_storage.h"

#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <vector>

namespace {

using httpserver::CorsConfig;
using httpserver::CorsMiddleware;
using httpserver::Handler;
using httpserver::HttpMethod;
using httpserver::HttpStatus;
using httpserver::MiddlewareChain;
using httpserver::Next;
using httpserver::RequestContext;

static_assert(!std::is_copy_constructible_v<Next>, "Next must be non-copyable");
static_assert(!std::is_copy_assignable_v<Next>, "Next must be non-copy-assignable");
static_assert(!std::is_move_constructible_v<Next>, "Next must be non-movable");
static_assert(!std::is_move_assignable_v<Next>, "Next must be non-move-assignable");

TEST(MiddlewareChainTest, ExecutesInOnionOrderAndSupportsExceptionFreeShortCircuit) {
    MiddlewareChain chain;
    std::vector<std::string> trace;

    ASSERT_TRUE(chain.use([&trace](RequestContext& ctx, Next& next) {
        trace.push_back("m1-before");
        ctx.attributes.set("step", "m1");
        next();
        trace.push_back("m1-after");
    }));
    ASSERT_TRUE(chain.use([&trace](RequestContext& ctx, Next& next) {
        trace.push_back("m2-before");
        if (ctx.request.headers().has("x-block")) {
            ctx.response.setStatus(HttpStatus::kUnauthorized);
            ctx.response.setBody("blocked");
            trace.push_back("m2-short-circuit");
            return;
        }
        next();
        trace.push_back("m2-after");
    }));
    ASSERT_TRUE(chain.freeze());
    EXPECT_TRUE(chain.isFrozen());
    EXPECT_FALSE(chain.use([](RequestContext&, Next& next) { next(); }));

    Handler terminal = [&trace](RequestContext& ctx) {
        trace.push_back("handler");
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    };

    // Normal onion traversal.
    {
        trace.clear();
        RequestContext ctx;
        chain.execute(ctx, terminal);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(ctx.response.body(), "ok");
        const std::vector<std::string> expected{
            "m1-before", "m2-before", "handler", "m2-after", "m1-after"};
        EXPECT_EQ(trace, expected);
    }

    // Short-circuit: skips terminal & m2-after, still unwinds m1-after without exceptions.
    {
        trace.clear();
        RequestContext ctx;
        ASSERT_TRUE(ctx.request.headers().set("X-Block", "1"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kUnauthorized);
        EXPECT_EQ(ctx.response.body(), "blocked");
        const std::vector<std::string> expected{
            "m1-before", "m2-before", "m2-short-circuit", "m1-after"};
        EXPECT_EQ(trace, expected);
    }
}

TEST(MiddlewareChainTest, DoubleNextInvocationAssertsInDebugAndNoOpsInRelease) {
    MiddlewareChain chain;
    int handlerCalls = 0;
    ASSERT_TRUE(chain.use([](RequestContext&, Next& next) {
        next();
        next();
    }));
    ASSERT_TRUE(chain.freeze());

    Handler terminal = [&handlerCalls](RequestContext& ctx) {
        ++handlerCalls;
        ctx.response.setStatus(HttpStatus::kOk);
    };

#ifndef NDEBUG
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    RequestContext ctx;
    EXPECT_DEATH(chain.execute(ctx, terminal), "invoked more than once");
#else
    RequestContext ctx;
    chain.execute(ctx, terminal);
    EXPECT_EQ(handlerCalls, 1);
    EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
#endif
}

TEST(CorsMiddlewareTest, FailsFastWhenAllowCredentialsCombinesWithWildcardInAnyList) {
    std::string err;

    {
        CorsConfig cfg;
        cfg.allowCredentials = true;
        cfg.allowedOrigins = {"*"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
        EXPECT_EQ(CorsMiddleware::create(cfg, &err), nullptr);

        // Even if constructed directly and added to MiddlewareChain, freeze() must fail fast.
        MiddlewareChain chain;
        ASSERT_TRUE(chain.use(std::make_shared<CorsMiddleware>(cfg)));
        EXPECT_FALSE(chain.freeze(&err));
        EXPECT_FALSE(chain.isFrozen());
    }

    {
        CorsConfig cfg;
        cfg.allowCredentials = true;
        cfg.allowedOrigins = {"https://app.example.com"};
        cfg.allowedMethods = {"*"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
    }

    {
        CorsConfig cfg;
        cfg.allowCredentials = true;
        cfg.allowedOrigins = {"https://app.example.com"};
        cfg.allowedHeaders = {"*"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
    }

    {
        CorsConfig cfg;
        cfg.allowCredentials = true;
        cfg.allowedOrigins = {"https://app.example.com"};
        cfg.exposeHeaders = {"*"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
    }

    // Comma-embedded wildcard/multi-token entries must be rejected.
    {
        CorsConfig cfg;
        cfg.allowCredentials = true;
        cfg.allowedOrigins = {"https://app.example.com"};
        cfg.allowedHeaders = {"Content-Type, *"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
        EXPECT_EQ(CorsMiddleware::create(cfg, &err), nullptr);
    }
    {
        CorsConfig cfg;
        cfg.allowCredentials = false;
        cfg.allowedHeaders = {"Content-Type, X-Custom"};
        EXPECT_FALSE(CorsMiddleware::validateConfig(cfg, &err));
    }

    // Wildcard is valid when allowCredentials == false.
    {
        CorsConfig cfg;
        cfg.allowCredentials = false;
        cfg.allowedOrigins = {"*"};
        cfg.allowedMethods = {"*"};
        cfg.allowedHeaders = {"*"};
        cfg.exposeHeaders = {"*"};
        EXPECT_TRUE(CorsMiddleware::validateConfig(cfg, &err));
        EXPECT_NE(CorsMiddleware::create(cfg, &err), nullptr);
    }
}

TEST(CorsMiddlewareTest, EchoesOriginAppendsVaryAndHandlesPreflightStrictly) {
    CorsConfig cfg;
    cfg.allowedOrigins = {"https://app.example.com", "https://admin.example.com"};
    cfg.allowedMethods = {"GET", "POST"};
    cfg.allowedHeaders = {"Content-Type", "X-Custom-Token"};
    cfg.exposeHeaders = {"X-Request-Id"};
    cfg.allowCredentials = true;
    cfg.maxAgeSeconds = 600;

    auto cors = CorsMiddleware::create(cfg);
    ASSERT_NE(cors, nullptr);

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(cors));
    ASSERT_TRUE(chain.freeze());

    int handlerCalls = 0;
    Handler terminal = [&handlerCalls](RequestContext& ctx) {
        ++handlerCalls;
        ctx.response.setStatus(HttpStatus::kOk);
        (void)ctx.response.setHeader("Vary", "Accept-Encoding");
        ctx.response.setBody("hello");
    };

    // 1. Non-CORS request (no Origin) passes straight through.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 1);
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
    }

    // 2. Allowed Origin dynamically echoed and Vary appended without overwriting Accept-Encoding.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://admin.example.com"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 1);
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-origin"),
                  "https://admin.example.com");
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-credentials"), "true");
        EXPECT_EQ(ctx.response.headers().get("access-control-expose-headers"), "X-Request-Id");
        EXPECT_EQ(ctx.response.headers().get("vary"), "Accept-Encoding, Origin");
    }

    // 3. Disallowed Origin omits Access-Control-Allow-* headers and appends Vary: Origin.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://evil.example.com"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 1);
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-credentials"));
        EXPECT_EQ(ctx.response.headers().get("vary"), "Accept-Encoding, Origin");
    }

    // 4. Plain OPTIONS without Access-Control-Request-Method passes through next().
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 1);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
    }

    // 5. Valid preflight short-circuits with 204 (case-insensitive ACRH check).
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "POST"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Headers",
                                              "content-type, x-custom-token"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kNoContent);
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-origin"),
                  "https://app.example.com");
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-credentials"), "true");
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-methods"), "GET, POST");
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-headers"),
                  "Content-Type, X-Custom-Token");
        EXPECT_EQ(ctx.response.headers().get("access-control-max-age"), "600");
        EXPECT_EQ(ctx.response.headers().get("vary"),
                  "Origin, Access-Control-Request-Method, Access-Control-Request-Headers");
    }

    // 6. Preflight with disallowed header short-circuits with 403 and NO allow headers.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "POST"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Headers", "X-Forbidden"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kForbidden);
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-methods"));
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-headers"));
    }

    // 7. Preflight with disallowed method short-circuits with 403.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "DELETE"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kForbidden);
    }

    // 8. Preflight supports multiple ACRH header lines and empty comma tokens.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "POST"));
        ASSERT_TRUE(ctx.request.headers().add("Access-Control-Request-Headers", " , content-type , "));
        ASSERT_TRUE(ctx.request.headers().add("Access-Control-Request-Headers", "X-CUSTOM-TOKEN"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kNoContent);
    }

    // 9. Duplicate Origin or duplicate/empty ACRM on preflight returns 403 without allow headers.
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().add("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().add("Origin", "https://admin.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "POST"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kForbidden);
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
    }
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().add("Access-Control-Request-Method", "POST"));
        ASSERT_TRUE(ctx.request.headers().add("Access-Control-Request-Method", "GET"));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kForbidden);
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
    }
    {
        handlerCalls = 0;
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kOptions);
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Access-Control-Request-Method", "  "));
        chain.execute(ctx, terminal);
        EXPECT_EQ(handlerCalls, 0);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kForbidden);
    }
}

TEST(CorsMiddlewareTest, NonCredentialWildcardEmitsLiteralStar) {
    CorsConfig cfg;
    cfg.allowCredentials = false;
    cfg.allowedOrigins = {"*"};

    auto cors = CorsMiddleware::create(cfg);
    ASSERT_NE(cors, nullptr);

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(cors));
    ASSERT_TRUE(chain.freeze());

    RequestContext ctx;
    ctx.request.setMethod(HttpMethod::kGet);
    ASSERT_TRUE(ctx.request.headers().set("Origin", "https://any.example.com"));
    chain.execute(ctx, [](RequestContext& c) { c.response.setStatus(HttpStatus::kOk); });

    EXPECT_EQ(ctx.response.headers().get("access-control-allow-origin"), "*");
    EXPECT_FALSE(ctx.response.headers().has("access-control-allow-credentials"));
    EXPECT_EQ(ctx.response.headers().get("vary"), "Origin");
}

TEST(CorsMiddlewareTest, GlobalCorsAndSessionProbePathShortCircuitsWithoutOriginOrCookie) {
    CorsConfig corsCfg;
    corsCfg.allowedOrigins = {"https://app.example.com"};
    corsCfg.allowedMethods = {"GET", "POST"};
    corsCfg.allowedHeaders = {"Content-Type"};
    corsCfg.allowCredentials = true;

    auto cors = CorsMiddleware::create(corsCfg);
    ASSERT_NE(cors, nullptr);

    httpserver::SessionConfig sessionCfg;
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();
    auto manager = std::make_shared<httpserver::SessionManager>(sessionCfg, storage);
    ASSERT_TRUE(manager->validateConfig());
    auto sessionMw = std::make_shared<httpserver::SessionMiddleware>(manager);

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(cors));
    ASSERT_TRUE(chain.use(sessionMw));
    ASSERT_TRUE(chain.freeze());

    // Probe request with many unrelated headers and no Origin/Cookie short-circuits both.
    {
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        ctx.request.setRawPath("/ping");
        ASSERT_TRUE(ctx.request.headers().set("Host", "127.0.0.1:8080"));
        for (int i = 0; i < 16; ++i) {
            ASSERT_TRUE(ctx.request.headers().add("X-Probe-Header-" + std::to_string(i), "v"));
        }

        int handlerCalls = 0;
        chain.execute(ctx, [&](RequestContext& c) {
            ++handlerCalls;
            EXPECT_EQ(c.session(), nullptr);
            c.response.setStatus(HttpStatus::kOk);
            c.response.setBody("pong");
        });

        EXPECT_EQ(handlerCalls, 1);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(ctx.response.body(), "pong");
        EXPECT_FALSE(ctx.response.headers().has("access-control-allow-origin"));
        EXPECT_FALSE(ctx.response.headers().has("vary"));
        EXPECT_FALSE(ctx.response.headers().has("set-cookie"));
    }

    // Adding Origin + valid session Cookie activates both middlewares; removing restores bypass.
    auto created = manager->createSession();
    ASSERT_NE(created, nullptr);
    ASSERT_TRUE(created->set("user", "alice"));

    {
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        ctx.request.setRawPath("/metrics");
        ASSERT_TRUE(ctx.request.headers().set("Host", "127.0.0.1:8080"));
        ASSERT_TRUE(ctx.request.headers().set("Origin", "https://app.example.com"));
        ASSERT_TRUE(ctx.request.headers().set("Cookie", "SID=" + created->id()));

        std::optional<std::string> seenUser;
        chain.execute(ctx, [&](RequestContext& c) {
            ASSERT_NE(c.session(), nullptr);
            seenUser = c.session()->get("user");
            c.response.setStatus(HttpStatus::kOk);
        });

        EXPECT_EQ(seenUser, std::optional<std::string>("alice"));
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-origin"),
                  "https://app.example.com");
        EXPECT_EQ(ctx.response.headers().get("access-control-allow-credentials"), "true");
        EXPECT_EQ(ctx.response.headers().get("vary"), "Origin");

        // Removing Origin and Cookie from the same HeaderMap restores short-circuit behavior.
        ctx.request.headers().remove("Origin");
        ctx.request.headers().remove("Cookie");
        RequestContext cleanCtx(std::move(ctx.request));
        chain.execute(cleanCtx, [](RequestContext& c) {
            EXPECT_EQ(c.session(), nullptr);
            c.response.setStatus(HttpStatus::kOk);
        });
        EXPECT_FALSE(cleanCtx.response.headers().has("access-control-allow-origin"));
        EXPECT_FALSE(cleanCtx.response.headers().has("vary"));
    }
}

} // namespace

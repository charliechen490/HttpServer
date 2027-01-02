#include "httpserver/http/request_context.h"
#include "httpserver/router/router.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>

namespace {

using httpserver::Attributes;
using httpserver::ExecMode;
using httpserver::Handler;
using httpserver::HttpMethod;
using httpserver::HttpStatus;
using httpserver::MatchKind;
using httpserver::RequestContext;
using httpserver::RouteMatch;
using httpserver::RouteParams;
using httpserver::Router;

Handler tagHandler(std::string tag) {
    return [tag = std::move(tag)](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(tag);
    };
}

std::string invokeMatched(const RouteMatch& m) {
    EXPECT_EQ(m.kind, MatchKind::kMatched);
    EXPECT_NE(m.endpoint, nullptr);
    if (m.endpoint == nullptr || !m.endpoint->handler) {
        return {};
    }
    RequestContext ctx;
    ctx.params = m.params;
    m.endpoint->handler(ctx);
    return std::string(ctx.response.body());
}

TEST(RouterTest, RequestContextParamsAttributesAndCancellationBinding) {
    RouteParams params;
    EXPECT_TRUE(params.empty());
    params.set("id", "42");
    params.set("id", "99");
    EXPECT_EQ(params.size(), 1U);
    EXPECT_TRUE(params.has("id"));
    EXPECT_EQ(params.get("id"), "99");
    EXPECT_FALSE(params.has("missing"));
    params.clear();
    EXPECT_TRUE(params.empty());

    Attributes attrs;
    EXPECT_TRUE(attrs.empty());
    attrs.set("trace", "abc");
    attrs.set("user", "alice");
    attrs.set("trace", "xyz");
    EXPECT_EQ(attrs.size(), 2U);
    EXPECT_EQ(attrs.get("trace"), "xyz");
    attrs.remove("user");
    EXPECT_FALSE(attrs.has("user"));
    attrs.clear();
    EXPECT_TRUE(attrs.empty());

    RequestContext ctx;
    EXPECT_FALSE(ctx.isCancelled());

    bool localClosed = false;
    ctx.bindCancellationFlag(&localClosed);
    EXPECT_FALSE(ctx.isCancelled());
    localClosed = true;
    EXPECT_TRUE(ctx.isCancelled());

    auto token = std::make_shared<std::atomic<bool>>(false);
    ctx.bindCancellationToken(token);
    // Rebinding to atomic token clears local pointer so changing localClosed has no effect.
    EXPECT_FALSE(ctx.isCancelled());
    localClosed = false;
    token->store(true, std::memory_order_release);
    EXPECT_TRUE(ctx.isCancelled());
}

TEST(RouterTest, EnforcesStaticOverParamOverWildcardPrecedence) {
    Router router;
    ASSERT_TRUE(router.Get("/users/me", tagHandler("static-me")));
    ASSERT_TRUE(router.Get("/users/:id", tagHandler("param-id")));
    ASSERT_TRUE(router.Get("/users/*rest", tagHandler("wildcard-rest")));
    router.freeze();

    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/users/me")), "static-me");

    const RouteMatch paramMatch = router.match(HttpMethod::kGet, "/users/alice");
    EXPECT_EQ(invokeMatched(paramMatch), "param-id");
    EXPECT_EQ(paramMatch.params.get("id"), "alice");

    const RouteMatch wildMatch = router.match(HttpMethod::kGet, "/users/a/b/c");
    EXPECT_EQ(invokeMatched(wildMatch), "wildcard-rest");
    EXPECT_EQ(wildMatch.params.get("rest"), "a/b/c");
}

TEST(RouterTest, RejectsInvalidAndConflictingRegistrationsWithoutMutatingTrie) {
    Router router;
    std::string err;

    EXPECT_FALSE(router.addRoute(HttpMethod::kUnknown, "/a", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("users", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/users?q=1", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/users#frag", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/users", Handler{}, ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/users/:", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/users/*", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/files/*filepath/extra", tagHandler("x"), ExecMode::kIoLoop, &err));
    EXPECT_FALSE(router.Get("/a/:id/b/:id", tagHandler("x"), ExecMode::kIoLoop, &err));

    ASSERT_TRUE(router.Get("/users/:id/posts", tagHandler("posts")));
    // Duplicate (method, pattern).
    EXPECT_FALSE(router.Get("/users/:id/posts", tagHandler("dup"), ExecMode::kIoLoop, &err));
    // Same-level different parameter name.
    EXPECT_FALSE(router.Get("/users/:uid/profile", tagHandler("conflict"), ExecMode::kIoLoop, &err));
    // Failed registration must NOT have inserted orphan static node for /users/:id/profile.
    EXPECT_EQ(router.match(HttpMethod::kGet, "/users/42/profile").kind, MatchKind::kNotFound);

    ASSERT_TRUE(router.Get("/static/*filepath", tagHandler("static")));
    EXPECT_FALSE(router.Get("/static/*path", tagHandler("conflict"), ExecMode::kIoLoop, &err));

    router.freeze();
    EXPECT_TRUE(router.isFrozen());
    EXPECT_FALSE(router.Post("/after-freeze", tagHandler("late"), ExecMode::kIoLoop, &err));
    EXPECT_EQ(router.match(HttpMethod::kPost, "/after-freeze").kind, MatchKind::kNotFound);
}

TEST(RouterTest, BacktracksThroughPureIntermediateNodesAndStopsAtTerminalNodesFor405) {
    Router router;
    // Case A: static intermediate node "me" has no registered method.
    ASSERT_TRUE(router.Get("/users/me/settings", tagHandler("me-settings")));
    ASSERT_TRUE(router.Get("/users/:id/profile", tagHandler("id-profile")));
    ASSERT_TRUE(router.Post("/users/:id", tagHandler("post-id")));

    // Case B: static terminal node "admin" HAS a registered GET method.
    ASSERT_TRUE(router.Get("/users/admin", tagHandler("get-admin")));

    // Case C: pure intermediate node before wildcard, plus terminal wildcard 405 stop.
    ASSERT_TRUE(router.Get("/assets/img/logo.png", tagHandler("logo")));
    ASSERT_TRUE(router.Get("/assets/*filepath", tagHandler("asset-wild")));
    ASSERT_TRUE(router.Post("/upload/*filepath", tagHandler("upload-wild")));
    ASSERT_TRUE(router.Get("/*all", tagHandler("catch-all")));
    router.freeze();

    // /users/me/profile misses static "profile" under "me" -> backtracks to :id="me".
    const RouteMatch m1 = router.match(HttpMethod::kGet, "/users/me/profile");
    EXPECT_EQ(invokeMatched(m1), "id-profile");
    EXPECT_EQ(m1.params.get("id"), "me");

    // POST /users/me hits pure intermediate "me" (hasAnyMethod == false) -> backtracks to :id="me".
    const RouteMatch m2 = router.match(HttpMethod::kPost, "/users/me");
    EXPECT_EQ(invokeMatched(m2), "post-id");
    EXPECT_EQ(m2.params.get("id"), "me");

    // POST /users/admin hits terminal "admin" (hasAnyMethod == true) -> STOPS at 405 + Allow.
    const RouteMatch m3 = router.match(HttpMethod::kPost, "/users/admin");
    EXPECT_EQ(m3.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(m3.allowHeader, "GET, HEAD");
    EXPECT_EQ(m3.endpoint, nullptr);

    // GET /assets/img misses static child -> backtracks to wildcard *filepath="img".
    const RouteMatch m4 = router.match(HttpMethod::kGet, "/assets/img");
    EXPECT_EQ(invokeMatched(m4), "asset-wild");
    EXPECT_EQ(m4.params.get("filepath"), "img");

    // GET /upload/doc hits terminal wildcard node (POST only) -> STOPS at 405 + Allow: POST.
    const RouteMatch m5 = router.match(HttpMethod::kGet, "/upload/doc");
    EXPECT_EQ(m5.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(m5.allowHeader, "POST");
    EXPECT_EQ(m5.endpoint, nullptr);
}

TEST(RouterTest, EnforcesExactTrailingSlashAndNonEmptyWildcard) {
    Router router;
    ASSERT_TRUE(router.Get("/", tagHandler("root")));
    ASSERT_TRUE(router.Get("/users", tagHandler("users")));
    ASSERT_TRUE(router.Get("/users/", tagHandler("users-slash")));
    ASSERT_TRUE(router.Get("/items/:id", tagHandler("item")));
    ASSERT_TRUE(router.Get("/static/*filepath", tagHandler("static")));
    router.freeze();

    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/")), "root");
    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/users")), "users");
    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/users/")), "users-slash");

    // :param must never match an empty segment.
    EXPECT_EQ(router.match(HttpMethod::kGet, "/items/").kind, MatchKind::kNotFound);

    // *filepath must capture length >= 1.
    EXPECT_EQ(router.match(HttpMethod::kGet, "/static").kind, MatchKind::kNotFound);
    EXPECT_EQ(router.match(HttpMethod::kGet, "/static/").kind, MatchKind::kNotFound);

    const RouteMatch single = router.match(HttpMethod::kGet, "/static/a.txt");
    EXPECT_EQ(invokeMatched(single), "static");
    EXPECT_EQ(single.params.get("filepath"), "a.txt");
}

TEST(RouterTest, DecodesParamOncePurePercentAndPassesWildcardVerbatim) {
    Router router;
    ASSERT_TRUE(router.Get("/items/:name", tagHandler("item")));
    ASSERT_TRUE(router.Get("/static/*filepath", tagHandler("static")));
    router.freeze();

    // Pure percent-decoding on :name preserves '+' literally.
    const RouteMatch ok = router.match(HttpMethod::kGet, "/items/a+b%20c%2Fd");
    EXPECT_EQ(invokeMatched(ok), "item");
    EXPECT_EQ(ok.params.get("name"), "a+b c/d");

    // Invalid %XX, truncated %, and %00 on :name yield kBadRequest (400).
    for (const char* bad : {"/items/%ZZ", "/items/%2", "/items/%00"}) {
        const RouteMatch m = router.match(HttpMethod::kGet, bad);
        EXPECT_EQ(m.kind, MatchKind::kBadRequest) << bad;
        EXPECT_EQ(m.endpoint, nullptr) << bad;
    }

    // *filepath preserves percent-encoding and even invalid escapes verbatim for StaticFileHandler.
    const RouteMatch w1 = router.match(HttpMethod::kGet, "/static/dir/a+b%20c.txt");
    EXPECT_EQ(invokeMatched(w1), "static");
    EXPECT_EQ(w1.params.get("filepath"), "dir/a+b%20c.txt");

    const RouteMatch w2 = router.match(HttpMethod::kGet, "/static/%ZZ/%00");
    EXPECT_EQ(invokeMatched(w2), "static");
    EXPECT_EQ(w2.params.get("filepath"), "%ZZ/%00");
}

TEST(RouterTest, SupportsHeadFallbackExplicitOverrideAllowHeaderAndOptionsAsterisk) {
    Router router;
    ASSERT_TRUE(router.Get("/auto", tagHandler("auto-get")));
    ASSERT_TRUE(router.Get("/override", tagHandler("override-get")));
    ASSERT_TRUE(router.Head("/override", tagHandler("override-head")));
    ASSERT_TRUE(router.Post("/only-post", tagHandler("only-post")));
    ASSERT_TRUE(router.Put("/multi", tagHandler("put")));
    ASSERT_TRUE(router.Delete("/multi", tagHandler("delete")));
    ASSERT_TRUE(router.Patch("/multi", tagHandler("patch")));
    ASSERT_TRUE(router.Options("/multi", tagHandler("options")));
    // Register a root wildcard to verify OPTIONS * is handled BEFORE entering the trie.
    ASSERT_TRUE(router.Get("/*filepath", tagHandler("root-wild")));
    router.freeze();

    // Implicit HEAD fallback to GET.
    const RouteMatch hAuto = router.match(HttpMethod::kHead, "/auto");
    EXPECT_EQ(invokeMatched(hAuto), "auto-get");
    EXPECT_TRUE(hAuto.usedHeadFallback);

    // Explicit HEAD overrides GET.
    const RouteMatch hOverride = router.match(HttpMethod::kHead, "/override");
    EXPECT_EQ(invokeMatched(hOverride), "override-head");
    EXPECT_FALSE(hOverride.usedHeadFallback);

    // Allow header includes implicit HEAD once (no duplicate).
    const RouteMatch mAuto = router.match(HttpMethod::kPost, "/auto");
    EXPECT_EQ(mAuto.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(mAuto.allowHeader, "GET, HEAD");

    const RouteMatch mOverride = router.match(HttpMethod::kPost, "/override");
    EXPECT_EQ(mOverride.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(mOverride.allowHeader, "GET, HEAD");

    // POST-only route excludes HEAD from Allow.
    const RouteMatch mPost = router.match(HttpMethod::kHead, "/only-post");
    EXPECT_EQ(mPost.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(mPost.allowHeader, "POST");

    // Multi-method canonical ordering.
    const RouteMatch mMulti = router.match(HttpMethod::kGet, "/multi");
    EXPECT_EQ(mMulti.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(mMulti.allowHeader, "PUT, DELETE, OPTIONS, PATCH");

    // OPTIONS * handled before trie.
    const RouteMatch optStar = router.match(HttpMethod::kOptions, "*");
    EXPECT_EQ(optStar.kind, MatchKind::kOptionsAsterisk);
    EXPECT_EQ(optStar.allowHeader, "GET, HEAD, POST, PUT, DELETE, OPTIONS, PATCH");

    // HEAD fallback on wildcard route preserves raw capture.
    const RouteMatch hWild = router.match(HttpMethod::kHead, "/a+b%20c");
    EXPECT_EQ(invokeMatched(hWild), "root-wild");
    EXPECT_TRUE(hWild.usedHeadFallback);
    EXPECT_EQ(hWild.params.get("filepath"), "a+b%20c");
}

TEST(RouterTest, TracksWorkerPoolRoutes) {
    Router router;
    EXPECT_FALSE(router.hasWorkerPoolRoutes());
    ASSERT_TRUE(router.Get("/fast", tagHandler("fast"), ExecMode::kIoLoop));
    EXPECT_FALSE(router.hasWorkerPoolRoutes());
    ASSERT_TRUE(router.Get("/slow", tagHandler("slow"), ExecMode::kWorkerPool));
    EXPECT_TRUE(router.hasWorkerPoolRoutes());
}

TEST(RouterTest, FreezeFailsFastWhenWorkerRoutesLackWorkerThreads) {
    {
        Router ioOnly;
        ASSERT_TRUE(ioOnly.Get("/fast", tagHandler("fast"), ExecMode::kIoLoop));
        std::string err;
        EXPECT_TRUE(ioOnly.freeze(0, &err));
        EXPECT_TRUE(ioOnly.isFrozen());
        EXPECT_TRUE(err.empty());
    }
    {
        Router withWorker;
        ASSERT_TRUE(withWorker.Get("/slow", tagHandler("slow"), ExecMode::kWorkerPool));
        std::string err;
        EXPECT_FALSE(withWorker.freeze(0, &err));
        EXPECT_FALSE(withWorker.isFrozen());
        EXPECT_FALSE(err.empty());

        EXPECT_TRUE(withWorker.freeze(2, &err));
        EXPECT_TRUE(withWorker.isFrozen());
    }
}

TEST(RouterTest, PathCursorPreservesEmptySegmentsDoubleSlashesAndDeepBacktracking) {
    Router router;
    ASSERT_TRUE(router.Get("//", tagHandler("double-slash")));
    ASSERT_TRUE(router.Get("/a//b", tagHandler("empty-middle")));
    ASSERT_TRUE(router.Get("/a/:mid/b", tagHandler("param-middle")));
    ASSERT_TRUE(router.Get("/a/:mid/c/", tagHandler("param-trailing")));
    ASSERT_TRUE(router.Get("/static/*filepath", tagHandler("static-wild")));
    ASSERT_TRUE(router.Get("/deep/s1/s2/end", tagHandler("deep-static")));
    ASSERT_TRUE(router.Post("/deep/:p1/:p2/alt", tagHandler("deep-param")));
    ASSERT_TRUE(router.Get("/deep/*rest", tagHandler("deep-wild")));
    router.freeze();

    // Exact empty-segment static routes do not collide with :param or single-slash forms.
    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "//")), "double-slash");
    EXPECT_EQ(router.match(HttpMethod::kGet, "/").kind, MatchKind::kNotFound);
    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/a//b")), "empty-middle");
    EXPECT_EQ(router.match(HttpMethod::kGet, "/a//c/").kind, MatchKind::kNotFound);

    const RouteMatch mid = router.match(HttpMethod::kGet, "/a/x/b");
    EXPECT_EQ(invokeMatched(mid), "param-middle");
    EXPECT_EQ(mid.params.get("mid"), "x");

    const RouteMatch trailing = router.match(HttpMethod::kGet, "/a/x/c/");
    EXPECT_EQ(invokeMatched(trailing), "param-trailing");
    EXPECT_EQ(trailing.params.get("mid"), "x");
    EXPECT_EQ(router.match(HttpMethod::kGet, "/a/x/c").kind, MatchKind::kNotFound);

    // "/static//" has remainder "/" (>= 1 byte) while "/static/" has empty remainder.
    EXPECT_EQ(router.match(HttpMethod::kGet, "/static/").kind, MatchKind::kNotFound);
    const RouteMatch wildSlash = router.match(HttpMethod::kGet, "/static//");
    EXPECT_EQ(invokeMatched(wildSlash), "static-wild");
    EXPECT_EQ(wildSlash.params.get("filepath"), "/");

    // Multi-level backtracking from static -> param -> wildcard preserves exact cursor offsets.
    EXPECT_EQ(invokeMatched(router.match(HttpMethod::kGet, "/deep/s1/s2/end")), "deep-static");

    const RouteMatch backToParam = router.match(HttpMethod::kPost, "/deep/s1/s2/alt");
    EXPECT_EQ(invokeMatched(backToParam), "deep-param");
    EXPECT_EQ(backToParam.params.get("p1"), "s1");
    EXPECT_EQ(backToParam.params.get("p2"), "s2");

    const RouteMatch backToWild = router.match(HttpMethod::kGet, "/deep/s1/s2/miss/tail");
    EXPECT_EQ(invokeMatched(backToWild), "deep-wild");
    EXPECT_EQ(backToWild.params.get("rest"), "s1/s2/miss/tail");

    // Terminal static mismatch stops at 405 instead of backtracking to wildcard.
    const RouteMatch terminal405 = router.match(HttpMethod::kDelete, "/deep/s1/s2/end");
    EXPECT_EQ(terminal405.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(terminal405.allowHeader, "GET, HEAD");
}

TEST(RouterTest, CapturesBeyondInlineStackCapacityAndBacktracksAcrossBoundary) {
    Router router;
    // 10 parameters exceed the inline stack buffer capacity (8) and exercise heap overflow.
    ASSERT_TRUE(router.Get("/ov/:p1/:p2/:p3/:p4/:p5/:p6/:p7/:p8/:p9/:p10/leaf",
                           tagHandler("ov-10-leaf")));
    ASSERT_TRUE(router.Get("/ov/:p1/:p2/:p3/:p4/:p5/:p6/:p7/*rest",
                           tagHandler("ov-7-wild")));
    // 9 parameters + wildcard = 10 captures with wildcard stored in overflow.
    ASSERT_TRUE(router.Get("/ovw/:p1/:p2/:p3/:p4/:p5/:p6/:p7/:p8/:p9/*tail",
                           tagHandler("ovw-9-tail")));
    router.freeze();

    // Direct match across all 10 parameters, including percent decoding in overflow slots.
    const RouteMatch hit10 =
        router.match(HttpMethod::kGet, "/ov/1/2/3/4/5/6/7/8/9/a+b%20c/leaf");
    EXPECT_EQ(invokeMatched(hit10), "ov-10-leaf");
    ASSERT_EQ(hit10.params.size(), 10U);
    EXPECT_EQ(hit10.params.get("p1"), "1");
    EXPECT_EQ(hit10.params.get("p8"), "8");
    EXPECT_EQ(hit10.params.get("p9"), "9");
    EXPECT_EQ(hit10.params.get("p10"), "a+b c");

    // Backtrack from 10 captures (overflow) back down to 7 + wildcard (inline).
    const RouteMatch backToInline =
        router.match(HttpMethod::kGet, "/ov/1/2/3/4/5/6/7/8/9/10/miss");
    EXPECT_EQ(invokeMatched(backToInline), "ov-7-wild");
    ASSERT_EQ(backToInline.params.size(), 8U);
    EXPECT_EQ(backToInline.params.get("p1"), "1");
    EXPECT_EQ(backToInline.params.get("p7"), "7");
    EXPECT_FALSE(backToInline.params.has("p8"));
    EXPECT_FALSE(backToInline.params.has("p9"));
    EXPECT_FALSE(backToInline.params.has("p10"));
    EXPECT_EQ(backToInline.params.get("rest"), "8/9/10/miss");

    // Wildcard capture stored in overflow stays verbatim without percent decoding.
    const RouteMatch wildOverflow =
        router.match(HttpMethod::kGet, "/ovw/1/2/3/4/5/6/7/8/9/x+y%20z/end");
    EXPECT_EQ(invokeMatched(wildOverflow), "ovw-9-tail");
    ASSERT_EQ(wildOverflow.params.size(), 10U);
    EXPECT_EQ(wildOverflow.params.get("p9"), "9");
    EXPECT_EQ(wildOverflow.params.get("tail"), "x+y%20z/end");

    // Invalid percent-encoding in an overflow parameter returns 400 Bad Request.
    const RouteMatch badOverflow =
        router.match(HttpMethod::kGet, "/ov/1/2/3/4/5/6/7/8/9/%ZZ/leaf");
    EXPECT_EQ(badOverflow.kind, MatchKind::kBadRequest);
    EXPECT_EQ(badOverflow.endpoint, nullptr);

    // Terminal method mismatch at overflow depth stops at 405 without backtracking.
    const RouteMatch method405 =
        router.match(HttpMethod::kPost, "/ov/1/2/3/4/5/6/7/8/9/10/leaf");
    EXPECT_EQ(method405.kind, MatchKind::kMethodNotAllowed);
    EXPECT_EQ(method405.allowHeader, "GET, HEAD");
}

} // namespace

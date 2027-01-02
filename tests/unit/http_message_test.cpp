#include "httpserver/http/header_map.h"
#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_response.h"
#include "httpserver/net/buffer.h"

#include <gtest/gtest.h>

#include <functional>
#include <string>
#include <string_view>

namespace {

TEST(HeaderMapTest, NormalizesAsciiCaseAndPreservesMultiValueOrder) {
    httpserver::HeaderMap headers;
    ASSERT_TRUE(headers.add("Set-Cookie", "a=1"));
    ASSERT_TRUE(headers.add("set-cookie", "b=2"));
    ASSERT_TRUE(headers.set("Content-Type", "text/plain"));

    EXPECT_TRUE(headers.has("CONTENT-TYPE"));
    EXPECT_EQ(headers.get("content-type"), std::optional<std::string_view>("text/plain"));
    EXPECT_EQ(headers.get("SET-COOKIE"), std::optional<std::string_view>("a=1"));

    const auto cookies = headers.getAll("set-cookie");
    ASSERT_EQ(cookies.size(), 2U);
    EXPECT_EQ(cookies[0], "a=1");
    EXPECT_EQ(cookies[1], "b=2");

    EXPECT_EQ(headers.entries()[0].first, "set-cookie");
    EXPECT_EQ(headers.entries()[2].first, "content-type");

    ASSERT_TRUE(headers.set("set-cookie", "c=3"));
    const auto replaced = headers.getAll("Set-Cookie");
    ASSERT_EQ(replaced.size(), 1U);
    EXPECT_EQ(replaced[0], "c=3");

    headers.remove("SET-COOKIE");
    EXPECT_FALSE(headers.has("set-cookie"));
    EXPECT_EQ(headers.size(), 1U);
}

TEST(HeaderMapTest, RejectsInvalidTcharAndControlCharactersWithoutMutating) {
    httpserver::HeaderMap headers;
    ASSERT_TRUE(headers.set("X-Valid", "ok\twith\ttab"));

    EXPECT_FALSE(headers.set("", "value"));
    EXPECT_FALSE(headers.set("Bad Name", "value"));
    EXPECT_FALSE(headers.set("Bad:Name", "value"));
    EXPECT_FALSE(headers.add("X-Bad", "line1\r\nInjected: 1"));
    EXPECT_FALSE(headers.add("X-Bad", "line1\nline2"));
    EXPECT_FALSE(headers.add("X-Bad", std::string_view("has\0nul", 7)));
    EXPECT_FALSE(headers.add("X-Bad", std::string_view("ctl\x01x", 5)));
    EXPECT_FALSE(headers.add("X-Bad", std::string_view("del\x7fx", 5)));

    EXPECT_EQ(headers.size(), 1U);
    EXPECT_EQ(headers.get("x-valid"), std::optional<std::string_view>("ok\twith\ttab"));
}

TEST(HeaderMapTest, TracksKnownHeaderPresenceAcrossAllMutationsMovesAndParsing) {
    const std::string_view kKnownNames[] = {
        "Host",
        "Origin",
        "Cookie",
        "Expect",
        "Connection",
        "User-Agent",
        "If-None-Match",
        "Content-Length",
        "Transfer-Encoding",
        "Access-Control-Request-Method",
        "Access-Control-Request-Headers",
    };

    httpserver::HeaderMap headers;
    for (std::string_view name : kKnownNames) {
        EXPECT_FALSE(headers.has(name)) << name;
        EXPECT_EQ(headers.get(name), std::nullopt) << name;
        EXPECT_TRUE(headers.getAll(name).empty()) << name;
    }

    // Invalid mutations must not flip presence bits.
    EXPECT_FALSE(headers.set("Origin", "bad\r\nvalue"));
    EXPECT_FALSE(headers.add("Cookie", "bad\nvalue"));
    EXPECT_FALSE(headers.has("origin"));
    EXPECT_FALSE(headers.has("cookie"));

    // Fast-path set() on absent known headers and add() on repeated known headers.
    ASSERT_TRUE(headers.set("Origin", "https://app.example.com"));
    ASSERT_TRUE(headers.add("Cookie", "a=1"));
    ASSERT_TRUE(headers.add("COOKIE", "b=2"));
    ASSERT_TRUE(headers.set("If-None-Match", "W/\"1-2\""));
    ASSERT_TRUE(headers.set("User-Agent", "probe/1.0"));
    ASSERT_TRUE(headers.set("X-Unrelated", "keep"));

    EXPECT_TRUE(headers.has("ORIGIN"));
    EXPECT_EQ(headers.get("origin"), std::optional<std::string_view>("https://app.example.com"));
    EXPECT_TRUE(headers.has("cookie"));
    EXPECT_EQ(headers.getAll("Cookie").size(), 2U);
    EXPECT_TRUE(headers.has("if-none-match"));
    EXPECT_TRUE(headers.has("user-agent"));
    EXPECT_FALSE(headers.has("expect"));
    EXPECT_FALSE(headers.has("transfer-encoding"));

    // set() collapses duplicate known headers and preserves presence.
    ASSERT_TRUE(headers.set("cookie", "c=3"));
    ASSERT_EQ(headers.getAll("cookie").size(), 1U);
    EXPECT_EQ(headers.get("cookie"), std::optional<std::string_view>("c=3"));

    // remove() clears presence bits so lookups return absent immediately.
    headers.remove("ORIGIN");
    headers.remove("cookie");
    headers.remove("expect"); // no-op remove on already absent known header
    EXPECT_FALSE(headers.has("origin"));
    EXPECT_EQ(headers.get("origin"), std::nullopt);
    EXPECT_TRUE(headers.getAll("origin").empty());
    EXPECT_FALSE(headers.has("cookie"));
    EXPECT_EQ(headers.get("cookie"), std::nullopt);
    EXPECT_TRUE(headers.getAll("cookie").empty());
    EXPECT_TRUE(headers.has("if-none-match"));
    EXPECT_TRUE(headers.has("x-unrelated"));

    // Move preserves bits in destination and resets bits in moved-from map.
    ASSERT_TRUE(headers.set("Origin", "https://moved.example.com"));
    httpserver::HeaderMap moved(std::move(headers));
    EXPECT_TRUE(moved.has("origin"));
    EXPECT_TRUE(moved.has("if-none-match"));
    EXPECT_FALSE(headers.has("origin"));
    ASSERT_TRUE(headers.set("X-Fresh", "1"));
    EXPECT_FALSE(headers.has("origin"));
    EXPECT_FALSE(headers.has("if-none-match"));
    EXPECT_TRUE(headers.has("x-fresh"));

    // clear() resets all presence bits.
    moved.clear();
    EXPECT_FALSE(moved.has("origin"));
    EXPECT_FALSE(moved.has("if-none-match"));
    EXPECT_TRUE(moved.empty());

    // Parser pipelining resets presence bits across requests on the same connection.
    httpserver::Buffer wire;
    wire.append(
        "GET /api HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Origin: https://app.example.com\r\n"
        "Cookie: SID=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\r\n"
        "User-Agent: test-agent\r\n"
        "\r\n"
        "GET /ping HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "X-Probe: 1\r\n"
        "\r\n");

    httpserver::HttpParser parser;
    ASSERT_EQ(parser.parse(wire).status, httpserver::ParseStatus::kComplete);
    const httpserver::HttpRequest req1 = parser.takeRequest();
    EXPECT_TRUE(req1.headers().has("host"));
    EXPECT_TRUE(req1.headers().has("origin"));
    EXPECT_TRUE(req1.headers().has("cookie"));
    EXPECT_TRUE(req1.headers().has("user-agent"));
    EXPECT_FALSE(req1.headers().has("expect"));

    parser.reset();
    ASSERT_EQ(parser.parse(wire).status, httpserver::ParseStatus::kComplete);
    const httpserver::HttpRequest req2 = parser.takeRequest();
    EXPECT_TRUE(req2.headers().has("host"));
    EXPECT_TRUE(req2.headers().has("x-probe"));
    EXPECT_FALSE(req2.headers().has("origin"));
    EXPECT_FALSE(req2.headers().has("cookie"));
    EXPECT_FALSE(req2.headers().has("user-agent"));
    EXPECT_TRUE(req2.headers().getAll("cookie").empty());
    EXPECT_EQ(req2.headers().get("origin"), std::nullopt);
}

TEST(HttpTypesTest, MapsAllSevenMethodsAndStandardReasonPhrases) {
    EXPECT_EQ(httpserver::parseHttpMethod("GET"), httpserver::HttpMethod::kGet);
    EXPECT_EQ(httpserver::parseHttpMethod("HEAD"), httpserver::HttpMethod::kHead);
    EXPECT_EQ(httpserver::parseHttpMethod("POST"), httpserver::HttpMethod::kPost);
    EXPECT_EQ(httpserver::parseHttpMethod("PUT"), httpserver::HttpMethod::kPut);
    EXPECT_EQ(httpserver::parseHttpMethod("DELETE"), httpserver::HttpMethod::kDelete);
    EXPECT_EQ(httpserver::parseHttpMethod("OPTIONS"), httpserver::HttpMethod::kOptions);
    EXPECT_EQ(httpserver::parseHttpMethod("PATCH"), httpserver::HttpMethod::kPatch);
    EXPECT_EQ(httpserver::parseHttpMethod("TRACE"), httpserver::HttpMethod::kUnknown);

    EXPECT_EQ(httpserver::httpMethodToString(httpserver::HttpMethod::kHead), "HEAD");
    EXPECT_EQ(httpserver::httpVersionToString(httpserver::HttpVersion::kHttp11), "HTTP/1.1");
    EXPECT_EQ(httpserver::defaultReasonPhrase(httpserver::HttpStatus::kOk), "OK");
    EXPECT_EQ(httpserver::defaultReasonPhrase(httpserver::HttpStatus::kNotFound), "Not Found");
    EXPECT_EQ(httpserver::defaultReasonPhrase(httpserver::HttpStatus::kInternalServerError),
              "Internal Server Error");
}

TEST(HttpParserTest, ParsesGetAndHeadKeepAliveOneByteAtATime) {
    const std::string raw =
        "HEAD /ping?foo=bar HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "X-Custom: val\r\n"
        "\r\n";

    httpserver::Buffer input;
    httpserver::HttpParser parser;

    for (std::size_t i = 0; i < raw.size(); ++i) {
        input.append(raw.data() + i, 1);
        const httpserver::ParseOutcome outcome = parser.parse(input);
        if (i + 1 < raw.size()) {
            EXPECT_EQ(outcome.status, httpserver::ParseStatus::kNeedMoreData) << "at byte " << i;
        } else {
            ASSERT_EQ(outcome.status, httpserver::ParseStatus::kComplete);
        }
    }

    const httpserver::HttpRequest req = parser.takeRequest();
    EXPECT_EQ(req.method(), httpserver::HttpMethod::kHead);
    EXPECT_EQ(req.version(), httpserver::HttpVersion::kHttp11);
    EXPECT_EQ(req.rawTarget(), "/ping?foo=bar");
    EXPECT_EQ(req.rawPath(), "/ping");
    EXPECT_EQ(req.rawQuery(), "foo=bar");
    EXPECT_TRUE(req.keepAlive());
    EXPECT_EQ(req.headers().get("host"), std::optional<std::string_view>("localhost:8080"));
    EXPECT_EQ(req.headers().get("x-custom"), std::optional<std::string_view>("val"));
    EXPECT_TRUE(input.empty());
}

TEST(HttpParserTest, PipelinedResetPreventsStaleBodyAndHeaderBleed) {
    httpserver::Buffer input;
    input.append(
        "POST /submit HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "X-First: yes\r\n"
        "\r\n"
        "hello"
        "GET /ping HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "\r\n");

    httpserver::HttpParser parser;
    ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
    const httpserver::HttpRequest first = parser.takeRequest();
    EXPECT_EQ(first.method(), httpserver::HttpMethod::kPost);
    EXPECT_EQ(first.body(), "hello");
    EXPECT_TRUE(first.headers().has("x-first"));

    parser.reset();
    ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
    const httpserver::HttpRequest second = parser.takeRequest();
    EXPECT_EQ(second.method(), httpserver::HttpMethod::kGet);
    EXPECT_EQ(second.rawPath(), "/ping");
    EXPECT_TRUE(second.body().empty());
    EXPECT_FALSE(second.headers().has("x-first"));
    EXPECT_TRUE(input.empty());
}

TEST(HttpParserTest, ParsedTargetSharesSingleStorageAndPreservesStandaloneSetterCompatibility) {
    auto isSubsliceOf = [](std::string_view sub, std::string_view whole) {
        if (sub.empty()) {
            return true;
        }
        return std::greater_equal<const char*>{}(sub.data(), whole.data()) &&
               std::less_equal<const char*>{}(sub.data() + sub.size(),
                                              whole.data() + whole.size());
    };

    // Long target (> SSO threshold) with path and query must slice from rawTarget storage.
    {
        const std::string target =
            "/very/long/api/v1/resources/collection/items/1234567890"
            "?alpha=one+two&beta=three%2Bfour&gamma=five";
        httpserver::Buffer input;
        input.append("GET " + target + " HTTP/1.1\r\nHost: localhost\r\n\r\n");

        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);

        httpserver::HttpRequest req = parser.takeRequest();
        EXPECT_EQ(req.rawTarget(), target);
        EXPECT_EQ(req.rawPath(), "/very/long/api/v1/resources/collection/items/1234567890");
        EXPECT_EQ(req.rawQuery(), "alpha=one+two&beta=three%2Bfour&gamma=five");
        EXPECT_TRUE(isSubsliceOf(req.rawPath(), req.rawTarget()));
        EXPECT_TRUE(isSubsliceOf(req.rawQuery(), req.rawTarget()));

        // Move construction preserves target slices and lazy query parsing; moved-from stays safe.
        httpserver::HttpRequest moved(std::move(req));
        EXPECT_EQ(moved.rawTarget(), target);
        EXPECT_EQ(moved.rawPath(), "/very/long/api/v1/resources/collection/items/1234567890");
        EXPECT_EQ(moved.rawQuery(), "alpha=one+two&beta=three%2Bfour&gamma=five");
        EXPECT_TRUE(isSubsliceOf(moved.rawPath(), moved.rawTarget()));
        EXPECT_TRUE(isSubsliceOf(moved.rawQuery(), moved.rawTarget()));
        EXPECT_EQ(moved.queryParam("alpha"), std::optional<std::string_view>("one two"));
        EXPECT_EQ(moved.queryParam("beta"), std::optional<std::string_view>("three+four"));

        // Standalone setRawPath overrides only rawPath, keeping rawTarget and rawQuery intact.
        moved.setRawPath("/overridden/path");
        EXPECT_EQ(moved.rawTarget(), target);
        EXPECT_EQ(moved.rawPath(), "/overridden/path");
        EXPECT_EQ(moved.rawQuery(), "alpha=one+two&beta=three%2Bfour&gamma=five");
        EXPECT_EQ(moved.queryParam("gamma"), std::optional<std::string_view>("five"));

        // Standalone setRawQuery overrides only rawQuery and invalidates lazy query cache.
        moved.setRawQuery("delta=42&alpha=override");
        EXPECT_EQ(moved.rawTarget(), target);
        EXPECT_EQ(moved.rawPath(), "/overridden/path");
        EXPECT_EQ(moved.rawQuery(), "delta=42&alpha=override");
        EXPECT_FALSE(moved.hasQueryParam("gamma"));
        EXPECT_EQ(moved.queryParam("delta"), std::optional<std::string_view>("42"));
        EXPECT_EQ(moved.queryParam("alpha"), std::optional<std::string_view>("override"));
    }

    // Target without query and target with trailing '?' both share rawTarget storage.
    {
        const std::string noQuery = "/very/long/path/without/any/query/string/at/all/1234567890";
        httpserver::Buffer input;
        input.append("GET " + noQuery + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
        httpserver::HttpRequest req = parser.takeRequest();
        EXPECT_EQ(req.rawTarget(), noQuery);
        EXPECT_EQ(req.rawPath(), noQuery);
        EXPECT_TRUE(req.rawQuery().empty());
        EXPECT_TRUE(isSubsliceOf(req.rawPath(), req.rawTarget()));

        // Replacing rawTarget on a parsed request preserves previously parsed rawPath/rawQuery.
        req.setRawTarget("/replaced?k=v");
        EXPECT_EQ(req.rawTarget(), "/replaced?k=v");
        EXPECT_EQ(req.rawPath(), noQuery);
        EXPECT_TRUE(req.rawQuery().empty());
    }

    {
        const std::string trailingQ = "/very/long/path/with/empty/query/marker/1234567890?";
        httpserver::Buffer input;
        input.append("GET " + trailingQ + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
        const httpserver::HttpRequest req = parser.takeRequest();
        EXPECT_EQ(req.rawTarget(), trailingQ);
        EXPECT_EQ(req.rawPath(), "/very/long/path/with/empty/query/marker/1234567890");
        EXPECT_TRUE(req.rawQuery().empty());
        EXPECT_TRUE(isSubsliceOf(req.rawPath(), req.rawTarget()));
    }

    // Default-constructed HttpRequest with standalone setRawTarget keeps rawPath/rawQuery empty.
    {
        httpserver::HttpRequest req;
        req.setRawTarget("/manual?a=1");
        EXPECT_EQ(req.rawTarget(), "/manual?a=1");
        EXPECT_TRUE(req.rawPath().empty());
        EXPECT_TRUE(req.rawQuery().empty());
        EXPECT_TRUE(req.queryParams().empty());
    }
}

TEST(HttpParserTest, RejectsInvalidHeadersBareLfMissingHostAndBadMethodOrVersion) {
    auto parseOnce = [](std::string_view raw) {
        httpserver::Buffer buf;
        buf.append(raw);
        httpserver::HttpParser parser;
        return parser.parse(buf);
    };

    // Whitespace before colon
    {
        const auto o = parseOnce("GET /ping HTTP/1.1\r\nHost : localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Invalid tchar in header name
    {
        const auto o = parseOnce("GET /ping HTTP/1.1\r\nHost: localhost\r\nBad(Name): 1\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Illegal control character in header value
    {
        const auto o = parseOnce(std::string_view("GET /ping HTTP/1.1\r\nHost: localhost\r\nX: a\x01b\r\n\r\n", 47));
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Bare LF
    {
        const auto o = parseOnce("GET /ping HTTP/1.1\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Leading empty line
    {
        const auto o = parseOnce("\r\nGET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Missing Host on HTTP/1.1
    {
        const auto o = parseOnce("GET /ping HTTP/1.1\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Duplicate Host on HTTP/1.1
    {
        const auto o = parseOnce("GET /ping HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    // Unknown valid-token method -> 501
    {
        const auto o = parseOnce("BREW /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kNotImplemented);
    }
    // Unsupported HTTP version -> 505
    {
        const auto o = parseOnce("GET /ping HTTP/2.0\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kHttpVersionNotSupported);
    }
    // HTTP/1.0 default close vs Connection: keep-alive
    {
        httpserver::Buffer buf;
        buf.append("GET /ping HTTP/1.0\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_FALSE(parser.request().keepAlive());
    }
    {
        httpserver::Buffer buf;
        buf.append("GET /ping HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_TRUE(parser.request().keepAlive());
    }
}

TEST(HttpResponseTest, DefaultsToHttp11AndAppliesContentLengthRules) {
    // Default 404 still has HTTP/1.1 and reason phrase.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNotFound);
        resp.setBody("missing");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 404 Not Found\r\n"
                  "connection: keep-alive\r\n"
                  "content-length: 7\r\n"
                  "\r\n"
                  "missing");
    }

    // HEAD suppresses body bytes while preserving computed Content-Length.
    {
        httpserver::HttpResponse resp;
        resp.setBody("pong");
        ASSERT_TRUE(resp.setHeader("Content-Type", "text/plain"));
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kHead, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "content-type: text/plain\r\n"
                  "connection: keep-alive\r\n"
                  "content-length: 4\r\n"
                  "\r\n");
    }

    // HEAD preserves a single explicit Content-Length and deduplicates repeats.
    {
        httpserver::HttpResponse resp;
        ASSERT_TRUE(resp.addHeader("Content-Length", "123"));
        ASSERT_TRUE(resp.addHeader("Content-Length", "456"));
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kHead, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "content-length: 123\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // 204 strips Content-Length and emits no body.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNoContent);
        ASSERT_TRUE(resp.setHeader("Content-Length", "99"));
        resp.setBody("ignored");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 204 No Content\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // 304 emits no body and does not synthesize Content-Length: 0.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNotModified);
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 304 Not Modified\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // One-way closeConnection downgrade + strips user Transfer-Encoding & Connection.
    {
        httpserver::HttpResponse resp;
        ASSERT_TRUE(resp.setHeader("Transfer-Encoding", "chunked"));
        ASSERT_TRUE(resp.setHeader("Connection", "keep-alive"));
        resp.setCloseConnection(true);
        resp.setCloseConnection(false); // must remain true (one-way)
        resp.setBody("bye");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "connection: close\r\n"
                  "content-length: 3\r\n"
                  "\r\n"
                  "bye");
    }
}

TEST(HttpResponseTest, SerializesStatusCodesAndContentLengthsAcrossSizes) {
    // 100 Continue omits connection and content-length headers.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kContinue);
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kPost, true);
        EXPECT_EQ(out.readableView(), "HTTP/1.1 100 Continue\r\n\r\n");
    }

    // Empty body emits content-length: 0.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kServiceUnavailable);
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, false);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 503 Service Unavailable\r\n"
                  "connection: close\r\n"
                  "content-length: 0\r\n"
                  "\r\n");
    }

    // Multi-digit body size serializes exact decimal length.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kOk);
        const std::string payload(100000, 'x');
        resp.setBody(payload);
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "connection: keep-alive\r\n"
                  "content-length: 100000\r\n"
                  "\r\n" +
                      payload);
    }
}

} // namespace

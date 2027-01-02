#include "httpserver/http/header_map.h"
#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_response.h"
#include "httpserver/net/buffer.h"

#include <gtest/gtest.h>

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

#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_request.h"
#include "httpserver/http/http_response.h"
#include "httpserver/http/url_codec.h"
#include "httpserver/net/buffer.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace {

TEST(UrlCodecTest, DecodeQueryComponentConvertsPlusAndPercentAndKeepsMalformedLiteral) {
    EXPECT_EQ(httpserver::decodeQueryComponent(""), "");
    EXPECT_EQ(httpserver::decodeQueryComponent("hello+world"), "hello world");
    EXPECT_EQ(httpserver::decodeQueryComponent("a%20b%2Bc%3D1"), "a b+c=1");
    EXPECT_EQ(httpserver::decodeQueryComponent("%2f%5C"), "/\\");
    EXPECT_EQ(httpserver::decodeQueryComponent("100%"), "100%");
    EXPECT_EQ(httpserver::decodeQueryComponent("bad%2"), "bad%2");
    EXPECT_EQ(httpserver::decodeQueryComponent("bad%ZZok+1"), "bad%ZZok 1");
    EXPECT_EQ(httpserver::decodeQueryComponent("%2G+end%"), "%2G end%");
}

TEST(UrlCodecTest, ParseQueryStringSkipsEmptySegmentsAndPreservesOrderAndMultiValues) {
    EXPECT_TRUE(httpserver::parseQueryString("").empty());
    EXPECT_TRUE(httpserver::parseQueryString("&&&").empty());

    const auto params = httpserver::parseQueryString("&a=1+2&&flag&a=3%2B4&empty=&k=v=w&");
    ASSERT_EQ(params.size(), 5U);
    EXPECT_EQ(params[0].first, "a");
    EXPECT_EQ(params[0].second, "1 2");
    EXPECT_EQ(params[1].first, "flag");
    EXPECT_EQ(params[1].second, "");
    EXPECT_EQ(params[2].first, "a");
    EXPECT_EQ(params[2].second, "3+4");
    EXPECT_EQ(params[3].first, "empty");
    EXPECT_EQ(params[3].second, "");
    EXPECT_EQ(params[4].first, "k");
    EXPECT_EQ(params[4].second, "v=w");
}

TEST(UrlCodecTest, DecodePathPercentPreservesPlusAndRejectsInvalidOrNul) {
    EXPECT_EQ(httpserver::decodePathPercent("/a+b/c%20d%2Be"), std::optional<std::string>("/a+b/c d+e"));
    EXPECT_EQ(httpserver::decodePathPercent(""), std::optional<std::string>(""));
    EXPECT_EQ(httpserver::decodePathPercent("%2f"), std::optional<std::string>("/"));

    EXPECT_EQ(httpserver::decodePathPercent("/bad%"), std::nullopt);
    EXPECT_EQ(httpserver::decodePathPercent("/bad%2"), std::nullopt);
    EXPECT_EQ(httpserver::decodePathPercent("/bad%ZZ"), std::nullopt);
    EXPECT_EQ(httpserver::decodePathPercent("/bad%00"), std::nullopt);
    EXPECT_EQ(httpserver::decodePathPercent(std::string_view("/raw\0nul", 8)), std::nullopt);
}

TEST(HttpRequestQueryTest, LazilyParsesMultiValueQueryAndInvalidatesOnUpdateAndReset) {
    httpserver::HttpRequest req;
    req.setRawPath("/a+b");
    req.setRawQuery("tag=c%2B%2B&q=hello+world&tag=rust");

    EXPECT_EQ(req.rawPath(), "/a+b");
    EXPECT_EQ(req.rawQuery(), "tag=c%2B%2B&q=hello+world&tag=rust");
    EXPECT_TRUE(req.hasQueryParam("q"));
    EXPECT_FALSE(req.hasQueryParam("missing"));
    EXPECT_EQ(req.queryParam("q"), std::optional<std::string_view>("hello world"));
    EXPECT_EQ(req.queryParam("tag"), std::optional<std::string_view>("c++"));
    EXPECT_EQ(req.queryParam("missing"), std::nullopt);

    const auto tags = req.queryParamsAll("tag");
    ASSERT_EQ(tags.size(), 2U);
    EXPECT_EQ(tags[0], "c++");
    EXPECT_EQ(tags[1], "rust");
    EXPECT_EQ(req.queryParams().size(), 3U);

    // Updating rawQuery invalidates lazy cache.
    req.setRawQuery("x=1");
    EXPECT_FALSE(req.hasQueryParam("q"));
    EXPECT_EQ(req.queryParam("x"), std::optional<std::string_view>("1"));
    EXPECT_EQ(req.queryParams().size(), 1U);

    // Value-semantics reset clears everything.
    req = httpserver::HttpRequest{};
    EXPECT_TRUE(req.queryParams().empty());
    EXPECT_FALSE(req.hasQueryParam("x"));
}

namespace {

httpserver::ParseOutcome parseAll(std::string_view raw,
                                  httpserver::HttpParserLimits limits = {}) {
    httpserver::Buffer buf;
    buf.append(raw);
    httpserver::HttpParser parser(limits);
    return parser.parse(buf);
}

} // namespace

TEST(HttpParserComplianceTest, EnforcesMethodTargetAndOversizedRequestLineClassification) {
    // OPTIONS * allowed and preserves rawTarget/rawPath.
    {
        httpserver::Buffer buf;
        buf.append("OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_EQ(parser.request().method(), httpserver::HttpMethod::kOptions);
        EXPECT_EQ(parser.request().rawTarget(), "*");
        EXPECT_EQ(parser.request().rawPath(), "*");
        EXPECT_TRUE(parser.request().rawQuery().empty());
    }

    // Raw path retains '+' and percent encoding without premature decoding.
    {
        httpserver::Buffer buf;
        buf.append("GET /a+b/%20c?q=x+y&q=%2B HTTP/1.1\r\nHost: localhost\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_EQ(parser.request().rawTarget(), "/a+b/%20c?q=x+y&q=%2B");
        EXPECT_EQ(parser.request().rawPath(), "/a+b/%20c");
        EXPECT_EQ(parser.request().rawQuery(), "q=x+y&q=%2B");
        EXPECT_EQ(parser.request().queryParamsAll("q").size(), 2U);
        EXPECT_EQ(parser.request().queryParamsAll("q")[0], "x y");
        EXPECT_EQ(parser.request().queryParamsAll("q")[1], "+");
    }

    // GET * rejected as 400.
    {
        const auto o = parseAll("GET * HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }

    // Proxy forms rejected as 400.
    for (const std::string_view req : {
             "GET http://example.com/path HTTP/1.1\r\nHost: example.com\r\n\r\n",
             "GET example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n",
             "GET /path#frag HTTP/1.1\r\nHost: localhost\r\n\r\n",
             "GET /path\x80 HTTP/1.1\r\nHost: localhost\r\n\r\n",
         }) {
        const auto o = parseAll(req);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError) << req;
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest) << req;
    }

    // CONNECT is not in the 7-method table -> 501.
    {
        const auto o = parseAll("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kNotImplemented);
    }

    // Unknown token method -> 501; invalid token method -> 400.
    {
        const auto o = parseAll("TRACE / HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kNotImplemented);
    }
    {
        const auto o = parseAll("G(T / HTTP/1.1\r\nHost: localhost\r\n\r\n");
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }

    // Oversized request-line classification: URI too long -> 414, malformed/bad line -> 400.
    httpserver::HttpParserLimits smallLimits;
    smallLimits.maxRequestLineBytes = 40;
    smallLimits.maxHeaderBytes = 256;
    {
        // With CRLF present, long URI -> 414.
        const std::string longUri = "GET /" + std::string(40, 'a') + " HTTP/1.1\r\n";
        const auto o = parseAll(longUri, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kUriTooLong);
    }
    {
        // Without CRLF yet, long URI -> 414.
        const std::string longUriNoLf = "GET /" + std::string(45, 'a');
        const auto o = parseAll(longUriNoLf, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kUriTooLong);
    }
    {
        // Oversized method (no space) -> 400.
        const std::string badMethod = std::string(45, 'A') + " / HTTP/1.1\r\n";
        const auto o = parseAll(badMethod, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    {
        // Extra space in oversized request line -> 400.
        const std::string extraSpace = "GET /" + std::string(30, 'a') + " HTTP/1.1 EXTRA\r\n";
        const auto o = parseAll(extraSpace, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    {
        // Garbage version in oversized request line -> 400.
        const std::string badVer = "GET /" + std::string(20, 'a') + " NOTHTTP/99999999999\r\n";
        const auto o = parseAll(badVer, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    {
        // Valid-prefix version without CRLF yet in oversized line -> 414.
        const std::string longUriPartialVer = "GET /" + std::string(34, 'a') + " HTTP/1";
        const auto o = parseAll(longUriPartialVer, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kUriTooLong);
    }
    {
        // Control char or embedded CR in oversized target without LF -> 400.
        const std::string ctlTarget = std::string("GET /a\x01", 7) + std::string(40, 'a');
        const auto o = parseAll(ctlTarget, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
    {
        const std::string crTarget = "GET /a\r" + std::string(40, 'a');
        const auto o = parseAll(crTarget, smallLimits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest);
    }
}

TEST(HttpParserComplianceTest, ParsesIncrementalChunkedWithExtensionsTrailersAndPipelining) {
    const std::string raw =
        "POST /upload HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding:  CHUNKED \r\n"
        "\r\n"
        "5;ext=val;foo=bar\r\n"
        "hello\r\n"
        "6 ; bws=1\r\n"
        " world\r\n"
        "0000;last=yes\r\n"
        "X-Trailer: ignored\r\n"
        "X-Checksum: abc\r\n"
        "\r\n"
        "GET /next HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "\r\n";

    httpserver::Buffer input;
    httpserver::HttpParser parser;

    std::size_t split = 0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        input.append(raw.data() + i, 1);
        const httpserver::ParseOutcome outcome = parser.parse(input);
        if (outcome.status == httpserver::ParseStatus::kComplete) {
            split = i + 1;
            break;
        }
        ASSERT_EQ(outcome.status, httpserver::ParseStatus::kNeedMoreData) << "at byte " << i;
    }

    ASSERT_GT(split, 0U);
    ASSERT_LT(split, raw.size());
    const httpserver::HttpRequest first = parser.takeRequest();
    EXPECT_EQ(first.method(), httpserver::HttpMethod::kPost);
    EXPECT_EQ(first.rawPath(), "/upload");
    EXPECT_EQ(first.body(), "hello world");
    EXPECT_FALSE(first.headers().has("x-trailer"));
    EXPECT_FALSE(first.headers().has("x-checksum"));
    EXPECT_TRUE(first.keepAlive());

    // Append remainder and verify pipelined follow-up request parses cleanly.
    input.append(raw.data() + split, raw.size() - split);
    parser.reset();
    ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
    const httpserver::HttpRequest second = parser.takeRequest();
    EXPECT_EQ(second.method(), httpserver::HttpMethod::kGet);
    EXPECT_EQ(second.rawPath(), "/next");
    EXPECT_TRUE(second.body().empty());
    EXPECT_TRUE(input.empty());
}

TEST(HttpParserComplianceTest, RejectsInvalidChunkedPayloadsAndEnforcesTrailerAndBodyLimits) {
    // Malformed chunk sizes / CRLF / chunk-ext.
    for (const std::string_view bad : {
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n 5\r\nhello\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5 \r\nhello\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0x5\r\nhello\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n+5\r\nhello\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n-1\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\nhello\r\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloXX0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\n0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nBad : 1\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n X-Fold: 1\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX-Tr: 1\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5;bad\x01ext\r\nhello\r\n0\r\n\r\n",
         }) {
        const auto o = parseAll(bad);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError) << bad;
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest) << bad;
    }

    // Cumulative chunked body exceeding maxBodyBytes -> 413.
    {
        httpserver::HttpParserLimits limits;
        limits.maxBodyBytes = 8;
        const auto o = parseAll(
            "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "5\r\n12345\r\n4\r\n6789\r\n0\r\n\r\n",
            limits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kPayloadTooLarge);
    }

    // Trailer exceeding maxHeaderCount -> 431.
    {
        httpserver::HttpParserLimits limits;
        limits.maxHeaderCount = 2; // Host + Transfer-Encoding = 2
        const auto o = parseAll(
            "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "0\r\nX-One: 1\r\n\r\n",
            limits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kRequestHeaderFieldsTooLarge);
    }

    // Trailer exceeding maxHeaderBytes -> 431.
    const std::string headers =
        "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n";
    {
        httpserver::HttpParserLimits limits;
        limits.maxHeaderBytes = headers.size() + 4;
        const auto o = parseAll(headers + "0\r\nX-Too-Big: 123\r\n\r\n", limits);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kRequestHeaderFieldsTooLarge);
    }

    // Exact maxHeaderBytes reached by headers still allows empty terminator 0\r\n\r\n (even split).
    {
        httpserver::HttpParserLimits limits;
        limits.maxHeaderBytes = headers.size();
        const std::string full = headers + "0\r\n\r\n";
        httpserver::Buffer input;
        httpserver::HttpParser parser(limits);
        for (std::size_t i = 0; i < full.size(); ++i) {
            input.append(full.data() + i, 1);
            const auto o = parser.parse(input);
            if (i + 1 < full.size()) {
                ASSERT_EQ(o.status, httpserver::ParseStatus::kNeedMoreData) << "at byte " << i;
            } else {
                ASSERT_EQ(o.status, httpserver::ParseStatus::kComplete);
            }
        }
    }

    // Empty trailer line still stays in body phase until terminator arrives.
    {
        httpserver::Buffer input;
        httpserver::HttpParser parser;
        input.append("POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n");
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_TRUE(parser.inBodyPhase());
        input.append("X-Tr: v\r\n");
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_TRUE(parser.inBodyPhase());
        input.append("\r\n");
        ASSERT_EQ(parser.parse(input).status, httpserver::ParseStatus::kComplete);
    }
}

TEST(HttpParserComplianceTest, EnforcesAntiSmugglingTransferEncodingAndConnectionTokens) {
    // 400 smuggling red lines: TE+CL, duplicate CL, comma CL, space before colon, bare LF, obs-fold.
    for (const std::string_view bad : {
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello",
             "POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5, 5\r\n\r\nhello",
             "GET / HTTP/1.1\r\nHost: localhost\r\nX-A : 1\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: localhost\n\r\n",
             "GET / HTTP/1.1\r\nHost: localhost\r\n continuation\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: localhost\r\n\tcontinuation\r\n\r\n",
             "GET / HTTP/1.1\r\nHost: \r\n\r\n",
         }) {
        const auto o = parseAll(bad);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError) << bad;
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kBadRequest) << bad;
    }

    // Multi-line/comma Transfer-Encoding: anything other than single "chunked" -> 501.
    for (const std::string_view unsupported : {
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked, chunked\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: identity\r\n\r\n",
             "POST / HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: , \r\n\r\n",
         }) {
        const auto o = parseAll(unsupported);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError) << unsupported;
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kNotImplemented) << unsupported;
    }

    // Connection multi-line/comma conflicting tokens conservatively resolve to close.
    {
        httpserver::Buffer buf;
        buf.append("GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\nConnection: close\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_FALSE(parser.request().keepAlive());
    }
    {
        httpserver::Buffer buf;
        buf.append("GET / HTTP/1.0\r\nConnection: keep-alive, CLOSE\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_FALSE(parser.request().keepAlive());
    }
}

TEST(HttpParserComplianceTest, HandlesExpect100ContinueAndCapsInitialBodyReserve) {
    // 1. Valid HTTP/1.1 Expect: 100-continue with Content-Length and empty buffer -> requested.
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: 100-CONTINUE\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_TRUE(parser.expectContinueNeeded());
        EXPECT_TRUE(parser.consumeExpectContinueNeeded());
        EXPECT_FALSE(parser.expectContinueNeeded());
        EXPECT_FALSE(parser.consumeExpectContinueNeeded());
        EXPECT_TRUE(parser.inBodyPhase());
    }

    // 2. Valid HTTP/1.1 Expect: 100-continue with chunked and empty buffer -> requested.
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_TRUE(parser.expectContinueNeeded());
        EXPECT_TRUE(parser.inBodyPhase());
    }

    // 3. Body bytes already buffered -> omitted.
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\nhe");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_FALSE(parser.expectContinueNeeded());
    }

    // 4. Content-Length: 0 or no body -> omitted.
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nExpect: 100-continue\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kComplete);
        EXPECT_FALSE(parser.expectContinueNeeded());
    }

    // 5. HTTP/1.0 ignores Expect (even unknown value).
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.0\r\nContent-Length: 5\r\nExpect: weird\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_FALSE(parser.expectContinueNeeded());
    }

    // 6. Multi-value or unknown Expect on HTTP/1.1 -> 417.
    for (const std::string_view bad : {
             "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: something-else\r\n\r\n",
             "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: 100-continue, other\r\n\r\n",
             "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\nExpect: 100-continue\r\nExpect: 100-continue\r\n\r\n",
         }) {
        const auto o = parseAll(bad);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError) << bad;
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kExpectationFailed) << bad;
    }

    // 7. Content-Length > maxBodyBytes fails with 413 before 100-continue.
    {
        httpserver::HttpParserLimits limits;
        limits.maxBodyBytes = 100;
        httpserver::Buffer buf;
        buf.append(
            "POST /u HTTP/1.1\r\nHost: localhost\r\nContent-Length: 200\r\nExpect: 100-continue\r\n\r\n");
        httpserver::HttpParser parser(limits);
        const auto o = parser.parse(buf);
        EXPECT_EQ(o.status, httpserver::ParseStatus::kError);
        EXPECT_EQ(o.errorStatus, httpserver::HttpStatus::kPayloadTooLarge);
        EXPECT_FALSE(parser.expectContinueNeeded());
    }

    // 8. Initial body reserve is capped at min(Content-Length, 64 KiB).
    {
        httpserver::Buffer buf;
        buf.append(
            "POST /big HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5242880\r\n\r\n");
        httpserver::HttpParser parser;
        ASSERT_EQ(parser.parse(buf).status, httpserver::ParseStatus::kNeedMoreData);
        EXPECT_LE(parser.takeRequest().mutableBody().capacity(), 65536U + 64U);
    }
}

TEST(HttpResponseComplianceTest, EnforcesFourTierContentLengthAndTransferEncodingAndConnection) {
    // Tier 1: 1xx interim omits body, Content-Length, and Connection.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kContinue);
        ASSERT_TRUE(resp.setHeader("Content-Length", "12"));
        ASSERT_TRUE(resp.setHeader("Transfer-Encoding", "chunked"));
        ASSERT_TRUE(resp.setHeader("Connection", "close"));
        resp.setBody("ignored");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kPost, true);
        EXPECT_EQ(out.readableView(), "HTTP/1.1 100 Continue\r\n\r\n");
    }

    // Tier 1: 204 (GET & HEAD) omits body and strips Content-Length, keeps managed Connection.
    for (const auto method : {httpserver::HttpMethod::kGet, httpserver::HttpMethod::kHead}) {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNoContent);
        ASSERT_TRUE(resp.setHeader("Content-Length", "42"));
        ASSERT_TRUE(resp.setHeader("Transfer-Encoding", "chunked"));
        resp.setBody("ignored");
        httpserver::Buffer out;
        resp.serializeTo(out, method, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 204 No Content\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // Tier 2: 304 without explicit Content-Length emits no body and NEVER synthesizes 0.
    {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNotModified);
        resp.setBody("ignored");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 304 Not Modified\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // Tier 2: 304 with explicit Content-Length preserves a single explicit length and omits body.
    for (const auto method : {httpserver::HttpMethod::kGet, httpserver::HttpMethod::kHead}) {
        httpserver::HttpResponse resp;
        resp.setStatus(httpserver::HttpStatus::kNotModified);
        ASSERT_TRUE(resp.addHeader("Content-Length", "1024"));
        ASSERT_TRUE(resp.addHeader("Content-Length", "2048"));
        resp.setBody("ignored");
        httpserver::Buffer out;
        resp.serializeTo(out, method, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 304 Not Modified\r\n"
                  "content-length: 1024\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }

    // Tier 3: HEAD 200 suppresses body and preserves explicit Content-Length or computes from body.
    {
        httpserver::HttpResponse resp;
        ASSERT_TRUE(resp.setHeader("Content-Length", "777"));
        resp.setBody("short");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kHead, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "content-length: 777\r\n"
                  "connection: keep-alive\r\n"
                  "\r\n");
    }
    {
        httpserver::HttpResponse resp;
        resp.setBody("hello!");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kHead, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "connection: keep-alive\r\n"
                  "content-length: 6\r\n"
                  "\r\n");
    }

    // Tier 4: normal response overwrites mismatched explicit Content-Length with body_.size().
    {
        httpserver::HttpResponse resp;
        ASSERT_TRUE(resp.setHeader("Content-Length", "99999"));
        ASSERT_TRUE(resp.setHeader("Transfer-Encoding", "chunked"));
        ASSERT_TRUE(resp.setHeader("Connection", "keep-alive"));
        resp.setCloseConnection(true);
        resp.setCloseConnection(false); // one-way downgrade
        resp.setBody("abcde");
        httpserver::Buffer out;
        resp.serializeTo(out, httpserver::HttpMethod::kGet, true);
        EXPECT_EQ(out.readableView(),
                  "HTTP/1.1 200 OK\r\n"
                  "connection: close\r\n"
                  "content-length: 5\r\n"
                  "\r\n"
                  "abcde");
    }
}

} // namespace

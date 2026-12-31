#include "httpserver/http/static_file_handler.h"
#include "httpserver/log/async_logger.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

using httpserver::AsyncLogger;
using httpserver::AsyncLoggerConfig;
using httpserver::HttpMethod;
using httpserver::HttpStatus;
using httpserver::kMaxAllowedStaticFileBytes;
using httpserver::LogLevel;
using httpserver::LogMode;
using httpserver::RequestContext;
using httpserver::StaticFileConfig;
using httpserver::StaticFileHandler;

class TempDir {
public:
    TempDir() {
        std::string pattern = (fs::temp_directory_path() / "httpserver_static_XXXXXX").string();
        char* created = ::mkdtemp(pattern.data());
        if (created != nullptr) {
            path_ = created;
        }
    }

    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(path_, ec);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    bool valid() const noexcept { return !path_.empty(); }
    const fs::path& path() const noexcept { return path_; }

    void writeFile(const fs::path& relative, std::string_view content) const {
        const fs::path full = path_ / relative;
        fs::create_directories(full.parent_path());
        std::ofstream ofs(full, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.is_open());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ASSERT_TRUE(ofs.good());
    }

private:
    fs::path path_;
};

TEST(StaticFileHandlerTest, CreateValidatesConfigAndRootDirectory) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());
    dir.writeFile("regular.txt", "not a dir");

    std::string err;

    // Missing root directory.
    {
        StaticFileConfig cfg;
        cfg.rootDir = (dir.path() / "does_not_exist").string();
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Root path points to a regular file, not a directory.
    {
        StaticFileConfig cfg;
        cfg.rootDir = (dir.path() / "regular.txt").string();
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Empty rootDir.
    {
        StaticFileConfig cfg;
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Empty paramName.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.paramName.clear();
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Zero maxStaticFileBytes.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = 0;
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // maxStaticFileBytes > 2 MiB.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = kMaxAllowedStaticFileBytes + 1;
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // maxStaticFileBytes + headerHeadroom > maxWriteBufferBytes.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = 1024 * 1024;
        cfg.headerHeadroom = 16 * 1024;
        cfg.maxWriteBufferBytes = 1024 * 1024 + 16 * 1024 - 1;
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Overflow in headerHeadroom / maxWriteBufferBytes comparison.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = 1024;
        cfg.headerHeadroom = std::numeric_limits<std::size_t>::max() - 10;
        cfg.maxWriteBufferBytes = std::numeric_limits<std::size_t>::max();
        err.clear();
        EXPECT_EQ(StaticFileHandler::create(cfg, &err), nullptr);
        EXPECT_FALSE(err.empty());
    }

    // Valid configuration succeeds.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        err.clear();
        auto handler = StaticFileHandler::create(cfg, &err);
        ASSERT_NE(handler, nullptr) << err;
        EXPECT_EQ(handler->config().rootDir, cfg.rootDir);
        EXPECT_EQ(handler->config().maxStaticFileBytes, kMaxAllowedStaticFileBytes);
    }
}

TEST(StaticFileHandlerTest, ServesGetHeadMimeTypesFixedFileAndRejectsOtherMethods) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());
    dir.writeFile("index.html", "<h1>hello</h1>");
    dir.writeFile("assets/app.CSS", "body { color: red; }");
    dir.writeFile("assets/script.mjs", "export const x = 1;");
    dir.writeFile("assets/data.json", "{\"ok\":true}");
    dir.writeFile("assets/blob.unknownext", "raw-bytes");
    dir.writeFile("assets/noext", "plain");
    dir.writeFile("assets/.hidden", "secret-format");
    dir.writeFile("assets/pic.png", std::string("\x89PNG\r\n\x1a\n", 8));

    StaticFileConfig cfg;
    cfg.rootDir = dir.path().string();
    auto created = StaticFileHandler::create(cfg);
    ASSERT_NE(created, nullptr);

    // Drop the caller handle to verify makeHandler()/makeFixedFileHandler() own Impl safely.
    const auto wildcardHandler = created->makeHandler();
    const auto fixedHandler = created->makeFixedFileHandler("index.html");
    created.reset();

    auto runWildcard = [&](HttpMethod method, std::string_view rawFilepath) {
        RequestContext ctx;
        ctx.request.setMethod(method);
        ctx.params.set("filepath", std::string(rawFilepath));
        wildcardHandler(ctx);
        return ctx;
    };

    // Nested GET with uppercase extension.
    {
        auto ctx = runWildcard(HttpMethod::kGet, "assets/app.CSS");
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(ctx.response.body(), "body { color: red; }");
        EXPECT_EQ(ctx.response.headers().get("content-type"), "text/css; charset=utf-8");
        EXPECT_EQ(ctx.response.headers().get("content-length"),
                  std::to_string(ctx.response.body().size()));
    }

    // HEAD returns Content-Type and explicit Content-Length with empty body.
    {
        auto ctx = runWildcard(HttpMethod::kHead, "assets/script.mjs");
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_TRUE(ctx.response.body().empty());
        EXPECT_EQ(ctx.response.headers().get("content-type"), "text/javascript; charset=utf-8");
        EXPECT_EQ(ctx.response.headers().get("content-length"), "19");
    }

    // MIME mappings and octet-stream fallback.
    {
        auto jsonCtx = runWildcard(HttpMethod::kGet, "assets/data.json");
        EXPECT_EQ(jsonCtx.response.headers().get("content-type"), "application/json; charset=utf-8");

        auto pngCtx = runWildcard(HttpMethod::kGet, "assets/pic.png");
        EXPECT_EQ(pngCtx.response.headers().get("content-type"), "image/png");
        EXPECT_EQ(pngCtx.response.body(), std::string("\x89PNG\r\n\x1a\n", 8));

        auto unkCtx = runWildcard(HttpMethod::kGet, "assets/blob.unknownext");
        EXPECT_EQ(unkCtx.response.headers().get("content-type"), "application/octet-stream");

        auto noExtCtx = runWildcard(HttpMethod::kGet, "assets/noext");
        EXPECT_EQ(noExtCtx.response.headers().get("content-type"), "application/octet-stream");

        auto dotCtx = runWildcard(HttpMethod::kGet, "assets/.hidden");
        EXPECT_EQ(dotCtx.response.headers().get("content-type"), "application/octet-stream");
    }

    // Fixed file handler serves GET and HEAD.
    {
        RequestContext getCtx;
        getCtx.request.setMethod(HttpMethod::kGet);
        fixedHandler(getCtx);
        EXPECT_EQ(getCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(getCtx.response.headers().get("content-type"), "text/html; charset=utf-8");
        EXPECT_EQ(getCtx.response.body(), "<h1>hello</h1>");

        RequestContext headCtx;
        headCtx.request.setMethod(HttpMethod::kHead);
        fixedHandler(headCtx);
        EXPECT_EQ(headCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(headCtx.response.headers().get("content-type"), "text/html; charset=utf-8");
        EXPECT_EQ(headCtx.response.headers().get("content-length"), "14");
        EXPECT_TRUE(headCtx.response.body().empty());
    }

    // Unsupported methods return 405 + Allow: GET, HEAD.
    for (const HttpMethod method :
         {HttpMethod::kPost, HttpMethod::kPut, HttpMethod::kDelete, HttpMethod::kPatch,
          HttpMethod::kOptions}) {
        auto ctx = runWildcard(method, "index.html");
        EXPECT_EQ(ctx.response.status(), HttpStatus::kMethodNotAllowed);
        EXPECT_EQ(ctx.response.headers().get("allow"), "GET, HEAD");
    }
}

TEST(StaticFileHandlerTest, FixedFilePathsUseLiteralFileNames) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());

    const struct {
        const char* path;
        std::string_view body;
    } files[] = {
        {"promo_50%.txt", "literal percent"},
        {"a%20b.txt", "literal percent 20"},
        {"a b.txt", "literal space"},
    };
    for (const auto& [path, body] : files) {
        dir.writeFile(path, body);
    }

    StaticFileConfig cfg;
    cfg.rootDir = dir.path().string();
    auto handler = StaticFileHandler::create(cfg);
    ASSERT_NE(handler, nullptr);

    for (const auto& [path, body] : files) {
        SCOPED_TRACE(path);
        RequestContext factoryCtx;
        factoryCtx.request.setMethod(HttpMethod::kGet);
        handler->makeFixedFileHandler(path)(factoryCtx);
        EXPECT_EQ(factoryCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(factoryCtx.response.body(), body);

        RequestContext directCtx;
        directCtx.request.setMethod(HttpMethod::kGet);
        handler->handleFixedFile(directCtx, path);
        EXPECT_EQ(directCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(directCtx.response.body(), body);
    }
}

TEST(StaticFileHandlerTest, SinglePercentDecodeAndPathValidationRejections) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());
    dir.writeFile("a+b c.txt", "plus-and-space");
    dir.writeFile("%2f", "literal-percent-2f");

    StaticFileConfig cfg;
    cfg.rootDir = dir.path().string();
    auto handler = StaticFileHandler::create(cfg);
    ASSERT_NE(handler, nullptr);

    auto run = [&](std::string_view rawPath) {
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        ctx.params.set("filepath", std::string(rawPath));
        handler->handleRequest(ctx);
        return ctx;
    };

    // '+' is preserved literally and %20 decodes to space.
    {
        auto ctx = run("a+b%20c.txt");
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(ctx.response.body(), "plus-and-space");
        EXPECT_EQ(ctx.response.headers().get("content-type"), "text/plain; charset=utf-8");
    }

    // %252f undergoes only a single percent-decode to literal "%2f".
    {
        auto ctx = run("%252f");
        EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(ctx.response.body(), "literal-percent-2f");
    }

    // All traversal / malformed / encoded separator inputs return 400 Bad Request.
    const std::string_view invalidPaths[] = {
        "",
        ".",
        "..",
        "a/../b",
        "a/./b",
        "%2e",
        "%2e%2e",
        "a/%2e%2e/b",
        "/a.txt",
        "a.txt/",
        "a//b.txt",
        "a\\b.txt",
        "a%2fb.txt",
        "a%2Fb.txt",
        "a%5cb.txt",
        "a%5Cb.txt",
        "a%00b.txt",
        "a%ZZb.txt",
        "a%2",
        "a%",
        std::string_view("a\0b.txt", 7),
    };
    for (const std::string_view raw : invalidPaths) {
        SCOPED_TRACE(std::string(raw));
        auto ctx = run(raw);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kBadRequest);
    }

    // Missing param also returns 400.
    {
        RequestContext ctx;
        ctx.request.setMethod(HttpMethod::kGet);
        handler->handleRequest(ctx);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kBadRequest);
    }
}

TEST(StaticFileHandlerTest, FixedFilePathsRejectInvalidSegments) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());

    StaticFileConfig cfg;
    cfg.rootDir = dir.path().string();
    auto handler = StaticFileHandler::create(cfg);
    ASSERT_NE(handler, nullptr);

    const std::string_view invalidPaths[] = {
        "", "../secret", "./a.txt", "/a.txt", "a.txt/", "a//b.txt", "a\\b.txt",
        std::string_view("a\0b.txt", 7),
    };
    for (const std::string_view path : invalidPaths) {
        SCOPED_TRACE(std::string(path));
        RequestContext factoryCtx;
        factoryCtx.request.setMethod(HttpMethod::kGet);
        handler->makeFixedFileHandler(std::string(path))(factoryCtx);
        EXPECT_EQ(factoryCtx.response.status(), HttpStatus::kBadRequest);

        RequestContext directCtx;
        directCtx.request.setMethod(HttpMethod::kGet);
        handler->handleFixedFile(directCtx, path);
        EXPECT_EQ(directCtx.response.status(), HttpStatus::kBadRequest);
    }
}

TEST(StaticFileHandlerTest, HidesMissingDirsSymlinksAndFifoWithUniform404) {
    TempDir root;
    TempDir outside;
    ASSERT_TRUE(root.valid());
    ASSERT_TRUE(outside.valid());

    root.writeFile("real_dir/inside.txt", "inside");
    outside.writeFile("secret.txt", "top-secret");

    std::error_code ec;
    fs::create_directory_symlink(outside.path(), root.path() / "dir_link", ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::create_symlink(outside.path() / "secret.txt", root.path() / "file_link", ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::create_symlink(root.path() / "real_dir" / "inside.txt", root.path() / "internal_link", ec);
    ASSERT_FALSE(ec) << ec.message();

    const fs::path fifoPath = root.path() / "named_pipe";
    ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0) << std::strerror(errno);

    StaticFileConfig cfg;
    cfg.rootDir = root.path().string();
    auto handler = StaticFileHandler::create(cfg);
    ASSERT_NE(handler, nullptr);

    auto run = [&](HttpMethod method, std::string_view rawPath) {
        RequestContext ctx;
        ctx.request.setMethod(method);
        ctx.params.set("filepath", std::string(rawPath));
        handler->handleRequest(ctx);
        return ctx;
    };

    const auto baseline = run(HttpMethod::kGet, "does_not_exist.txt");
    EXPECT_EQ(baseline.response.status(), HttpStatus::kNotFound);

    const std::string_view uniform404Targets[] = {
        "real_dir",
        "dir_link/secret.txt",
        "file_link",
        "internal_link",
        "named_pipe",
        "real_dir/missing.txt",
    };
    for (const std::string_view target : uniform404Targets) {
        SCOPED_TRACE(std::string(target));
        const auto getCtx = run(HttpMethod::kGet, target);
        EXPECT_EQ(getCtx.response.status(), HttpStatus::kNotFound);
        EXPECT_EQ(getCtx.response.body(), baseline.response.body());

        const auto headCtx = run(HttpMethod::kHead, target);
        EXPECT_EQ(headCtx.response.status(), HttpStatus::kNotFound);
    }
}

TEST(StaticFileHandlerTest, OversizedFileReturns500AndLogsWarningAndMultiChunkReadsCompletely) {
    TempDir dir;
    TempDir logDir;
    ASSERT_TRUE(dir.valid());
    ASSERT_TRUE(logDir.valid());

    const std::string exactContent(4096, 'A');
    // Construct >16 KiB content to exercise multiple bounded read() iterations.
    std::string multiChunk;
    multiChunk.reserve(40 * 1024);
    for (std::size_t i = 0; i < 40 * 1024; ++i) {
        multiChunk.push_back(static_cast<char>('a' + (i % 26)));
    }
    dir.writeFile("exact.bin", exactContent);
    dir.writeFile("too_big.bin", std::string(4097, 'B'));
    dir.writeFile("multi.txt", multiChunk);

    const fs::path logPath = logDir.path() / "static_warn.log";
    AsyncLoggerConfig logCfg;
    logCfg.mode = LogMode::kAsync;
    logCfg.minLevel = LogLevel::kWarn;
    logCfg.filePath = logPath.string();
    auto logger = std::make_shared<AsyncLogger>(logCfg);
    std::string logErr;
    ASSERT_TRUE(logger->start(&logErr)) << logErr;

    // 1. Oversized file returns 500 and emits warning log.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = 4096;
        cfg.logger = logger;
        auto handler = StaticFileHandler::create(cfg);
        ASSERT_NE(handler, nullptr);

        RequestContext exactCtx;
        exactCtx.request.setMethod(HttpMethod::kGet);
        exactCtx.params.set("filepath", "exact.bin");
        handler->handleRequest(exactCtx);
        EXPECT_EQ(exactCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(exactCtx.response.body(), exactContent);

        RequestContext bigGetCtx;
        bigGetCtx.request.setMethod(HttpMethod::kGet);
        bigGetCtx.params.set("filepath", "too_big.bin");
        handler->handleRequest(bigGetCtx);
        EXPECT_EQ(bigGetCtx.response.status(), HttpStatus::kInternalServerError);

        RequestContext bigHeadCtx;
        bigHeadCtx.request.setMethod(HttpMethod::kHead);
        bigHeadCtx.params.set("filepath", "too_big.bin");
        handler->handleRequest(bigHeadCtx);
        EXPECT_EQ(bigHeadCtx.response.status(), HttpStatus::kInternalServerError);
    }

    // 2. Multi-chunk read loop handles >16 KiB files accurately.
    {
        StaticFileConfig cfg;
        cfg.rootDir = dir.path().string();
        cfg.maxStaticFileBytes = 64 * 1024;
        auto handler = StaticFileHandler::create(cfg);
        ASSERT_NE(handler, nullptr);

        RequestContext multiCtx;
        multiCtx.request.setMethod(HttpMethod::kGet);
        multiCtx.params.set("filepath", "multi.txt");
        handler->handleRequest(multiCtx);
        EXPECT_EQ(multiCtx.response.status(), HttpStatus::kOk);
        EXPECT_EQ(multiCtx.response.headers().get("content-length"),
                  std::to_string(multiChunk.size()));
        EXPECT_EQ(multiCtx.response.body(), multiChunk);
    }

    logger->stop();

    std::ifstream ifs(logPath);
    ASSERT_TRUE(ifs.is_open());
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string logContents = ss.str();
    EXPECT_NE(logContents.find("WARN"), std::string::npos);
    EXPECT_NE(logContents.find("too_big.bin"), std::string::npos);
}

} // namespace

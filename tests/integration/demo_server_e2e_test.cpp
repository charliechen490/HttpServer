#ifdef HTTPSERVER_DEMO_BIN

#include "integration/http_test_helpers.h"
#include "temp_dir_helper.h"
#include "tls_test_helpers.h"

#include <gtest/gtest.h>

#include <openssl/ssl.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::TempDir;
using httpserver::test_util::TempTlsCertFiles;
using httpserver::test_util::readHttpResponse;

struct CommandResult {
    int exitCode = -1;
    bool exitedNormally = false;
    std::string stdoutText;
    std::string stderrText;
};

std::string drainFd(int fd) {
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    return out;
}

std::vector<char*> buildArgv(const std::string& bin, const std::vector<std::string>& args,
                             std::vector<std::string>& storage) {
    storage.clear();
    storage.reserve(args.size() + 1);
    storage.push_back(bin);
    for (const std::string& a : args) {
        storage.push_back(a);
    }
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (std::string& s : storage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);
    return argv;
}

CommandResult runDemoCommand(const std::vector<std::string>& args,
                             std::optional<rlim_t> nofileSoftLimit = std::nullopt) {
    CommandResult result;
    int outPipe[2]{-1, -1};
    int errPipe[2]{-1, -1};
    if (::pipe(outPipe) != 0) {
        return result;
    }
    if (::pipe(errPipe) != 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        return result;
    }

    const std::string bin = HTTPSERVER_DEMO_BIN;
    std::vector<std::string> storage;
    std::vector<char*> argv = buildArgv(bin, args, storage);

    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        return result;
    }

    if (pid == 0) {
        if (nofileSoftLimit.has_value()) {
            struct rlimit rl{};
            if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) {
                _exit(126);
            }
            rl.rlim_cur = *nofileSoftLimit;
            if (::setrlimit(RLIMIT_NOFILE, &rl) != 0) {
                _exit(126);
            }
        }
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        ::execv(bin.c_str(), argv.data());
        _exit(127);
    }

    ::close(outPipe[1]);
    ::close(errPipe[1]);

    std::thread outThread([&]() { result.stdoutText = drainFd(outPipe[0]); });
    std::thread errThread([&]() { result.stderrText = drainFd(errPipe[0]); });
    outThread.join();
    errThread.join();
    ::close(outPipe[0]);
    ::close(errPipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) {
        result.exitedNormally = true;
        result.exitCode = WEXITSTATUS(status);
    }
    return result;
}

class DemoServerProcess {
public:
    DemoServerProcess() = default;
    ~DemoServerProcess() {
        if (pid_ > 0) {
            (void)::kill(pid_, SIGKILL);
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
            pid_ = -1;
        }
        if (stderrThread_.joinable()) {
            stderrThread_.join();
        }
    }

    DemoServerProcess(const DemoServerProcess&) = delete;
    DemoServerProcess& operator=(const DemoServerProcess&) = delete;

    bool start(const std::vector<std::string>& args,
               std::chrono::milliseconds startupTimeout = std::chrono::seconds(10),
               std::optional<rlim_t> nofileSoftLimit = std::nullopt) {
        int errPipe[2]{-1, -1};
        if (::pipe(errPipe) != 0) {
            return false;
        }

        const std::string bin = HTTPSERVER_DEMO_BIN;
        std::vector<std::string> storage;
        std::vector<char*> argv = buildArgv(bin, args, storage);

        const pid_t pid = ::fork();
        if (pid < 0) {
            ::close(errPipe[0]);
            ::close(errPipe[1]);
            return false;
        }

        if (pid == 0) {
            if (nofileSoftLimit.has_value()) {
                struct rlimit rl{};
                if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) {
                    _exit(126);
                }
                rl.rlim_cur = *nofileSoftLimit;
                if (::setrlimit(RLIMIT_NOFILE, &rl) != 0) {
                    _exit(126);
                }
            }
            ::dup2(errPipe[1], STDERR_FILENO);
            ::close(errPipe[0]);
            ::close(errPipe[1]);
            ::execv(bin.c_str(), argv.data());
            _exit(127);
        }

        pid_ = pid;
        ::close(errPipe[1]);

        // Continuously drain child stderr on a background thread so the pipe never fills.
        stderrThread_ = std::thread([this, readFd = errPipe[0]]() {
            char buf[4096];
            for (;;) {
                const ssize_t n = ::read(readFd, buf, sizeof(buf));
                if (n > 0) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stderrLog_.append(buf, static_cast<std::size_t>(n));
                    if (port_ == 0) {
                        const std::string_view marker = "Listening on ";
                        const std::size_t mpos = stderrLog_.find(marker);
                        if (mpos != std::string::npos) {
                            const std::size_t lineEnd = stderrLog_.find('\n', mpos);
                            if (lineEnd != std::string::npos) {
                                const std::string_view line(
                                    stderrLog_.data() + mpos, lineEnd - mpos);
                                const std::size_t colon = line.rfind(':');
                                if (colon != std::string_view::npos) {
                                    const std::string portStr(line.substr(colon + 1));
                                    const long p = std::strtol(portStr.c_str(), nullptr, 10);
                                    if (p > 0 && p <= 65535) {
                                        port_ = static_cast<std::uint16_t>(p);
                                        cv_.notify_all();
                                    }
                                }
                            }
                        }
                    }
                } else if (n < 0 && errno == EINTR) {
                    continue;
                } else {
                    break;
                }
            }
            ::close(readFd);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stderrEof_ = true;
                cv_.notify_all();
            }
        });

        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, startupTimeout, [&]() { return port_ != 0 || stderrEof_; });
        return port_ != 0;
    }

    std::uint16_t port() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return port_;
    }

    std::string stderrLog() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stderrLog_;
    }

    bool stopAndWait(int signal, int& outExitCode) {
        outExitCode = -1;
        if (pid_ <= 0) {
            return false;
        }
        (void)::kill(pid_, signal);

        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
        pid_ = -1;
        if (stderrThread_.joinable()) {
            stderrThread_.join();
        }
        if (!WIFEXITED(status)) {
            return false;
        }
        outExitCode = WEXITSTATUS(status);
        return true;
    }

private:
    pid_t pid_ = -1;
    std::thread stderrThread_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::string stderrLog_;
    std::uint16_t port_ = 0;
    bool stderrEof_ = false;
};

std::string extractHeaderValue(const std::string& headerBlock, std::string_view lowerName) {
    const std::string needle = std::string(lowerName) + ": ";
    const std::size_t pos = headerBlock.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + needle.size();
    const std::size_t end = headerBlock.find("\r\n", start);
    if (end == std::string::npos) {
        return {};
    }
    return headerBlock.substr(start, end - start);
}

std::string extractSidValue(const std::string& setCookie) {
    const std::string needle = "SID=";
    const std::size_t pos = setCookie.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + needle.size();
    const std::size_t end = setCookie.find(';', start);
    return end == std::string::npos ? setCookie.substr(start)
                                    : setCookie.substr(start, end - start);
}

bool sendPlainRequest(std::uint16_t port,
                      std::string_view rawRequest,
                      bool expectBody,
                      RawHttpResponse& out) {
    ScopedFd fd(connectLoopback(port, 0, 10));
    if (fd.fd < 0) {
        return false;
    }
    if (!sendAll(fd.fd, rawRequest)) {
        return false;
    }
    std::string carry;
    return readHttpResponse(fd.fd, carry, expectBody, out);
}

class SimpleTlsClient {
public:
    explicit SimpleTlsClient(std::uint16_t port) : fd_(connectLoopback(port, 0, 10)) {
        if (fd_.fd < 0) {
            return;
        }
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            return;
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
        if (SSL_CTX_set_min_proto_version(ctx_, TLS1_2_VERSION) != 1 ||
            SSL_CTX_set_max_proto_version(ctx_, TLS1_3_VERSION) != 1) {
            return;
        }
        ssl_ = SSL_new(ctx_);
        if (ssl_ == nullptr || SSL_set_fd(ssl_, fd_.fd) != 1) {
            return;
        }
        connected_ = (SSL_connect(ssl_) == 1);
    }

    ~SimpleTlsClient() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
        }
    }

    SimpleTlsClient(const SimpleTlsClient&) = delete;
    SimpleTlsClient& operator=(const SimpleTlsClient&) = delete;

    bool connected() const noexcept { return connected_; }
    int protocolVersion() const noexcept { return ssl_ != nullptr ? SSL_version(ssl_) : 0; }

    bool request(std::string_view rawRequest, RawHttpResponse& out) {
        out = RawHttpResponse{};
        if (!connected_) {
            return false;
        }
        std::size_t off = 0;
        while (off < rawRequest.size()) {
            std::size_t written = 0;
            if (SSL_write_ex(ssl_, rawRequest.data() + off, rawRequest.size() - off, &written) !=
                1) {
                return false;
            }
            off += written;
        }

        std::string carry;
        char buf[16384];
        std::size_t headerEnd = std::string::npos;
        while ((headerEnd = carry.find("\r\n\r\n")) == std::string::npos) {
            std::size_t n = 0;
            if (SSL_read_ex(ssl_, buf, sizeof(buf), &n) != 1) {
                return false;
            }
            carry.append(buf, n);
        }

        out.headerBlock = carry.substr(0, headerEnd + 4);
        carry.erase(0, headerEnd + 4);

        std::size_t contentLength = 0;
        const std::string clStr = extractHeaderValue(out.headerBlock, "content-length");
        if (!clStr.empty()) {
            contentLength = static_cast<std::size_t>(std::stoull(clStr));
        }

        while (carry.size() < contentLength) {
            std::size_t n = 0;
            if (SSL_read_ex(ssl_, buf, sizeof(buf), &n) != 1) {
                return false;
            }
            carry.append(buf, n);
        }
        out.body = carry.substr(0, contentLength);
        return true;
    }

private:
    ScopedFd fd_;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    bool connected_ = false;
};

TEST(DemoServerE2ETest, VersionAndCliValidation) {
    const CommandResult ver = runDemoCommand({"--version"});
    ASSERT_TRUE(ver.exitedNormally);
    EXPECT_EQ(ver.exitCode, 0);
    EXPECT_NE(ver.stdoutText.find("httpserver"), std::string::npos);

    const std::vector<std::vector<std::string>> invalidInvocations = {
        {"--tls-cert=/tmp/only-cert.pem"},
        {"--tls-key=/tmp/only-key.pem"},
        {"--slow-mode=worker", "--worker-threads=0"},
        {"--static-root=/tmp", "--worker-threads=0"},
        {"--tls-max-version=1.1"},
        {"--access-log=maybe"},
        {"--log-level=bogus"},
        {"--unknown-flag"},
    };
    for (const auto& args : invalidInvocations) {
        const CommandResult res = runDemoCommand(args);
        EXPECT_TRUE(res.exitedNormally);
        EXPECT_NE(res.exitCode, 0) << "expected failure for " << args[0];
    }
}

TEST(DemoServerE2ETest, HttpAllSixEndpointGroupsAndGracefulSigterm) {
    TempDir staticDir;
    ASSERT_TRUE(staticDir.valid());
    ASSERT_TRUE(staticDir.writeFile(
        "index.html", "<!doctype html><html><body>demo-index</body></html>"));
    ASSERT_TRUE(staticDir.writeFile("hello.txt", "hello-static-world"));

    DemoServerProcess proc;
    ASSERT_TRUE(proc.start({
        "--host=127.0.0.1",
        "--port=0",
        "--io-threads=1",
        "--worker-threads=2",
        "--slow-mode=worker",
        "--static-root=" + staticDir.path().string(),
        "--access-log=on",
        "--log-level=info",
    })) << proc.stderrLog();

    const std::uint16_t port = proc.port();
    ASSERT_GT(port, 0);

    // 1. GET /ping
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("text/plain"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");
    }

    // 2. GET /api/items/:id (single-decoded) + Query params & POST /api/echo
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/items/hello%20world%2B1?a=1&b=two%20words&a=3 HTTP/1.1\r\n"
            "Host: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("\"id\":\"hello world+1\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"b\":\"two words\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"a\":[\"1\",\"3\"]"), std::string::npos);

        // Invalid UTF-8 in :id or query keys/values => 400, process stays alive.
        for (const char* target : {"/api/items/%ff",
                                   "/api/items/1?%ff=1&q=%80",
                                   "/api/items/1?%ff=1",
                                   "/api/items/1?q=%ff"}) {
            ASSERT_TRUE(sendPlainRequest(port,
                                         std::string("GET ") + target +
                                             " HTTP/1.1\r\nHost: localhost\r\n"
                                             "Connection: close\r\n\r\n",
                                         true,
                                         resp))
                << target;
            EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos)
                << target;
            EXPECT_NE(resp.body.find("invalid utf-8"), std::string::npos) << target;
        }
        ASSERT_TRUE(sendPlainRequest(
            port, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");

        const std::string body = R"({"msg":"hi","n":42})";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/echo HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("\"msg\":\"hi\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"n\":42"), std::string::npos);

        const std::string badJson = "{not-json";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/echo HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(badJson.size()) + "\r\nConnection: close\r\n\r\n" + badJson,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
    }

    // 3. CORS preflight + Session lifecycle (plaintext => NO Secure flag)
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port,
            "OPTIONS /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Origin: http://localhost:3000\r\n"
            "Access-Control-Request-Method: POST\r\n"
            "Access-Control-Request-Headers: Content-Type\r\n"
            "Connection: close\r\n\r\n",
            false,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "access-control-allow-origin"),
                  "http://localhost:3000");
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "access-control-allow-credentials"), "true");

        ASSERT_TRUE(sendPlainRequest(
            port,
            "OPTIONS /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Origin: http://evil.example\r\n"
            "Access-Control-Request-Method: POST\r\n"
            "Connection: close\r\n\r\n",
            false,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 403 Forbidden\r\n"), std::string::npos);

        // Unauthenticated /me => 401
        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 401 Unauthorized\r\n"), std::string::npos);

        // Client-supplied role injection => 400 and no Set-Cookie
        const std::string roleInjectionBody = R"({"username":"alice","role":"admin"})";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(roleInjectionBody.size()) + "\r\nConnection: close\r\n\r\n" +
                roleInjectionBody,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
        EXPECT_TRUE(extractHeaderValue(resp.headerBlock, "set-cookie").empty());

        // Oversized or empty username => 400 and no Set-Cookie
        const std::string oversizedBody =
            std::string(R"({"username":")") + std::string(65, 'a') + R"("})";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(oversizedBody.size()) + "\r\nConnection: close\r\n\r\n" +
                oversizedBody,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
        EXPECT_TRUE(extractHeaderValue(resp.headerBlock, "set-cookie").empty());

        const std::string emptyUsernameBody = R"({"username":""})";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(emptyUsernameBody.size()) + "\r\nConnection: close\r\n\r\n" +
                emptyUsernameBody,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
        EXPECT_TRUE(extractHeaderValue(resp.headerBlock, "set-cookie").empty());

        // Login => 200 + Set-Cookie without Secure (server assigns role="user")
        const std::string loginBody = R"({"username":"alice"})";
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/login HTTP/1.1\r\nHost: localhost\r\n"
            "Content-Type: application/json\r\nContent-Length: " +
                std::to_string(loginBody.size()) + "\r\nConnection: close\r\n\r\n" + loginBody,
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        const std::string loginCookie = extractHeaderValue(resp.headerBlock, "set-cookie");
        EXPECT_EQ(loginCookie.find("; Secure"), std::string::npos);
        const std::string sid1 = extractSidValue(loginCookie);
        ASSERT_EQ(sid1.size(), 64U);

        // /me authenticated
        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid1 +
                "\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("\"username\":\"alice\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"role\":\"user\""), std::string::npos);

        // Rotate => new SID, old SID invalidated
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/rotate HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid1 +
                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        const std::string sid2 = extractSidValue(extractHeaderValue(resp.headerBlock, "set-cookie"));
        ASSERT_EQ(sid2.size(), 64U);
        EXPECT_NE(sid2, sid1);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid1 +
                "\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 401 Unauthorized\r\n"), std::string::npos);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid2 +
                "\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);

        // Logout => cleared cookie + invalidated session
        ASSERT_TRUE(sendPlainRequest(
            port,
            "POST /api/session/logout HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid2 +
                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        const std::string clearCookie = extractHeaderValue(resp.headerBlock, "set-cookie");
        EXPECT_NE(clearCookie.find("Max-Age=0"), std::string::npos);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid2 +
                "\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 401 Unauthorized\r\n"), std::string::npos);
    }

    // 4. Static files on WorkerPool
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port, "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("demo-index"), std::string::npos);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /static/hello.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "hello-static-world");

        ASSERT_TRUE(sendPlainRequest(
            port,
            "HEAD /static/hello.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            false,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "content-length"),
                  std::to_string(std::string_view("hello-static-world").size()));
        EXPECT_TRUE(resp.body.empty());

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /static/../secret.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
    }

    // 5. Slow endpoint (sleep + cpu + out-of-range guard)
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/slow?ms=15&kind=sleep HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("\"mode\":\"worker\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"kind\":\"sleep\""), std::string::npos);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/slow?ms=10&kind=cpu HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.body.find("\"mode\":\"worker\""), std::string::npos);
        EXPECT_NE(resp.body.find("\"kind\":\"cpu\""), std::string::npos);

        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /api/slow?ms=99999 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
    }

    // 6. Prometheus /metrics endpoint
    {
        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            port,
            "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("text/plain; version=0.0.4"), std::string::npos);
        EXPECT_NE(resp.body.find("httpserver_requests_total "), std::string::npos);
        EXPECT_NE(resp.body.find("httpserver_responses_total{status_class=\"2xx\"} "),
                  std::string::npos);
        EXPECT_NE(resp.body.find("httpserver_active_sessions "), std::string::npos);
    }

    int exitCode = -1;
    ASSERT_TRUE(proc.stopAndWait(SIGTERM, exitCode));
    EXPECT_EQ(exitCode, 0);

    // AsyncLogger flushed access log lines cleanly before exit.
    const std::string logs = proc.stderrLog();
    EXPECT_NE(logs.find("/ping"), std::string::npos);
    EXPECT_NE(logs.find("Graceful shutdown complete"), std::string::npos);
}

TEST(DemoServerE2ETest, HttpsTlsMaxVersion12AndSecureCookieAutoToggle) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    DemoServerProcess proc;
    ASSERT_TRUE(proc.start({
        "--host=127.0.0.1",
        "--port=0",
        "--io-threads=1",
        "--tls-cert=" + certs.certPath(),
        "--tls-key=" + certs.keyPath(),
        "--tls-max-version=1.2",
        "--log-level=info",
    })) << proc.stderrLog();

    const std::uint16_t port = proc.port();
    ASSERT_GT(port, 0);

    SimpleTlsClient client(port);
    ASSERT_TRUE(client.connected());
    EXPECT_EQ(client.protocolVersion(), TLS1_2_VERSION);

    RawHttpResponse resp;
    ASSERT_TRUE(client.request("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n", resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_EQ(resp.body, "pong");

    ASSERT_TRUE(client.request(
        "POST /api/session/login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    const std::string setCookie = extractHeaderValue(resp.headerBlock, "set-cookie");
    EXPECT_NE(setCookie.find("; Secure"), std::string::npos);
    const std::string sid = extractSidValue(setCookie);
    ASSERT_EQ(sid.size(), 64U);

    ASSERT_TRUE(client.request(
        "GET /api/session/me HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid +
            "\r\nConnection: close\r\n\r\n",
        resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp.body.find("\"authenticated\":true"), std::string::npos);

    int exitCode = -1;
    ASSERT_TRUE(proc.stopAndWait(SIGTERM, exitCode));
    EXPECT_EQ(exitCode, 0);
}

TEST(DemoServerE2ETest, LowNofileClampsByDefaultAndFailsWhenExplicit) {
    struct rlimit rl{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &rl), 0);
    if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < 1024) {
        GTEST_SKIP() << "RLIMIT_NOFILE hard limit < 1024";
    }

    // 1. Invalid --max-connections values fail fast with exit code 2.
    {
        const CommandResult res = runDemoCommand({"--max-connections=0"});
        ASSERT_TRUE(res.exitedNormally);
        EXPECT_EQ(res.exitCode, 2);
    }
    {
        const CommandResult res = runDemoCommand({"--max-connections=abc"});
        ASSERT_TRUE(res.exitedNormally);
        EXPECT_EQ(res.exitCode, 2);
    }

    // 2. Omitting --max-connections under RLIMIT_NOFILE=1024 auto-clamps with a warning.
    {
        DemoServerProcess proc;
        ASSERT_TRUE(proc.start(
            {"--host=127.0.0.1", "--port=0", "--log-level=warn"},
            std::chrono::seconds(10),
            static_cast<rlim_t>(1024)))
            << proc.stderrLog();

        RawHttpResponse resp;
        ASSERT_TRUE(sendPlainRequest(
            proc.port(),
            "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
            true,
            resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");

        int exitCode = -1;
        ASSERT_TRUE(proc.stopAndWait(SIGTERM, exitCode));
        EXPECT_EQ(exitCode, 0);
        EXPECT_NE(proc.stderrLog().find("clamping maxConnections to 960"), std::string::npos);
    }

    // 3. Explicit --max-connections exceeding RLIMIT_NOFILE still fails fast clearly.
    {
        const CommandResult res = runDemoCommand(
            {"--host=127.0.0.1", "--port=0", "--max-connections=10000"},
            static_cast<rlim_t>(1024));
        ASSERT_TRUE(res.exitedNormally);
        EXPECT_EQ(res.exitCode, 1);
        EXPECT_NE(res.stderrText.find("RLIMIT_NOFILE"), std::string::npos);
    }
}

} // namespace

#endif // HTTPSERVER_DEMO_BIN

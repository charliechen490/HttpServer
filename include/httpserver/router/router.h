#pragma once

#include "httpserver/http/http_types.h"
#include "httpserver/http/request_context.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver {

enum class ExecMode : std::uint8_t {
    kIoLoop = 0,
    kWorkerPool,
};

struct RouteEndpoint {
    Handler handler;
    ExecMode execMode = ExecMode::kIoLoop;
};

enum class MatchKind : std::uint8_t {
    kMatched = 0,
    kOptionsAsterisk,
    kMethodNotAllowed,
    kNotFound,
    kBadRequest,
};

struct RouteMatch {
    MatchKind kind = MatchKind::kNotFound;
    const RouteEndpoint* endpoint = nullptr;
    RouteParams params;
    std::string allowHeader;
    bool usedHeadFallback = false;
};

// Path-first Segment Trie router frozen prior to Server worker/loop thread launch.
// After freeze(), match() is strictly read-only with zero locks and zero atomics.
class Router {
public:
    Router();
    ~Router();

    Router(const Router&) = delete;
    Router& operator=(const Router&) = delete;
    Router(Router&&) noexcept;
    Router& operator=(Router&&) noexcept;

    [[nodiscard]] bool addRoute(HttpMethod method,
                                std::string_view pattern,
                                Handler handler,
                                ExecMode execMode = ExecMode::kIoLoop,
                                std::string* errorOut = nullptr);

    [[nodiscard]] bool Get(std::string_view pattern,
                           Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop,
                           std::string* errorOut = nullptr);
    [[nodiscard]] bool Head(std::string_view pattern,
                            Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop,
                            std::string* errorOut = nullptr);
    [[nodiscard]] bool Post(std::string_view pattern,
                            Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop,
                            std::string* errorOut = nullptr);
    [[nodiscard]] bool Put(std::string_view pattern,
                           Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop,
                           std::string* errorOut = nullptr);
    [[nodiscard]] bool Delete(std::string_view pattern,
                              Handler handler,
                              ExecMode execMode = ExecMode::kIoLoop,
                              std::string* errorOut = nullptr);
    [[nodiscard]] bool Options(std::string_view pattern,
                               Handler handler,
                               ExecMode execMode = ExecMode::kIoLoop,
                               std::string* errorOut = nullptr);
    [[nodiscard]] bool Patch(std::string_view pattern,
                             Handler handler,
                             ExecMode execMode = ExecMode::kIoLoop,
                             std::string* errorOut = nullptr);

    void freeze() noexcept { frozen_ = true; }
    [[nodiscard]] bool freeze(std::size_t workerThreads, std::string* errorOut = nullptr);
    bool isFrozen() const noexcept { return frozen_; }
    bool hasWorkerPoolRoutes() const noexcept { return hasWorkerPoolRoutes_; }

    // Lock-free, atomic-free read-only lookup; never inspects frozen_.
    RouteMatch match(HttpMethod method, std::string_view rawPath) const;

private:
    struct Node {
        struct StaticChild {
            std::string key;
            std::unique_ptr<Node> child;
        };

        std::string paramName;
        std::vector<StaticChild> staticChildren;
        std::unique_ptr<Node> paramChild;
        std::unique_ptr<Node> wildcardChild;
        std::array<std::optional<RouteEndpoint>, kHttpMethodCount> endpoints{};

        bool hasAnyMethod() const noexcept;
        std::string buildAllowHeader() const;
        std::vector<StaticChild>::iterator findStaticChildIter(std::string_view key) noexcept;
        std::vector<StaticChild>::const_iterator findStaticChildIter(
            std::string_view key) const noexcept;
    };

    struct RawCapture {
        std::string_view name;
        std::string_view rawValue;
        bool isWildcard = false;
    };

    // Stack-allocated small buffer for parameter captures during trie traversal
    // and backtracking; transparently spills beyond kInlineCapacity to heap.
    struct CaptureBuffer {
        static constexpr std::size_t kInlineCapacity = 8;

        void pushBack(RawCapture cap) {
            if (size_ < kInlineCapacity) {
                inlineData_[size_] = cap;
            } else {
                overflow_.push_back(cap);
            }
            ++size_;
        }

        void popBack() noexcept {
            if (size_ == 0) {
                return;
            }
            if (size_ > kInlineCapacity) {
                overflow_.pop_back();
            }
            --size_;
        }

        std::size_t size() const noexcept { return size_; }

        const RawCapture& operator[](std::size_t idx) const noexcept {
            return (idx < kInlineCapacity) ? inlineData_[idx] : overflow_[idx - kInlineCapacity];
        }

    private:
        std::array<RawCapture, kInlineCapacity> inlineData_{};
        std::vector<RawCapture> overflow_;
        std::size_t size_ = 0;
    };

    static RouteMatch finalizeTerminal(const Node& node,
                                       std::size_t methodIdx,
                                       HttpMethod method,
                                       const CaptureBuffer& captures);

    static RouteMatch matchRecursive(const Node& node,
                                     std::string_view rawPath,
                                     std::size_t segOffset,
                                     std::size_t methodIdx,
                                     HttpMethod method,
                                     CaptureBuffer& captures);

    std::unique_ptr<Node> root_;
    bool frozen_ = false;
    bool hasWorkerPoolRoutes_ = false;
};

} // namespace httpserver

#include "httpserver/router/router.h"

#include "httpserver/http/url_codec.h"

#include <algorithm>
#include <string>
#include <vector>

namespace httpserver {
namespace {

void setError(std::string* errorOut, std::string message) {
    if (errorOut != nullptr) {
        *errorOut = std::move(message);
    }
}

enum class SegmentKind : std::uint8_t {
    kStatic = 0,
    kParam,
    kWildcard,
};

struct ParsedSegment {
    SegmentKind kind = SegmentKind::kStatic;
    std::string_view text; // Full segment for static; name without prefix for param/wildcard.
};

bool parsePatternSegments(std::string_view pattern,
                          std::vector<ParsedSegment>& outSegments,
                          std::string* errorOut) {
    if (pattern.empty() || pattern.front() != '/') {
        setError(errorOut, "route pattern must start with '/'");
        return false;
    }
    if (pattern.find('?') != std::string_view::npos ||
        pattern.find('#') != std::string_view::npos ||
        pattern.find('\0') != std::string_view::npos) {
        setError(errorOut, "route pattern must not contain '?', '#', or NUL");
        return false;
    }

    outSegments.clear();
    if (pattern == "/") {
        return true;
    }

    std::vector<std::string_view> rawSegs;
    std::size_t pos = 1;
    while (pos <= pattern.size()) {
        const std::size_t slash = pattern.find('/', pos);
        if (slash == std::string_view::npos) {
            rawSegs.push_back(pattern.substr(pos));
            break;
        }
        rawSegs.push_back(pattern.substr(pos, slash - pos));
        pos = slash + 1;
    }

    std::vector<std::string_view> seenNames;
    outSegments.reserve(rawSegs.size());

    for (std::size_t i = 0; i < rawSegs.size(); ++i) {
        const std::string_view seg = rawSegs[i];
        if (!seg.empty() && seg.front() == ':') {
            const std::string_view name = seg.substr(1);
            if (name.empty()) {
                setError(errorOut, "route parameter name must not be empty");
                return false;
            }
            if (std::find(seenNames.begin(), seenNames.end(), name) != seenNames.end()) {
                setError(errorOut, "duplicate route parameter name '" + std::string(name) + "'");
                return false;
            }
            seenNames.push_back(name);
            outSegments.push_back(ParsedSegment{SegmentKind::kParam, name});
            continue;
        }

        if (!seg.empty() && seg.front() == '*') {
            const std::string_view name = seg.substr(1);
            if (name.empty()) {
                setError(errorOut, "route wildcard name must not be empty");
                return false;
            }
            if (i + 1 != rawSegs.size()) {
                setError(errorOut, "wildcard segment '*" + std::string(name) +
                                       "' must be the final segment");
                return false;
            }
            if (std::find(seenNames.begin(), seenNames.end(), name) != seenNames.end()) {
                setError(errorOut, "duplicate route wildcard name '" + std::string(name) + "'");
                return false;
            }
            seenNames.push_back(name);
            outSegments.push_back(ParsedSegment{SegmentKind::kWildcard, name});
            continue;
        }

        outSegments.push_back(ParsedSegment{SegmentKind::kStatic, seg});
    }

    return true;
}

} // namespace

std::vector<Router::RawSegment> Router::splitRawPathSegments(std::string_view rawPath) {
    std::vector<RawSegment> segments;
    if (rawPath == "/") {
        return segments;
    }

    std::size_t pos = 1;
    while (pos <= rawPath.size()) {
        const std::size_t slash = rawPath.find('/', pos);
        if (slash == std::string_view::npos) {
            segments.push_back(RawSegment{rawPath.substr(pos), pos});
            break;
        }
        segments.push_back(RawSegment{rawPath.substr(pos, slash - pos), pos});
        pos = slash + 1;
    }
    return segments;
}

Router::Router() : root_(std::make_unique<Node>()) {}
Router::~Router() = default;
Router::Router(Router&&) noexcept = default;
Router& Router::operator=(Router&&) noexcept = default;

bool Router::Node::hasAnyMethod() const noexcept {
    for (const auto& ep : endpoints) {
        if (ep.has_value()) {
            return true;
        }
    }
    return false;
}

std::vector<Router::Node::StaticChild>::iterator Router::Node::findStaticChildIter(
    std::string_view key) noexcept {
    return std::lower_bound(
        staticChildren.begin(),
        staticChildren.end(),
        key,
        [](const StaticChild& entry, std::string_view target) { return entry.key < target; });
}

std::vector<Router::Node::StaticChild>::const_iterator Router::Node::findStaticChildIter(
    std::string_view key) const noexcept {
    return std::lower_bound(
        staticChildren.begin(),
        staticChildren.end(),
        key,
        [](const StaticChild& entry, std::string_view target) { return entry.key < target; });
}

std::string Router::Node::buildAllowHeader() const {
    const auto getIdxOpt = httpMethodIndex(HttpMethod::kGet);
    const auto headIdxOpt = httpMethodIndex(HttpMethod::kHead);
    const bool hasGet = getIdxOpt.has_value() && endpoints[*getIdxOpt].has_value();

    std::string allow;
    for (std::size_t i = 0; i < endpoints.size(); ++i) {
        const bool isImplicitHead = (headIdxOpt.has_value() && i == *headIdxOpt && hasGet);
        if (!endpoints[i].has_value() && !isImplicitHead) {
            continue;
        }
        if (!allow.empty()) {
            allow.append(", ");
        }
        allow.append(httpMethodToString(httpMethodFromIndex(i)));
    }
    return allow;
}

bool Router::addRoute(HttpMethod method,
                      std::string_view pattern,
                      Handler handler,
                      ExecMode execMode,
                      std::string* errorOut) {
    if (frozen_) {
        setError(errorOut, "cannot register route after router is frozen");
        return false;
    }

    const auto methodIdxOpt = httpMethodIndex(method);
    if (!methodIdxOpt.has_value()) {
        setError(errorOut, "unsupported HTTP method");
        return false;
    }
    if (!handler) {
        setError(errorOut, "route handler must not be empty");
        return false;
    }

    std::vector<ParsedSegment> segments;
    if (!parsePatternSegments(pattern, segments, errorOut)) {
        return false;
    }

    // Pass 1: validate against existing trie without mutating any node.
    const Node* checkNode = root_.get();
    for (const ParsedSegment& seg : segments) {
        if (checkNode == nullptr) {
            break;
        }
        switch (seg.kind) {
            case SegmentKind::kStatic: {
                const auto it = checkNode->findStaticChildIter(seg.text);
                if (it != checkNode->staticChildren.end() && it->key == seg.text) {
                    checkNode = it->child.get();
                } else {
                    checkNode = nullptr;
                }
                break;
            }
            case SegmentKind::kParam:
                if (checkNode->paramChild != nullptr) {
                    if (checkNode->paramChild->paramName != seg.text) {
                        setError(errorOut,
                                 "conflicting parameter name ':" + std::string(seg.text) +
                                     "' with existing ':" + checkNode->paramChild->paramName +
                                     "'");
                        return false;
                    }
                    checkNode = checkNode->paramChild.get();
                } else {
                    checkNode = nullptr;
                }
                break;
            case SegmentKind::kWildcard:
                if (checkNode->wildcardChild != nullptr) {
                    if (checkNode->wildcardChild->paramName != seg.text) {
                        setError(errorOut,
                                 "conflicting wildcard name '*" + std::string(seg.text) +
                                     "' with existing '*" +
                                     checkNode->wildcardChild->paramName + "'");
                        return false;
                    }
                    checkNode = checkNode->wildcardChild.get();
                } else {
                    checkNode = nullptr;
                }
                break;
        }
    }

    if (checkNode != nullptr && checkNode->endpoints[*methodIdxOpt].has_value()) {
        setError(errorOut,
                 "duplicate route for method " + std::string(httpMethodToString(method)) +
                     " and pattern '" + std::string(pattern) + "'");
        return false;
    }

    // Pass 2: insert nodes (all validation already succeeded).
    Node* cur = root_.get();
    for (const ParsedSegment& seg : segments) {
        switch (seg.kind) {
            case SegmentKind::kStatic: {
                auto it = cur->findStaticChildIter(seg.text);
                if (it != cur->staticChildren.end() && it->key == seg.text) {
                    cur = it->child.get();
                } else {
                    Node::StaticChild newEntry{std::string(seg.text), std::make_unique<Node>()};
                    it = cur->staticChildren.insert(it, std::move(newEntry));
                    cur = it->child.get();
                }
                break;
            }
            case SegmentKind::kParam:
                if (cur->paramChild == nullptr) {
                    cur->paramChild = std::make_unique<Node>();
                    cur->paramChild->paramName = std::string(seg.text);
                }
                cur = cur->paramChild.get();
                break;
            case SegmentKind::kWildcard:
                if (cur->wildcardChild == nullptr) {
                    cur->wildcardChild = std::make_unique<Node>();
                    cur->wildcardChild->paramName = std::string(seg.text);
                }
                cur = cur->wildcardChild.get();
                break;
        }
    }

    cur->endpoints[*methodIdxOpt] = RouteEndpoint{std::move(handler), execMode};
    if (execMode == ExecMode::kWorkerPool) {
        hasWorkerPoolRoutes_ = true;
    }
    return true;
}

bool Router::Get(std::string_view pattern,
                 Handler handler,
                 ExecMode execMode,
                 std::string* errorOut) {
    return addRoute(HttpMethod::kGet, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Head(std::string_view pattern,
                  Handler handler,
                  ExecMode execMode,
                  std::string* errorOut) {
    return addRoute(HttpMethod::kHead, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Post(std::string_view pattern,
                  Handler handler,
                  ExecMode execMode,
                  std::string* errorOut) {
    return addRoute(HttpMethod::kPost, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Put(std::string_view pattern,
                 Handler handler,
                 ExecMode execMode,
                 std::string* errorOut) {
    return addRoute(HttpMethod::kPut, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Delete(std::string_view pattern,
                    Handler handler,
                    ExecMode execMode,
                    std::string* errorOut) {
    return addRoute(HttpMethod::kDelete, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Options(std::string_view pattern,
                     Handler handler,
                     ExecMode execMode,
                     std::string* errorOut) {
    return addRoute(HttpMethod::kOptions, pattern, std::move(handler), execMode, errorOut);
}

bool Router::Patch(std::string_view pattern,
                   Handler handler,
                   ExecMode execMode,
                   std::string* errorOut) {
    return addRoute(HttpMethod::kPatch, pattern, std::move(handler), execMode, errorOut);
}

bool Router::freeze(std::size_t workerThreads, std::string* errorOut) {
    if (hasWorkerPoolRoutes_ && workerThreads == 0) {
        setError(errorOut,
                 "cannot freeze router with WorkerPool routes when workerThreads == 0");
        return false;
    }
    frozen_ = true;
    return true;
}

RouteMatch Router::finalizeTerminal(const Node& node,
                                    std::size_t methodIdx,
                                    HttpMethod method,
                                    const std::vector<RawCapture>& captures) {
    RouteMatch result;
    if (!node.hasAnyMethod()) {
        // Pure intermediate node: caller must continue backtracking.
        result.kind = MatchKind::kNotFound;
        return result;
    }

    const RouteEndpoint* matchedEndpoint = nullptr;
    bool usedHeadFallback = false;

    if (node.endpoints[methodIdx].has_value()) {
        matchedEndpoint = &(*node.endpoints[methodIdx]);
    } else if (method == HttpMethod::kHead) {
        const auto getIdxOpt = httpMethodIndex(HttpMethod::kGet);
        if (getIdxOpt.has_value() && node.endpoints[*getIdxOpt].has_value()) {
            matchedEndpoint = &(*node.endpoints[*getIdxOpt]);
            usedHeadFallback = true;
        }
    }

    if (matchedEndpoint == nullptr) {
        // Terminal node with registered methods: stop backtracking and return 405 + Allow.
        result.kind = MatchKind::kMethodNotAllowed;
        result.allowHeader = node.buildAllowHeader();
        return result;
    }

    RouteParams params;
    for (const RawCapture& cap : captures) {
        if (cap.isWildcard) {
            // Wildcard *filepath is passed through verbatim without decoding.
            params.set(std::string(cap.name), std::string(cap.rawValue));
        } else {
            // :param performs single pure percent-decoding ('+' preserved verbatim).
            std::optional<std::string> decoded = decodePathPercent(cap.rawValue);
            if (!decoded.has_value()) {
                result.kind = MatchKind::kBadRequest;
                result.endpoint = nullptr;
                return result;
            }
            params.set(std::string(cap.name), std::move(*decoded));
        }
    }

    result.kind = MatchKind::kMatched;
    result.endpoint = matchedEndpoint;
    result.params = std::move(params);
    result.usedHeadFallback = usedHeadFallback;
    return result;
}

RouteMatch Router::matchRecursive(const Node& node,
                                  const std::vector<RawSegment>& segments,
                                  std::size_t segIdx,
                                  std::string_view rawPath,
                                  std::size_t methodIdx,
                                  HttpMethod method,
                                  std::vector<RawCapture>& captures) {
    if (segIdx == segments.size()) {
        return finalizeTerminal(node, methodIdx, method, captures);
    }

    const RawSegment& curSeg = segments[segIdx];

    // 1. Static segment (highest priority).
    const auto it = node.findStaticChildIter(curSeg.text);
    if (it != node.staticChildren.end() && it->key == curSeg.text) {
        RouteMatch sub = matchRecursive(
            *it->child, segments, segIdx + 1, rawPath, methodIdx, method, captures);
        if (sub.kind != MatchKind::kNotFound) {
            return sub;
        }
    }

    // 2. Parameter segment (:name) - never matches an empty segment.
    if (node.paramChild != nullptr && !curSeg.text.empty()) {
        captures.push_back(RawCapture{node.paramChild->paramName, curSeg.text, false});
        RouteMatch sub = matchRecursive(
            *node.paramChild, segments, segIdx + 1, rawPath, methodIdx, method, captures);
        if (sub.kind != MatchKind::kNotFound) {
            return sub;
        }
        captures.pop_back();
    }

    // 3. Final wildcard segment (*filepath) - must capture >= 1 byte verbatim.
    if (node.wildcardChild != nullptr && node.wildcardChild->hasAnyMethod()) {
        const std::string_view remainder = rawPath.substr(curSeg.startOffset);
        if (!remainder.empty()) {
            captures.push_back(RawCapture{node.wildcardChild->paramName, remainder, true});
            RouteMatch sub = finalizeTerminal(*node.wildcardChild, methodIdx, method, captures);
            if (sub.kind != MatchKind::kNotFound) {
                return sub;
            }
            captures.pop_back();
        }
    }

    return RouteMatch{};
}

RouteMatch Router::match(HttpMethod method, std::string_view rawPath) const {
    RouteMatch result;

    // Handle OPTIONS * before entering the Segment Trie.
    if (method == HttpMethod::kOptions && rawPath == "*") {
        result.kind = MatchKind::kOptionsAsterisk;
        result.allowHeader = std::string(allSupportedMethodsAllowHeader());
        return result;
    }

    const auto methodIdxOpt = httpMethodIndex(method);
    if (!methodIdxOpt.has_value() || rawPath.empty() || rawPath.front() != '/') {
        result.kind = MatchKind::kNotFound;
        return result;
    }

    const std::vector<RawSegment> segments = splitRawPathSegments(rawPath);
    std::vector<RawCapture> captures;
    return matchRecursive(*root_, segments, 0, rawPath, *methodIdxOpt, method, captures);
}

} // namespace httpserver

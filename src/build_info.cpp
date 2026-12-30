#include "httpserver/build_info.h"

#include "httpserver/detail/build_config.h"

#include <openssl/crypto.h>
#include <openssl/opensslv.h>

static_assert(OPENSSL_VERSION_NUMBER >= 0x30000000L, "OpenSSL 3.0+ is required");

namespace {

#if defined(__has_feature)
#define HTTPSERVER_HAS_FEATURE(x) __has_feature(x)
#else
#define HTTPSERVER_HAS_FEATURE(x) 0
#endif

#if HTTPSERVER_HAS_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
inline constexpr bool kCompilerHasAsan = true;
#else
inline constexpr bool kCompilerHasAsan = false;
#endif

#if HTTPSERVER_HAS_FEATURE(thread_sanitizer) || defined(__SANITIZE_THREAD__)
inline constexpr bool kCompilerHasTsan = true;
#else
inline constexpr bool kCompilerHasTsan = false;
#endif

#undef HTTPSERVER_HAS_FEATURE

#if defined(HTTPSERVER_SANITIZER_NONE)
static_assert(!kCompilerHasAsan && !kCompilerHasTsan,
              "Build metadata reports no sanitizer, but compiler sanitizer instrumentation is enabled");
#elif defined(HTTPSERVER_SANITIZER_ASAN_UBSAN)
static_assert(kCompilerHasAsan && !kCompilerHasTsan,
              "Build metadata reports asan-ubsan, but compiler sanitizer flags do not match");
#elif defined(HTTPSERVER_SANITIZER_TSAN)
static_assert(kCompilerHasTsan && !kCompilerHasAsan,
              "Build metadata reports tsan, but compiler sanitizer flags do not match");
#else
#error "Missing HTTPSERVER_SANITIZER_* macro from generated build_config.h"
#endif

} // namespace

namespace httpserver {

BuildInfo buildInfo() noexcept {
    return BuildInfo{
        detail::build_config::kProjectName,
        detail::build_config::kProjectVersion,
        detail::build_config::kBuildType,
        detail::build_config::kCompilerId,
        detail::build_config::kCompilerVersion,
        detail::build_config::kSanitizers,
    };
}

std::string formatBuildInfo() {
    const BuildInfo info = buildInfo();
    std::string out;
    out.reserve(128);
    out.append(info.projectName);
    out.push_back(' ');
    out.append(info.projectVersion);
    out.append(" | Build: ");
    out.append(info.buildType);
    out.append(" | ");
    out.append(info.compilerId);
    out.push_back(' ');
    out.append(info.compilerVersion);
    out.append(" | Sanitizers: ");
    out.append(info.sanitizers);
    return out;
}

namespace detail {

std::string_view opensslVersionText() noexcept {
    const char* text = OpenSSL_version(OPENSSL_VERSION);
    return text != nullptr ? std::string_view(text) : std::string_view{};
}

} // namespace detail

} // namespace httpserver

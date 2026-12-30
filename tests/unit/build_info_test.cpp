#include "httpserver/build_info.h"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(BuildInfoTest, ExposesNonEmptyBuildMetadata) {
    const httpserver::BuildInfo info = httpserver::buildInfo();

    EXPECT_EQ(info.projectName, "httpserver");
    EXPECT_FALSE(info.projectVersion.empty());
    EXPECT_FALSE(info.buildType.empty());
    EXPECT_FALSE(info.compilerId.empty());
    EXPECT_FALSE(info.compilerVersion.empty());
    EXPECT_FALSE(info.sanitizers.empty());
}

TEST(BuildInfoTest, FormatsBuildMetadataSummary) {
    const httpserver::BuildInfo info = httpserver::buildInfo();
    const std::string formatted = httpserver::formatBuildInfo();

    EXPECT_NE(formatted.find("httpserver "), std::string::npos);
    EXPECT_NE(formatted.find("Build: " + std::string(info.buildType)), std::string::npos);
    EXPECT_NE(formatted.find(std::string(info.compilerId) + " " + std::string(info.compilerVersion)),
              std::string::npos);
    EXPECT_NE(formatted.find("Sanitizers: " + std::string(info.sanitizers)), std::string::npos);
}

TEST(BuildInfoTest, LinksOpenSsl3Privately) {
    const std::string_view version = httpserver::detail::opensslVersionText();
    EXPECT_NE(version.find("OpenSSL 3."), std::string_view::npos) << "Actual: " << version;
}

} // namespace

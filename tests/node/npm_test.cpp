// Unit tests of the npm rules' parts that need no node (NODE-001 to
// NODE-003): the registry, package-lock.json, the tarballs it pins and
// where npm's cache holds them, the version node --version prints, and the
// JUnit reports of npm.test jobs.
#include "ident/node.hpp"
#include "node/npm.hpp"
#include "node/primitives.hpp"

#include "cxx/googletest.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <format>

using namespace jolt::node;

namespace {

const char* lockV3 = R"({
  "name": "web",
  "lockfileVersion": 3,
  "packages": {
    "": {"name": "web", "dependencies": {"left-pad": "1.3.0"}},
    "node_modules/left-pad": {
      "version": "1.3.0",
      "resolved": "https://registry.npmjs.org/left-pad/-/left-pad-1.3.0.tgz",
      "integrity": "sha512-XI5MPzVNApjAyhQzphX8BkmKsKUxD4LdyK24iZeQ5oTtwnfI2DQX8u1HrdCKlrqVgy8PJnHVRthGhutdbuCuqI2w=="
    },
    "node_modules/@scope/x": {
      "version": "2.0.0",
      "resolved": "https://registry.npmjs.org/@scope/x/-/x-2.0.0.tgz",
      "integrity": "sha512-XI5MPzVNApjAyhQzphX8BkmKsKUxD4LdyK24iZeQ5oTtwnfI2DQX8u1HrdCKlrqVgy8PJnHVRthGhutdbuCuqI2w=="
    },
    "packages/ui": {"name": "ui", "version": "1.0.0"},
    "node_modules/ui": {"resolved": "packages/ui", "link": true}
  }
})";

Lock parse(const std::string& text) {
    auto l = ParseLock(text);
    if (auto* e = std::get_if<std::string>(&l)) ADD_FAILURE() << *e;
    return std::get<Lock>(l);
}

}  // namespace

TEST(NODE001, Unit_RegistryURL) {
    EXPECT_EQ(std::get<0>(RegistryURL("")), "https://registry.npmjs.org/");
    EXPECT_EQ(std::get<0>(RegistryURL("https://npm.example.com")), "https://npm.example.com/");
    auto bad = RegistryURL("http://npm.example.com/");
    ASSERT_EQ(bad.index(), 1u);
    EXPECT_NE(std::get<1>(bad).find("npm_config_registry"), std::string::npos);
    EXPECT_NE(std::get<1>(bad).find("http://npm.example.com/"), std::string::npos);
}

TEST(NODE001, Unit_ParseLockVersions) {
    auto l = parse(lockV3);
    EXPECT_EQ(l.version, 3);
    ASSERT_EQ(l.packages.size(), 4u);
    auto v1 = ParseLock(R"({"lockfileVersion": 1, "dependencies": {}})");
    ASSERT_EQ(v1.index(), 1u);
    EXPECT_NE(std::get<std::string>(v1).find("lockfileVersion is 1"), std::string::npos);
}

TEST(NODE001, Unit_PlanMapsPublicRegistry) {
    auto plan = Plan(parse(lockV3), "https://npm.example.com/");
    ASSERT_EQ(plan.index(), 0u) << std::get<std::string>(plan);
    const auto& t = std::get<std::vector<Tarball>>(plan);
    // The two share one hash, so one tarball is fetched: the first in the
    // lock's sorted order, a scoped package's URL mapped as well.
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0].url, "https://npm.example.com/@scope/x/-/x-2.0.0.tgz");
    EXPECT_EQ(t[0].name, "@scope/x");
    EXPECT_EQ(t[0].version, "2.0.0");
    // A registry with a path keeps it.
    auto mirror = Plan(parse(lockV3), "https://npm.example.com/mirror/");
    ASSERT_EQ(mirror.index(), 0u);
    EXPECT_EQ(std::get<std::vector<Tarball>>(mirror)[0].url, "https://npm.example.com/mirror/@scope/x/-/x-2.0.0.tgz");
}

// Rule 3: optional packages whose os or cpu exclude the configuration's
// platform aren't fetched; others, and packages that aren't optional, are.
TEST(NODE001, Unit_PlanSkipsOptionalPackagesOfOtherPlatforms) {
    const std::string sha = "XI5MPzVNApjAyhQzphX8BkmKsKUxD4LdyK24iZeQ5oTtwnfI2DQX8u1HrdCKlrqVgy8PJnHVRthGhutdbuCuqI2w==";
    auto entry = [&](const std::string& name, const std::string& extra, int n) {
        // A distinct integrity per entry, so that none is merged with another.
        std::string i = sha;
        i[0] = static_cast<char>('A' + n);
        return std::format(R"("node_modules/{}": {{"version": "1.0.0", "resolved": "https://registry.npmjs.org/{}/-/{}-1.0.0.tgz", "integrity": "sha512-{}"{}}})",
                           name, name, name.substr(name.rfind('/') + 1), i, extra);
    };
    const std::string text = "{\"lockfileVersion\": 3, \"packages\": {\"\": {}, " +
                             entry("@esbuild/linux-x64", R"(, "optional": true, "os": ["linux"], "cpu": ["x64"])", 0) + ", " +
                             entry("@esbuild/darwin-arm64", R"(, "optional": true, "os": ["darwin"], "cpu": ["arm64"])", 1) + ", " +
                             entry("@esbuild/win32-x64", R"(, "dev": true, "optional": true, "os": ["win32"], "cpu": ["x64"])", 2) + ", " +
                             entry("@esbuild/linux-arm64", R"(, "devOptional": true, "os": ["linux"], "cpu": ["arm64"])", 3) + ", " +
                             entry("not-windows", R"(, "optional": true, "os": ["!win32"])", 4) + ", " +
                             entry("fsevents-like", R"(, "os": ["darwin"])", 5) + "}}";
    auto names = [&](const std::string& os, const std::string& cpu) {
        auto plan = Plan(parse(text), "https://npm.example.com/", os, cpu);
        EXPECT_EQ(plan.index(), 0u);
        std::vector<std::string> out;
        if (plan.index() == 0) {
            for (const auto& t : std::get<0>(plan)) out.push_back(t.name);
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    // fsevents-like isn't optional: it is fetched everywhere.
    EXPECT_EQ(names(NpmOs("linux"), NpmCpu("amd64")), (std::vector<std::string>{"@esbuild/linux-x64", "fsevents-like", "not-windows"}));
    EXPECT_EQ(names(NpmOs("macos"), NpmCpu("arm64")), (std::vector<std::string>{"@esbuild/darwin-arm64", "fsevents-like", "not-windows"}));
    EXPECT_EQ(names(NpmOs("windows"), NpmCpu("amd64")), (std::vector<std::string>{"@esbuild/win32-x64", "fsevents-like"}));
    EXPECT_EQ(names(NpmOs("linux"), NpmCpu("arm64")), (std::vector<std::string>{"@esbuild/linux-arm64", "fsevents-like", "not-windows"}));
    // Without a platform, every entry.
    EXPECT_EQ(names("", "").size(), 6u);
    EXPECT_EQ(NpmOs("macos"), "darwin");
    EXPECT_EQ(NpmOs("windows"), "win32");
    EXPECT_EQ(NpmCpu("amd64"), "x64");
    EXPECT_TRUE(PlatformAllows({}, "linux"));
    EXPECT_FALSE(PlatformAllows({"!linux"}, "linux"));
    EXPECT_TRUE(PlatformAllows({"!win32"}, "linux"));
}

TEST(NODE001, Unit_PlanErrors) {
    auto errorOf = [](const std::string& entry) {
        auto lock = parse(std::string(R"({"lockfileVersion": 3, "packages": {"node_modules/p": )") + entry + "}}");
        auto plan = Plan(lock, "https://npm.example.com/");
        return plan.index() == 1 ? std::get<std::string>(plan) : std::string();
    };
    EXPECT_NE(errorOf(R"({"version": "1.0.0", "resolved": "https://npm.example.com/p/-/p-1.0.0.tgz"})").find("no integrity"), std::string::npos);
    EXPECT_NE(errorOf(R"({"version": "1.0.0", "resolved": "https://npm.example.com/p/-/p-1.0.0.tgz", "integrity": "sha1-abc="})").find("no sha512"),
              std::string::npos);
    EXPECT_NE(errorOf(R"({"version": "1.0.0", "resolved": "https://other.example.com/p.tgz", "integrity": "sha512-AAAA"})").find("outside the registry"),
              std::string::npos);
    EXPECT_NE(errorOf(R"({"version": "1.0.0", "resolved": "git+ssh://git@github.com/a/p.git#abc", "integrity": "sha512-AAAA"})").find("from git"),
              std::string::npos);
    EXPECT_NE(errorOf(R"({"version": "1.0.0", "resolved": "file:../outside", "link": true})").find("outside the project"), std::string::npos);
    const std::string e = errorOf(R"({"version": "1.0.0", "resolved": "https://other.example.com/p.tgz", "integrity": "sha512-AAAA"})");
    EXPECT_NE(e.find("p 1.0.0"), std::string::npos) << e;
}

TEST(NODE001, Unit_ContentPath) {
    const std::string sha = Sha512Base64("hello");
    auto p = ContentPath(sha);
    ASSERT_TRUE(p);
    EXPECT_TRUE(p->starts_with("_cacache/content-v2/sha512/"));
    EXPECT_EQ(p->size(), std::string("_cacache/content-v2/sha512/").size() + 2 + 1 + 2 + 1 + 124);
    EXPECT_FALSE(ContentPath("not base64!"));
    EXPECT_EQ(*Sha512Of("sha1-abc= sha512-xyz"), "xyz");
    EXPECT_FALSE(Sha512Of("sha1-abc="));
}

TEST(NODE001, Unit_NodeVersion) {
    EXPECT_EQ(*jolt::ident::NodeVersion("v22.11.0\n"), "22.11.0");
    EXPECT_FALSE(jolt::ident::NodeVersion("22.11.0"));
    EXPECT_TRUE(jolt::ident::NodeEnvironmentVariable("npm_config_registry"));
    EXPECT_TRUE(jolt::ident::NodeEnvironmentVariable("NODE_OPTIONS"));
    EXPECT_FALSE(jolt::ident::NodeEnvironmentVariable("PATH"));
}

TEST(NODE001, Unit_Workspaces) {
    auto w = Workspaces(R"({"workspaces": ["packages/ui", "packages/api"]})");
    ASSERT_EQ(w.index(), 0u);
    EXPECT_EQ(std::get<0>(w).size(), 2u);
    auto o = Workspaces(R"({"workspaces": {"packages": ["a/*"]}})");
    ASSERT_EQ(o.index(), 0u);
    EXPECT_EQ(std::get<0>(o).front(), "a/*");
    auto s = Scripts(R"({"scripts": {"test": "x", "build": "y"}})");
    ASSERT_TRUE(s);
    EXPECT_EQ(*s, (std::vector<std::string>{"build", "test"}));
}

TEST(NODE003, Unit_NormalizeNodeTestReport) {
    // As node --test's junit reporter writes it: testcases in testsuites.
    const std::string xml = R"(<?xml version="1.0" encoding="utf-8"?>
<testsuites>
  <testcase name="parse flat" time="0.001" classname="test"/>
  <testcase name="parse nested" time="0.002" classname="test">
    <failure type="testCodeFailure" message="boom">boom</failure>
  </testcase>
</testsuites>
)";
    auto parsed = jolt::cxx::googletest::ParseReport(NormalizeReport(xml, "web.tests"));
    ASSERT_EQ(parsed.index(), 0u) << std::get<std::string>(parsed);
    const auto& suites = std::get<std::vector<jolt::cxx::googletest::Suite>>(parsed);
    ASSERT_EQ(suites.size(), 1u);
    ASSERT_EQ(suites[0].cases.size(), 2u);
    EXPECT_TRUE(suites[0].cases[1].failed);
    // A report with its testsuites is left as it is.
    const std::string vitest = R"(<testsuites><testsuite name="a.test.js"><testcase name="t" classname="a.test.js"/></testsuite></testsuites>)";
    EXPECT_EQ(NormalizeReport(vitest, "x"), vitest);
}

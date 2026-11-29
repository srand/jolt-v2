// End-to-end tests of toolchains defined in the rules directory and named
// by configurations (DSL-023), built with the machine's gcc.
#include "engine/session.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class NamedToolchainTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;
    std::string version;  // the machine's gcc's, as it reports it
    std::string major;    // and up to its first dot

    void SetUp() override {
        auto v = jolt::ident::Output({"g++", "-dumpfullversion"});
        if (!v) GTEST_SKIP() << "no g++ on PATH";
        version = *v;
        while (!version.empty() && (version.back() == '\n' || version.back() == '\r')) version.pop_back();
        major = version.substr(0, version.find('.'));
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("named-toolchain-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\nint main() { std::printf(\"hello\\n\"); }\n");
    }
    void TearDown() override {
        std::error_code ec;
        if (!ws.empty()) fs::remove_all(ws.parent_path(), ec);
    }

    // A workspace whose configuration linux-amd64 names toolchain, as
    // written, and whose rules define the given toolchains.
    void workspace(const std::string& toolchain, const std::string& definitions) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n");
        write("rules/toolchains.rules", definitions);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string program() { return jolt::ident::Output({(ws / ".jolt/out/linux-amd64/app/bin/app").string()}).value_or(""); }
};

}  // namespace

TEST_F(NamedToolchainTest, DSL023_S01_AConfigurationNamesADefinedToolchain) {
    // The machine's gcc, by the major version it is a prefix of, and a go
    // toolchain, which the configuration names beside it (DSL-005); the
    // build has no Go jobs (GO-001).
    workspace("[\"gcc" + major + "\", \"go123\"]",
              "toolchain gcc" + major + " : gcc { version = \"" + major + "\" }\ntoolchain go123 : go { version = \"1.23\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_TheWholeVersionMatchesToo) {
    workspace("\"exact\"", "toolchain exact : gcc { version = \"" + version + "\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S02_AToolchainWhoseVersionIsntFoundIsAnError) {
    // 99 is no prefix of the machine's version that ends before a dot, and
    // there is no g++-99.
    workspace("\"gcc99\"", "toolchain gcc99 : gcc { version = \"99\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);  // before the build starts
    std::string e = errors(r);
    EXPECT_NE(e.find("\"gcc99\""), std::string::npos) << e;
    EXPECT_NE(e.find("version 99"), std::string::npos) << e;
    EXPECT_NE(e.find("version " + version), std::string::npos) << e;
    EXPECT_TRUE(r.jobs.empty() || std::none_of(r.jobs.begin(), r.jobs.end(), [](const JobInfo& j) { return j.kind == "cxx.compile"; })) << printed;
}

TEST_F(NamedToolchainTest, DSL023_AVersionThatIsAPrefixNotEndingBeforeADotDoesntMatch) {
    // The machine's major version without its last digit: "1" for 16.1.0.
    if (major.size() < 2) GTEST_SKIP() << "the major version " << major << " has one digit";
    std::string shorter = major.substr(0, major.size() - 1);
    workspace("\"short\"", "toolchain short : gcc { version = \"" + shorter + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"short\""), std::string::npos) << errors(r);
}

TEST_F(NamedToolchainTest, DSL023_TheDefinitionsDriverReplacesThePathLookup) {
    workspace("\"missing\"", "toolchain missing : gcc { cxx = \"/nonexistent/bin/g++\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("/nonexistent/bin/g++"), std::string::npos) << errors(r) << printed;

    // The machine's own g++, by its path.
    const char* path = std::getenv("PATH");
    auto gxx = jolt::ident::FindOnPath("g++", path ? path : "");
    ASSERT_TRUE(gxx);
    workspace("\"mine\"", "toolchain mine : gcc { cxx = \"" + gxx->string() + "\" }\n");
    r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S04_AnInheritedVersionIsCheckedWithTheBasesDriver) {
    // gccx inherits the version 99 of its base, which its own driver, the
    // machine's g++, doesn't have.
    const char* path = std::getenv("PATH");
    auto gxx = jolt::ident::FindOnPath("g++", path ? path : "");
    ASSERT_TRUE(gxx);
    workspace("\"gccx\"", "toolchain gcc99 : gcc { version = \"99\" }\ntoolchain gccx : gcc99 { cxx = \"" + gxx->string() + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"gccx\" of version 99"), std::string::npos) << errors(r);
}

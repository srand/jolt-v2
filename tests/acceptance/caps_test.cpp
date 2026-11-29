// End-to-end tests of capabilities (SANDBOX-004): the jobs of a rule that
// uses caps.network, or that a task's use block grants it, use the
// machine's network; every other job keeps its private loopback. The jobs
// reach a server the test program runs on a non-loopback address of the
// machine, never the internet.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/netserver.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class CapsTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed, ip;
    std::unique_ptr<jolt::testing::TcpServer> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        auto addr = jolt::testing::NonLoopbackAddress();
        if (!addr) GTEST_SKIP() << "the machine has no non-loopback address for the test's server";
        ip = *addr;
        server = std::make_unique<jolt::testing::TcpServer>(ip, "hello\n");
        ASSERT_TRUE(server->Ok()) << "can't listen on " << ip;
        jolt::testing::HelperOnPath();
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("caps-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("rules/hosts.rules", "host jolttest\n");
        // The Background's rule.fetch.npm, with the test program in place of
        // npm: its job fetches from the test's server.
        write("rules/fetch.rules", fetchRules("  use caps.network"));
    }
    void TearDown() override {
        server.reset();
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    std::string port() const { return std::to_string(server->Port()); }

    // A job that runs the helper command (fetch or probe) against the
    // server and keeps what it got in ${out}/<output>.
    std::string jobBlock(const std::string& command, const std::string& output) const {
        return "  job {\n    outputs = [\"" + output + "\"]\n    run     = [\"${host.jolttest}\", \"__jolt-test\", \"" + command + "\", \"" + ip +
               "\", \"" + port() + "\", \"${out}/" + output + "\"]\n  }\n";
    }

    // rules/fetch.rules, with the given third line.
    std::string fetchRules(const std::string& line3) const {
        return "rule fetch.npm {\n  use host.jolttest\n" + line3 + "\n" + jobBlock("fetch", "registry.txt") +
               "  export registry { files = outputs(\".txt\") }\n}\n";
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

}  // namespace

TEST_F(CapsTest, SANDBOX004_S01_TheJobsOfARuleThatUsesCapsNetworkReachTheNetwork) {
    write("web/jolt.build", "task web {\n  use rule.fetch.npm\n}\n");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/web/registry/registry.txt"), "hello\n");
    EXPECT_EQ(server->Connections(), 1);
    EXPECT_EQ(errors(r), "");
}

TEST_F(CapsTest, SANDBOX004_S01_TheJobReadsTheFilesNameResolutionNeeds) {
    // The machine's /etc/hosts and /etc/resolv.conf, not the sandbox's own
    // /etc/hosts with only localhost (SANDBOX-002).
    std::string rules = "rule resolv {\n  use host.jolttest\n  use caps.network\n";
    std::vector<std::string> files;
    for (const char* f : {"/etc/hosts", "/etc/resolv.conf", "/etc/nsswitch.conf"}) {
        std::error_code ec;
        if (!fs::is_regular_file(f, ec)) continue;
        std::string name = fs::path(f).filename().string();
        files.push_back(f);
        rules += "  job {\n    outputs = [\"" + name + "\"]\n    run     = [\"${host.jolttest}\", \"__jolt-test\", \"copy\", \"" + f +
                 "\", \"${out}/" + name + "\"]\n  }\n";
    }
    if (files.empty()) GTEST_SKIP() << "the machine has none of the files";
    rules += "  export etc { files = outputs(\"\") }\n}\n";
    write("rules/resolv.rules", rules);
    write("web/jolt.build", "task web {\n  use rule.resolv\n}\n");
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& f : files) {
        EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/web/etc" / fs::path(f).filename()), read(f)) << f;
    }
}

TEST_F(CapsTest, SANDBOX004_S02_OtherJobsOfTheSameBuildStillHaveNoNetwork) {
    write("rules/curl.rules", "rule curl {\n  use host.jolttest\n" + jobBlock("fetch", "example.txt") + "  export example { files = outputs(\".txt\") }\n}\n");
    write("web/jolt.build", "task web {\n  use rule.fetch.npm\n  use rule.curl\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"web"};
    o.cache_dir = cache;
    o.keep_going = true;
    o.print = [this](const std::string& s) { printed += s; };
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 1) << printed;
    // The job of rule.curl fails, naming it, and couldn't connect.
    EXPECT_NE(errors(r).find("web@linux-amd64-gcc job example.txt"), std::string::npos) << errors(r);
    EXPECT_NE((errors(r) + printed).find("unreachable"), std::string::npos) << errors(r) << printed;
    EXPECT_EQ(errors(r).find("registry.txt"), std::string::npos) << errors(r);
    // Only the job of rule.fetch.npm reached the server.
    EXPECT_EQ(server->Connections(), 1);
}

TEST_F(CapsTest, SANDBOX004_S03_ATaskPassesTheCapabilityToARuleInItsUseBlock) {
    // A workspace rule standing in for rule.docker.build, whose job reaches
    // the network only with the task's use caps.network; the other rule of
    // the task doesn't get it.
    write("rules/image.rules", "rule image {\n  use host.jolttest\n" + jobBlock("fetch", "layer.txt") +
                                   "  export image { files = outputs(\".txt\") }\n}\n\nrule probe {\n  use host.jolttest\n" +
                                   jobBlock("probe", "probe.txt") + "  export probe { files = outputs(\".txt\") }\n}\n");
    write("app/jolt.build", "task app.image {\n  use rule.image {\n    use caps.network\n  }\n  use rule.probe\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app.image/image/layer.txt"), "hello\n");
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app.image/probe/probe.txt"), "error: " + std::string(std::strerror(ENETUNREACH)) + "\n");
    EXPECT_EQ(server->Connections(), 1);
}

TEST_F(CapsTest, SANDBOX004_S04_GrantingTheCapabilityChangesTheJobsFingerprint) {
    write("rules/image.rules", "rule image {\n  use host.jolttest\n" + jobBlock("probe", "layer.txt") + "  export image { files = outputs(\".txt\") }\n}\n");
    write("app/jolt.build", "task app.image {\n  use rule.image\n}\n");
    auto r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app.image/image/layer.txt"), "error: " + std::string(std::strerror(ENETUNREACH)) + "\n");
    ASSERT_EQ(server->Connections(), 0);
    // Unchanged, it is found in the cache.
    ASSERT_EQ(run({"app.image"}).exit_code, 0);
    EXPECT_EQ(printed, "");
    // With use caps.network it isn't, and runs.
    write("app/jolt.build", "task app.image {\n  use rule.image {\n    use caps.network\n  }\n}\n");
    r = run({"app.image"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded app.image@linux-amd64-gcc job layer.txt"), std::string::npos) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app.image/image/layer.txt"), "hello\n");
    EXPECT_EQ(server->Connections(), 1);
}

TEST_F(CapsTest, SANDBOX004_S05_AJobWithNetworkAccessIsCachedLikeAnyOther) {
    write("web/jolt.build", "task web {\n  use rule.fetch.npm\n}\n");
    ASSERT_EQ(run({"web"}).exit_code, 0) << printed;
    ASSERT_EQ(server->Connections(), 1);
    auto r = run({"web"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "") << "a cache hit prints nothing (ENGINE-006)";
    EXPECT_EQ(server->Connections(), 1) << "the cached job doesn't reach the network";
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/web/registry/registry.txt"), "hello\n");
}

TEST_F(CapsTest, SANDBOX004_S06_AnUnknownCapabilityIsAnEvaluationError) {
    write("rules/fetch.rules", fetchRules("  use caps.gpu"));
    write("web/jolt.build", "task web {\n  use rule.fetch.npm\n}\n");
    auto r = run({"web"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("rules/fetch.rules:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("caps.gpu"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the capabilities there are: network"), std::string::npos) << errors(r);
    EXPECT_EQ(server->Connections(), 0);
}

TEST_F(CapsTest, SANDBOX004_S07_CapsNetworkInATaskBodyIsAnEvaluationError) {
    write("web/jolt.build", "task web {\n  use caps.network\n  use rule.fetch.npm\n}\n");
    auto r = run({"web"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("web/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("a capability belongs in a rule or a use block"), std::string::npos) << errors(r);
    EXPECT_EQ(server->Connections(), 0);
}

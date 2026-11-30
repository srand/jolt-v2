// The user's client.conf (DSL-026) in builds and in jolt inspect: its
// errors stop the build before it starts, and jolt inspect -v and jolt
// build -v name the file each cluster setting came from. S01 and S02, which
// connect to a scheduler and a shared cache, are in cluster_test.cpp and
// shared_cache_test.cpp.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sec/testcert.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

// The Background: jolt.workspace sets cache { url = "https://cache.example:9190" }.
const char* workspace = R"(workspace {
  default_config = linux-amd64-gcc
  cache { url = "https://cache.example:9190" }
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// The Background's client.conf.
const char* clientConf = R"(ca = "certs/jolt-test-ca.pem"
cache     { url = "https://10.200.0.100:9190" }
scheduler { url = "https://10.200.0.100:9191" }
)";

class ClientConfTest : public ::testing::Test {
protected:
    fs::path base, ws, config;  // config: $XDG_CONFIG_HOME/jolt

    void SetUp() override {
        base = fs::temp_directory_path() / ("jolt-client-conf-" + std::to_string(::getpid()) + "-" +
                                            ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        config = base / "xdg" / "jolt";
        write(ws / "jolt.workspace", workspace);
        write(ws / "lib/jolt.build", "task lib {\n}\n");
        write(config / "certs/jolt-test-ca.pem", std::string(jolt::testing::certs::Ca1));
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(base, ec);
    }

    static void write(const fs::path& p, const std::string& text) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
    fs::path conf() const { return config / "client.conf"; }

    SessionResult build(std::vector<std::string> requests, int verbosity, std::string& printed) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = base / "cache";
        o.run_jobs = false;
        o.verbosity = verbosity;
        o.client_config = conf();
        o.print = [&printed](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
};

}  // namespace

TEST_F(ClientConfTest, DSL026_S03_AnHttpUrlInClientConfIsAnError) {
    write(conf(), "ca = \"certs/jolt-test-ca.pem\"\ncache { url = \"http://10.200.0.100:9190\" }\n");
    std::string printed;
    auto r = build({"lib"}, 0, printed);
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, conf().string() + ":2:")) << e;
    EXPECT_TRUE(contains(e, "must use https")) << e;
    // Before it starts: no log, no .jolt/out.
    EXPECT_FALSE(fs::exists(ws / ".jolt" / "log"));
    EXPECT_FALSE(fs::exists(ws / ".jolt" / "out"));
}

TEST_F(ClientConfTest, DSL026_S04_AMissingCaFileIsAnError) {
    write(conf(), clientConf);
    fs::remove(config / "certs/jolt-test-ca.pem");
    std::string printed;
    auto r = build({"lib"}, 0, printed);
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, conf().string())) << e;
    EXPECT_TRUE(contains(e, "certs/jolt-test-ca.pem")) << e;
    EXPECT_FALSE(fs::exists(ws / ".jolt" / "log"));
}

TEST_F(ClientConfTest, DSL026_S05_InspectNamesWhereEachSettingCameFrom) {
    write(conf(), clientConf);
    // The CLI reads $XDG_CONFIG_HOME/jolt/client.conf.
    const char* old = std::getenv("XDG_CONFIG_HOME");
    std::string saved = old ? old : "";
    ::setenv("XDG_CONFIG_HOME", config.parent_path().c_str(), 1);
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main({"inspect", "lib", "-v"}, ws, out, err);
    if (old) ::setenv("XDG_CONFIG_HOME", saved.c_str(), 1);
    else ::unsetenv("XDG_CONFIG_HOME");
    std::string text = out.String().str();
    ASSERT_EQ(code, 0) << text << err.String().str();
    EXPECT_TRUE(contains(text, "\nCluster\n")) << text;
    EXPECT_TRUE(contains(text, "scheduler  https://10.200.0.100:9191  from " + conf().string() + "\n")) << text;
    EXPECT_TRUE(contains(text, "cache      https://10.200.0.100:9190  from " + conf().string() + "\n")) << text;
    EXPECT_TRUE(contains(text, "ca         " + (config / "certs/jolt-test-ca.pem").string() + "  from " + conf().string() + "\n")) << text;
    EXPECT_FALSE(contains(text, "cache.example")) << text;
}

TEST_F(ClientConfTest, DSL026_InspectNamesJoltWorkspaceForASettingClientConfLeavesOut) {
    write(conf(), "scheduler { url = \"https://10.200.0.100:9191\" }\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = base / "cache";
    o.client_config = conf();
    auto r = InspectTask(o, "lib", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0);
    ASSERT_TRUE(r.inspection);
    const auto& c = r.inspection->cluster;
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].name, "scheduler");
    EXPECT_EQ(c[0].value, "https://10.200.0.100:9191");
    EXPECT_EQ(c[0].file, conf().string());
    EXPECT_EQ(c[1].name, "cache");
    EXPECT_EQ(c[1].value, "https://cache.example:9190");
    EXPECT_EQ(c[1].file, "jolt.workspace");
}

TEST_F(ClientConfTest, DSL026_BuildMinusVNamesWhereEachSettingCameFrom) {
    write(conf(), "ca = \"certs/jolt-test-ca.pem\"\nscheduler { url = \"https://10.200.0.100:9191\" }\n");
    std::string printed;
    auto r = build({"lib"}, 1, printed);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(contains(printed, "scheduler https://10.200.0.100:9191 from " + conf().string() + "\n")) << printed;
    EXPECT_TRUE(contains(printed, "cache https://cache.example:9190 from jolt.workspace\n")) << printed;
    EXPECT_TRUE(contains(printed, "ca " + (config / "certs/jolt-test-ca.pem").string() + " from " + conf().string() + "\n")) << printed;
    // Not at the default level.
    printed.clear();
    r = build({"lib"}, 0, printed);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(contains(printed, "from jolt.workspace")) << printed;
}

TEST_F(ClientConfTest, DSL026_WithoutClientConfTheWorkspacesSettingsAreUsed) {
    std::string printed;
    auto r = build({"lib"}, 1, printed);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(contains(printed, "cache https://cache.example:9190 from jolt.workspace\n")) << printed;
    EXPECT_FALSE(contains(printed, "scheduler")) << printed;
}

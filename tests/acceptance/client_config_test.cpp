// The user's client.conf (DSL-026) in builds and in jolt inspect: its
// errors stop the build before it starts, and jolt inspect -v and jolt
// build -v name the file each cluster setting came from. S01 and S02, which
// connect to a scheduler and a shared cache, are in cluster_test.cpp and
// shared_cache_test.cpp.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sec/testcert.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>


using namespace jolt::engine;
using namespace jolt::testing;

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
    std::string base, ws, config;  // config: $XDG_CONFIG_HOME/jolt

    void SetUp() override {
        base = Join(TempDir(), "jolt-client-conf-" + std::to_string(gopp::os::Getpid()) + "-" +
                               ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        config = Join(base, "xdg", "jolt");
        write(Join(ws, "jolt.workspace"), workspace);
        write(Join(ws, "lib/jolt.build"), "task lib {\n}\n");
        write(Join(config, "certs/jolt-test-ca.pem"), std::string(jolt::testing::certs::Ca1));
    }
    void TearDown() override {
        RemoveAll(base);
    }

    static void write(const std::string& p, const std::string& text) {
        WriteFile(p, text);
    }
    std::string conf() const { return Join(config, "client.conf"); }

    SessionResult build(std::vector<std::string> requests, int verbosity, std::string& printed) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = Join(base, "cache");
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
    EXPECT_TRUE(contains(e, conf() + ":2:")) << e;
    EXPECT_TRUE(contains(e, "must use https")) << e;
    // Before it starts: no log, no .jolt/out.
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "out")));
}

TEST_F(ClientConfTest, DSL026_S04_AMissingCaFileIsAnError) {
    write(conf(), clientConf);
    Remove(Join(config, "certs/jolt-test-ca.pem"));
    std::string printed;
    auto r = build({"lib"}, 0, printed);
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r);
    EXPECT_TRUE(contains(e, conf())) << e;
    EXPECT_TRUE(contains(e, "certs/jolt-test-ca.pem")) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "log")));
}

TEST_F(ClientConfTest, DSL026_S05_InspectNamesWhereEachSettingCameFrom) {
    write(conf(), clientConf);
    // The CLI reads $XDG_CONFIG_HOME/jolt/client.conf (on Windows
    // %APPDATA%\jolt\client.conf).
#if defined(_WIN32)
    const char* var = "APPDATA";
#else
    const char* var = "XDG_CONFIG_HOME";
#endif
    auto [saved, old] = gopp::os::LookupEnv(var);
    gopp::os::Setenv(var, Dir(config));
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main({"inspect", "lib", "-v"}, ws, out, err);
    if (old) gopp::os::Setenv(var, saved);
    else gopp::os::Unsetenv(var);
    std::string text = out.String().str();
    ASSERT_EQ(code, 0) << text << err.String().str();
    EXPECT_TRUE(contains(text, "\nCluster\n")) << text;
    EXPECT_TRUE(contains(text, "scheduler  https://10.200.0.100:9191  from " + conf() + "\n")) << text;
    EXPECT_TRUE(contains(text, "cache      https://10.200.0.100:9190  from " + conf() + "\n")) << text;
    EXPECT_TRUE(contains(text, "ca         " + Join(config, "certs/jolt-test-ca.pem") + "  from " + conf() + "\n")) << text;
    EXPECT_FALSE(contains(text, "cache.example")) << text;
}

TEST_F(ClientConfTest, DSL026_InspectNamesJoltWorkspaceForASettingClientConfLeavesOut) {
    write(conf(), "scheduler { url = \"https://10.200.0.100:9191\" }\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = Join(base, "cache");
    o.client_config = conf();
    auto r = InspectTask(o, "lib", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0);
    ASSERT_TRUE(r.inspection);
    const auto& c = r.inspection->cluster;
    ASSERT_EQ(c.size(), 2u);
    EXPECT_EQ(c[0].name, "scheduler");
    EXPECT_EQ(c[0].value, "https://10.200.0.100:9191");
    EXPECT_EQ(c[0].file, conf());
    EXPECT_EQ(c[1].name, "cache");
    EXPECT_EQ(c[1].value, "https://cache.example:9190");
    EXPECT_EQ(c[1].file, "jolt.workspace");
}

TEST_F(ClientConfTest, DSL026_BuildMinusVNamesWhereEachSettingCameFrom) {
    write(conf(), "ca = \"certs/jolt-test-ca.pem\"\nscheduler { url = \"https://10.200.0.100:9191\" }\n");
    std::string printed;
    auto r = build({"lib"}, 1, printed);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(contains(printed, "scheduler https://10.200.0.100:9191 from " + conf() + "\n")) << printed;
    EXPECT_TRUE(contains(printed, "cache https://cache.example:9190 from jolt.workspace\n")) << printed;
    EXPECT_TRUE(contains(printed, "ca " + Join(config, "certs/jolt-test-ca.pem") + " from " + conf() + "\n")) << printed;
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

// Tests of the user's client.conf (DSL-026): where it is, what it may hold,
// its ca path, and that it holds no token (SEC-001).
#include "engine/client_config.hpp"
#include "files/paths.hpp"
#include "sec/testcert.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gtest/gtest.h>

#include <string>
#include <variant>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class ClientConfigTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-client-conf-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        os::RemoveAll(dir);
        os::MkdirAll(filepath::Join(dir, "jolt"), 0777);
    }
    void TearDown() override { os::RemoveAll(dir); }

    std::string write(const std::string& rel, const std::string& text) {
        std::string p = filepath::Join(dir, "jolt", rel).str();
        os::MkdirAll(filepath::Dir(p), 0777);
        os::WriteFile(p, text, 0666);
        return p;
    }
    std::string conf() const { return filepath::Join(dir, "jolt", "client.conf").str(); }
    std::variant<ClientConfig, std::string> load(const std::string& text) { return LoadClientConfig(write("client.conf", text)); }
    std::string error(const std::string& text) {
        auto r = load(text);
        if (!std::holds_alternative<std::string>(r)) {
            ADD_FAILURE() << "no error for:\n" << text;
            return {};
        }
        return std::get<std::string>(r);
    }
    static bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
};

}  // namespace

TEST(DSL026, ClientConfIsNextToTheTokenFile) {
#if defined(_WIN32)
    // %APPDATA%\jolt\client.conf, in Jolt's form (DSL-002 rule 10).
    auto [appdata, ok] = os::LookupEnv("APPDATA");
    ASSERT_TRUE(ok);
    EXPECT_EQ(DefaultClientConfig(), filepath::FromOS(appdata.view()).str() + "/jolt/client.conf");
    return;
#endif
    auto [saved, old] = os::LookupEnv("XDG_CONFIG_HOME");
    os::Setenv("XDG_CONFIG_HOME", "/x/config");
    EXPECT_EQ(DefaultClientConfig(), "/x/config/jolt/client.conf");
    os::Unsetenv("XDG_CONFIG_HOME");
    auto [home, hasHome] = os::LookupEnv("HOME");
    EXPECT_EQ(DefaultClientConfig(), filepath::Join(hasHome ? home.view() : ".", ".config/jolt/client.conf").str());
    if (old) os::Setenv("XDG_CONFIG_HOME", saved);
}

TEST_F(ClientConfigTest, DSL026_AMissingFileSetsNothing) {
    auto r = LoadClientConfig(filepath::Join(dir, "jolt", "none.conf").str());
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    const auto& c = std::get<ClientConfig>(r);
    EXPECT_FALSE(c.ca);
    EXPECT_FALSE(c.cache_url);
    EXPECT_FALSE(c.scheduler_url);
}

TEST_F(ClientConfigTest, DSL026_AnEmptyFileSetsNothing) {
    auto r = load("");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_FALSE(std::get<ClientConfig>(r).cache_url);
}

TEST_F(ClientConfigTest, DSL026_ItSetsTheCaTheCacheAndTheScheduler) {
    write("certs/jolt-test-ca.pem", std::string(jolt::testing::certs::Ca1));
    auto r = load("ca = \"certs/jolt-test-ca.pem\"\ncache     { url = \"https://10.200.0.100:9190\" }\nscheduler { url = \"https://10.200.0.100:9191\" }\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    const auto& c = std::get<ClientConfig>(r);
    // Relative to client.conf's directory.
    EXPECT_EQ(c.ca, filepath::Join(dir, "jolt", "certs", "jolt-test-ca.pem").str());
    EXPECT_EQ(c.cache_url, "https://10.200.0.100:9190");
    EXPECT_EQ(c.scheduler_url, "https://10.200.0.100:9191");
}

TEST_F(ClientConfigTest, DSL026_EachSettingIsOptional) {
    auto r = load("scheduler { url = \"https://10.200.0.100:9191\" }\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    const auto& c = std::get<ClientConfig>(r);
    EXPECT_FALSE(c.ca);
    EXPECT_FALSE(c.cache_url);
    EXPECT_EQ(c.scheduler_url, "https://10.200.0.100:9191");
}

TEST_F(ClientConfigTest, DSL026_AnAbsoluteCaIsUsedAsItIs) {
    std::string ca = filepath::Join(dir, "elsewhere", "ca.pem").str();
    os::MkdirAll(filepath::Dir(ca), 0777);
    os::WriteFile(ca, jolt::testing::certs::Ca1, 0666);
    auto r = load("ca = \"" + ca + "\"\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<ClientConfig>(r).ca, ca);
}

TEST_F(ClientConfigTest, DSL026_AMissingCaNamesClientConfAndThePath) {
    std::string e = error("ca = \"certs/jolt-test-ca.pem\"\n");
    EXPECT_TRUE(contains(e, conf() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "certs/jolt-test-ca.pem")) << e;
}

TEST_F(ClientConfigTest, DSL026_ACaWithoutAPemCertificateIsAnError) {
    write("certs/ca.pem", "not a certificate\n");
    std::string e = error("ca = \"certs/ca.pem\"\n");
    EXPECT_TRUE(contains(e, conf())) << e;
    EXPECT_TRUE(contains(e, "certs/ca.pem")) << e;
    EXPECT_TRUE(contains(e, "no PEM certificate")) << e;
    write("certs/empty.pem", "");
    e = error("ca = \"certs/empty.pem\"\n");
    EXPECT_TRUE(contains(e, "no PEM certificate")) << e;
}

TEST_F(ClientConfigTest, DSL026_AnyOtherStatementIsAnErrorNamingTheFileLineAndStatement) {
    std::string e = error("cache { url = \"https://c:1\" }\nexclude = [\"x\"]\n");
    EXPECT_TRUE(contains(e, conf() + ":2:")) << e;
    EXPECT_TRUE(contains(e, "exclude")) << e;
    // A workspace block, as in jolt.workspace, isn't client.conf's.
    e = error("workspace {\n  cache { url = \"https://c:1\" }\n}\n");
    EXPECT_TRUE(contains(e, conf() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "workspace")) << e;
    // cache and scheduler hold only url.
    e = error("scheduler {\n  url = \"https://s:1\"\n  priority = 3\n}\n");
    EXPECT_TRUE(contains(e, conf() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "url")) << e;
    e = error("cache main { url = \"https://c:1\" }\n");
    EXPECT_TRUE(contains(e, conf() + ":1:")) << e;
}

TEST_F(ClientConfigTest, DSL026_ASyntaxErrorNamesTheFileAndLine) {
    std::string e = error("cache { url = \"https://c:1\" }\nscheduler {\n");
    EXPECT_TRUE(contains(e, conf() + ":")) << e;
}

// ---- security (SEC-INV-001, SEC-001)

TEST_F(ClientConfigTest, DSL026_SEC_AnHttpUrlIsRefused) {
    for (const char* block : {"cache", "scheduler"}) {
        std::string e = error(std::string("\n") + block + " { url = \"http://10.200.0.100:9190\" }\n");
        EXPECT_TRUE(contains(e, conf() + ":2:")) << e;
        EXPECT_TRUE(contains(e, "https")) << e;
    }
    std::string e = error("cache { url = \"10.200.0.100:9190\" }\n");
    EXPECT_TRUE(contains(e, "https")) << e;
}

TEST_F(ClientConfigTest, DSL026_SEC_NoTokenIsAcceptedAndTheErrorDoesntShowIt) {
    const std::string token = "jolt_AbCdEfGhIjKlMnOpQrStUvWxYz0123456789-_abcdA";
    for (const std::string& text : {"token = \"" + token + "\"\n", std::string("token_file = \"/home/me/token\"\n"),
                                    "cache {\n  url   = \"https://c:1\"\n  token = \"" + token + "\"\n}\n"}) {
        std::string e = error(text);
        EXPECT_TRUE(contains(e, conf() + ":")) << e;
        EXPECT_FALSE(contains(e, token)) << e;
    }
}

TEST_F(ClientConfigTest, DSL026_S06_RunningIntervalIsADuration) {
    auto r = load("running_interval = 2 min\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<ClientConfig>(r).running_interval, std::chrono::seconds(120));
}

TEST_F(ClientConfigTest, DSL026_S07_RunningIntervalCanBeZero) {
    auto r = load("running_interval = 0 s\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<ClientConfig>(r).running_interval, std::chrono::seconds(0));
}

TEST_F(ClientConfigTest, DSL026_S08_ARunningIntervalThatIsntADurationIsAnError) {
    const std::string e = error("\n\nrunning_interval = 60\n");
    EXPECT_TRUE(contains(e, "client.conf")) << e;
    EXPECT_TRUE(contains(e, ":3:")) << e;
    EXPECT_TRUE(contains(e, "running_interval 60 isn't a duration")) << e;
}

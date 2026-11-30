// Tests of the user's client.conf (DSL-026): where it is, what it may hold,
// its ca path, and that it holds no token (SEC-001).
#include "engine/client_config.hpp"
#include "sec/testcert.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>

#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class ClientConfigTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-client-conf-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir / "jolt");
    }
    void TearDown() override { fs::remove_all(dir); }

    fs::path write(const std::string& rel, const std::string& text) {
        fs::path p = dir / "jolt" / rel;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
        return p;
    }
    fs::path conf() const { return dir / "jolt" / "client.conf"; }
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
    const char* old = std::getenv("XDG_CONFIG_HOME");
    std::string saved = old ? old : "";
    ::setenv("XDG_CONFIG_HOME", "/x/config", 1);
    EXPECT_EQ(DefaultClientConfig(), fs::path("/x/config/jolt/client.conf"));
    ::unsetenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    EXPECT_EQ(DefaultClientConfig(), fs::path(home ? home : ".") / ".config/jolt/client.conf");
    if (old) ::setenv("XDG_CONFIG_HOME", saved.c_str(), 1);
}

TEST_F(ClientConfigTest, DSL026_AMissingFileSetsNothing) {
    auto r = LoadClientConfig(dir / "jolt" / "none.conf");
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
    EXPECT_EQ(c.ca, dir / "jolt" / "certs" / "jolt-test-ca.pem");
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
    fs::path ca = dir / "elsewhere" / "ca.pem";
    fs::create_directories(ca.parent_path());
    std::ofstream(ca) << jolt::testing::certs::Ca1;
    auto r = load("ca = \"" + ca.string() + "\"\n");
    ASSERT_TRUE(std::holds_alternative<ClientConfig>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<ClientConfig>(r).ca, ca);
}

TEST_F(ClientConfigTest, DSL026_AMissingCaNamesClientConfAndThePath) {
    std::string e = error("ca = \"certs/jolt-test-ca.pem\"\n");
    EXPECT_TRUE(contains(e, conf().string() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "certs/jolt-test-ca.pem")) << e;
}

TEST_F(ClientConfigTest, DSL026_ACaWithoutAPemCertificateIsAnError) {
    write("certs/ca.pem", "not a certificate\n");
    std::string e = error("ca = \"certs/ca.pem\"\n");
    EXPECT_TRUE(contains(e, conf().string())) << e;
    EXPECT_TRUE(contains(e, "certs/ca.pem")) << e;
    EXPECT_TRUE(contains(e, "no PEM certificate")) << e;
    write("certs/empty.pem", "");
    e = error("ca = \"certs/empty.pem\"\n");
    EXPECT_TRUE(contains(e, "no PEM certificate")) << e;
}

TEST_F(ClientConfigTest, DSL026_AnyOtherStatementIsAnErrorNamingTheFileLineAndStatement) {
    std::string e = error("cache { url = \"https://c:1\" }\nexclude = [\"x\"]\n");
    EXPECT_TRUE(contains(e, conf().string() + ":2:")) << e;
    EXPECT_TRUE(contains(e, "exclude")) << e;
    // A workspace block, as in jolt.workspace, isn't client.conf's.
    e = error("workspace {\n  cache { url = \"https://c:1\" }\n}\n");
    EXPECT_TRUE(contains(e, conf().string() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "workspace")) << e;
    // cache and scheduler hold only url.
    e = error("scheduler {\n  url = \"https://s:1\"\n  priority = 3\n}\n");
    EXPECT_TRUE(contains(e, conf().string() + ":1:")) << e;
    EXPECT_TRUE(contains(e, "url")) << e;
    e = error("cache main { url = \"https://c:1\" }\n");
    EXPECT_TRUE(contains(e, conf().string() + ":1:")) << e;
}

TEST_F(ClientConfigTest, DSL026_ASyntaxErrorNamesTheFileAndLine) {
    std::string e = error("cache { url = \"https://c:1\" }\nscheduler {\n");
    EXPECT_TRUE(contains(e, conf().string() + ":")) << e;
}

// ---- security (SEC-INV-001, SEC-001)

TEST_F(ClientConfigTest, DSL026_SEC_AnHttpUrlIsRefused) {
    for (const char* block : {"cache", "scheduler"}) {
        std::string e = error(std::string("\n") + block + " { url = \"http://10.200.0.100:9190\" }\n");
        EXPECT_TRUE(contains(e, conf().string() + ":2:")) << e;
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
        EXPECT_TRUE(contains(e, conf().string() + ":")) << e;
        EXPECT_FALSE(contains(e, token)) << e;
    }
}

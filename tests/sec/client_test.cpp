// The client's side of SEC-001: the token of JOLT_TOKEN or the token file,
// jolt login, and the TLS configuration of a client.
#include "cli/main.hpp"
#include "files/paths.hpp"
#include "cli/token.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"
#include "files/acl_helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <sstream>

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using jolt::sec::LoadToken;
using jolt::sec::TokenError;
using jolt::sec::TokenSource;

namespace {

const std::string TokenA = "jolt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
const std::string TokenB = "jolt_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBA";

class SecClientTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-secclient-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)os::RemoveAll(dir);
        ASSERT_FALSE(os::MkdirAll(dir, 0777));
    }
    void TearDown() override { (void)os::RemoveAll(dir); }

    std::string tokenFile(const std::string& content, os::FileMode mode) {
        const std::string f = dir + "/config/jolt/token";
        EXPECT_FALSE(os::MkdirAll(filepath::Dir(f), 0777));
        EXPECT_FALSE(os::WriteFile(f, content + "\n", 0666));
        EXPECT_FALSE(os::Chmod(f, mode));
        return f;
    }
    static std::optional<std::string> token(const std::variant<std::optional<std::string>, TokenError>& r) {
        EXPECT_TRUE(std::holds_alternative<std::optional<std::string>>(r)) << std::get<TokenError>(r).message;
        return std::get<std::optional<std::string>>(r);
    }
};

}  // namespace

TEST_F(SecClientTest, SEC001_S07_JoltTokenWinsOverTheTokenFile) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    std::string f = tokenFile(TokenA, 0600);
    EXPECT_EQ(token(LoadToken(TokenSource{TokenB, f})), TokenB);
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenA);
    // JOLT_TOKEN wins even over a token file that would be refused.
    ASSERT_FALSE(os::Chmod(f, 0444));
    EXPECT_EQ(token(LoadToken(TokenSource{TokenB, f})), TokenB);
}

#if defined(_WIN32)
// SEC-001 rule 11 on Windows: a token file whose ACL grants BUILTIN\Users
// read access is refused, naming the group and saying to run icacls.
TEST_F(SecClientTest, SEC001_S08_OnWindowsATokenFileTheUsersGroupCanReadIsRefused) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    std::string f = tokenFile(TokenA, 0600);
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenA);
    ASSERT_TRUE(jolt::testing::GrantUsersRead(f));
    auto r = LoadToken(TokenSource{std::nullopt, f});
    ASSERT_TRUE(std::holds_alternative<TokenError>(r));
    const std::string& m = std::get<TokenError>(r).message;
    EXPECT_NE(m.find(f), std::string::npos) << m;
    EXPECT_NE(m.find("BUILTIN\\Users"), std::string::npos) << m;
    EXPECT_NE(m.find("icacls " + f + " /inheritance:r /grant:r "), std::string::npos) << m;
    EXPECT_EQ(m.find(TokenA), std::string::npos) << m;
}
#endif

TEST_F(SecClientTest, SEC001_S08_ATokenFileOthersCanReadIsRefused) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux's and macOS's mode bits; on Windows the ACL is checked (SEC001_S08_OnWindows...)";
#endif
    if (os::Geteuid() == 0) GTEST_SKIP() << "permissions don't bind root";
    for (os::FileMode extra : {0040, 0004, 0020, 0002}) {
        std::string f = tokenFile(TokenA, os::FileMode(0600) | extra);
        auto r = LoadToken(TokenSource{std::nullopt, f});
        ASSERT_TRUE(std::holds_alternative<TokenError>(r));
        const std::string& m = std::get<TokenError>(r).message;
        EXPECT_NE(m.find(f), std::string::npos) << m;
        EXPECT_NE(m.find("chmod 600"), std::string::npos) << m;
        EXPECT_EQ(m.find(TokenA), std::string::npos) << m;
    }
}

TEST_F(SecClientTest, SEC001_S10_NoJoltTokenAndNoTokenFileIsNoToken) {
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, dir + "/missing/token"})), std::nullopt);
}

TEST_F(SecClientTest, SEC001_TheTokenFileIsInXdgConfigHomeOrTheHomeDirectory) {
#if defined(_WIN32)
    // %APPDATA%\jolt\token, in Jolt's form (DSL-002 rule 10).
    auto [appdata, hasAppdata] = os::LookupEnv("APPDATA");
    ASSERT_TRUE(hasAppdata);
    EXPECT_EQ(jolt::sec::TokenFilePath(), filepath::FromOS(appdata.view()).str() + "/jolt/token");
    return;
#endif
    auto [saved, oldXdg] = os::LookupEnv("XDG_CONFIG_HOME");
    ASSERT_FALSE(os::Setenv("XDG_CONFIG_HOME", dir + "/xdg"));
    EXPECT_EQ(jolt::sec::TokenFilePath(), dir + "/xdg/jolt/token");
    (void)os::Unsetenv("XDG_CONFIG_HOME");
    auto [home, hasHome] = os::LookupEnv("HOME");
    EXPECT_EQ(jolt::sec::TokenFilePath(), filepath::Join(hasHome ? home.view() : ".", ".config", "jolt", "token").str());
    if (oldXdg) (void)os::Setenv("XDG_CONFIG_HOME", saved);
}

TEST_F(SecClientTest, SEC001_S09_JoltLoginStoresATokenWithoutExposingIt) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    const std::string f = dir + "/config/jolt/token";
    std::istringstream in(TokenA + "\n");
    gopp::bytes::Buffer out, err;
    jolt::cli::LoginOptions o;
    o.in = &in;
    o.file = f;
    EXPECT_EQ(jolt::cli::Login(o, out, err), 0) << err.String().str();
    auto [st, serr] = os::Stat(f);
    ASSERT_FALSE(serr);
    EXPECT_EQ(st->Mode().Perm(), os::FileMode(0600));
    auto [data, rerr] = os::ReadFile(f);
    ASSERT_FALSE(rerr);
    std::istringstream file{std::string(gopp::asStringView(data))};
    std::string line;
    std::getline(file, line);
    EXPECT_EQ(line, TokenA);
    // Its output never shows the token.
    EXPECT_EQ(out.String().str().find(TokenA), std::string::npos);
    EXPECT_EQ(err.String().str().find(TokenA), std::string::npos);
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenA);

    // Logging in again replaces it, still owner-only.
    std::istringstream in2(TokenB + "\n");
    o.in = &in2;
    EXPECT_EQ(jolt::cli::Login(o, out, err), 0);
    auto [st2, serr2] = os::Stat(f);
    ASSERT_FALSE(serr2);
    EXPECT_EQ(st2->Mode().Perm(), os::FileMode(0600));
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenB);

    // No token: an error, and the file is unchanged.
    std::istringstream empty("");
    o.in = &empty;
    gopp::bytes::Buffer err2;
    EXPECT_EQ(jolt::cli::Login(o, out, err2), 1);
    EXPECT_NE(err2.String().str().find("no token"), std::string::npos);
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenB);
}

TEST_F(SecClientTest, SEC001_S09_JoltLoginTakesNoArgument) {
    gopp::bytes::Buffer out, err;
    EXPECT_NE(jolt::cli::Main({"login", TokenA}, dir, out, err), 0);
}

TEST_F(SecClientTest, SEC001_S03_AClientTrustsTheWorkspacesCaBesidesTheOsRoots) {
    auto cfg = jolt::sec::ClientTLS(jolt::testing::certs::Ca1);
    ASSERT_TRUE(std::holds_alternative<gopp::tls::Config>(cfg));
    const auto& c = std::get<gopp::tls::Config>(cfg);
    ASSERT_TRUE(c.RootCAs);
    std::string all;
    for (const auto& p : c.RootCAs->Pems()) all += std::string(p.view());
    EXPECT_NE(all.find(std::string(jolt::testing::certs::Ca1).substr(30, 40)), std::string::npos);
    // The OS's roots too, when the machine has any.
    if (!jolt::sec::SystemRootsPEM().empty()) {
        EXPECT_GT(c.RootCAs->Pems().size(), 1u);
    }
    // Without a ca, the OS's roots only.
    auto plain = jolt::sec::ClientTLS("");
    ASSERT_TRUE(std::holds_alternative<gopp::tls::Config>(plain));
    EXPECT_FALSE(std::get<gopp::tls::Config>(plain).RootCAs);
    // A ca file without a certificate is an error.
    EXPECT_TRUE(std::holds_alternative<std::string>(jolt::sec::ClientTLS("not a certificate")));
}

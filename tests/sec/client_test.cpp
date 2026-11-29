// The client's side of SEC-001: the token of JOLT_TOKEN or the token file,
// jolt login, and the TLS configuration of a client.
#include "cli/main.hpp"
#include "cli/token.hpp"
#include "sec/client.hpp"
#include "sec/testcert.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;
using jolt::sec::LoadToken;
using jolt::sec::TokenError;
using jolt::sec::TokenSource;

namespace {

const std::string TokenA = "jolt_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
const std::string TokenB = "jolt_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBA";

class SecClientTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() /
              ("jolt-secclient-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    fs::path tokenFile(const std::string& content, fs::perms mode) {
        fs::path f = dir / "config" / "jolt" / "token";
        fs::create_directories(f.parent_path());
        std::ofstream(f) << content << "\n";
        fs::permissions(f, mode, fs::perm_options::replace);
        return f;
    }
    static std::optional<std::string> token(const std::variant<std::optional<std::string>, TokenError>& r) {
        EXPECT_TRUE(std::holds_alternative<std::optional<std::string>>(r)) << std::get<TokenError>(r).message;
        return std::get<std::optional<std::string>>(r);
    }
};

}  // namespace

TEST_F(SecClientTest, SEC001_S07_JoltTokenWinsOverTheTokenFile) {
    fs::path f = tokenFile(TokenA, fs::perms::owner_read | fs::perms::owner_write);
    EXPECT_EQ(token(LoadToken(TokenSource{TokenB, f})), TokenB);
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, f})), TokenA);
    // JOLT_TOKEN wins even over a token file that would be refused.
    fs::permissions(f, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read, fs::perm_options::replace);
    EXPECT_EQ(token(LoadToken(TokenSource{TokenB, f})), TokenB);
}

TEST_F(SecClientTest, SEC001_S08_ATokenFileOthersCanReadIsRefused) {
    if (::geteuid() == 0) GTEST_SKIP() << "permissions don't bind root";
    for (auto extra : {fs::perms::group_read, fs::perms::others_read, fs::perms::group_write, fs::perms::others_write}) {
        fs::path f = tokenFile(TokenA, fs::perms::owner_read | fs::perms::owner_write | extra);
        auto r = LoadToken(TokenSource{std::nullopt, f});
        ASSERT_TRUE(std::holds_alternative<TokenError>(r));
        const std::string& m = std::get<TokenError>(r).message;
        EXPECT_NE(m.find(f.string()), std::string::npos) << m;
        EXPECT_NE(m.find("chmod 600"), std::string::npos) << m;
        EXPECT_EQ(m.find(TokenA), std::string::npos) << m;
    }
}

TEST_F(SecClientTest, SEC001_S10_NoJoltTokenAndNoTokenFileIsNoToken) {
    EXPECT_EQ(token(LoadToken(TokenSource{std::nullopt, dir / "missing" / "token"})), std::nullopt);
}

TEST_F(SecClientTest, SEC001_TheTokenFileIsInXdgConfigHomeOrTheHomeDirectory) {
    const char* oldXdg = std::getenv("XDG_CONFIG_HOME");
    std::string saved = oldXdg ? oldXdg : "";
    ::setenv("XDG_CONFIG_HOME", (dir / "xdg").c_str(), 1);
    EXPECT_EQ(jolt::sec::TokenFilePath(), dir / "xdg" / "jolt" / "token");
    ::unsetenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    EXPECT_EQ(jolt::sec::TokenFilePath(), fs::path(home ? home : ".") / ".config" / "jolt" / "token");
    if (oldXdg) ::setenv("XDG_CONFIG_HOME", saved.c_str(), 1);
}

TEST_F(SecClientTest, SEC001_S09_JoltLoginStoresATokenWithoutExposingIt) {
    fs::path f = dir / "config" / "jolt" / "token";
    std::istringstream in(TokenA + "\n");
    gopp::bytes::Buffer out, err;
    jolt::cli::LoginOptions o;
    o.in = &in;
    o.file = f;
    EXPECT_EQ(jolt::cli::Login(o, out, err), 0) << err.String().str();
    struct stat st{};
    ASSERT_EQ(::stat(f.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    std::ifstream file(f);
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
    ASSERT_EQ(::stat(f.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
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

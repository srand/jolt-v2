// Unit tests of the primitives docker.pull and docker.push (DOCKER-002,
// DOCKER-003): references, digests and platforms, the checks of their
// fields, and the credentials of a Docker config file.
#include "docker/docker.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace jolt;
namespace fs = std::filesystem;

namespace {

cxx::FieldValues pullFields(const std::string& image, const std::string& digest, const std::string& name = "", const std::string& platform = "") {
    cxx::FieldValues f;
    f["image"] = dsl::Value::String(image);
    f["digest"] = dsl::Value::String(digest);
    if (!name.empty()) f["name"] = dsl::Value::String(name);
    if (!platform.empty()) f["platform"] = dsl::Value::String(platform);
    return f;
}

const std::string digest = "sha256:" + std::string(64, 'a');

class ConfigFileTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-docker-config-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }
    fs::path config(const std::string& text) {
        std::ofstream(dir / "config.json") << text;
        return dir / "config.json";
    }
};

}  // namespace

TEST(DOCKER002, ReferencesNeedARegistry) {
    auto r = docker::ParseReference("docker.io/library/busybox");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->registry, "docker.io");
    EXPECT_EQ(r->repository, "library/busybox");
    EXPECT_EQ(r->tag, "");
    r = docker::ParseReference("localhost:5000/team/app:1.0");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->registry, "localhost:5000");
    EXPECT_EQ(r->repository, "team/app");
    EXPECT_EQ(r->tag, "1.0");
    EXPECT_EQ(r->String(), "localhost:5000/team/app:1.0");
    r = docker::ParseReference("ghcr.io/o/app@" + digest);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->digest, digest);
    for (const char* bad : {"busybox", "busybox:1.36", "library/busybox", "docker.io/", "docker.io/Upper", "docker.io/a//b", "docker.io/a:", "docker.io/a@latest"}) {
        EXPECT_FALSE(docker::ParseReference(bad)) << bad;
    }
}

TEST(DOCKER002, DigestsAndPlatforms) {
    EXPECT_TRUE(docker::IsDigest(digest));
    for (std::string bad : {std::string("latest"), "sha256:" + std::string(63, 'a'), "sha256:" + std::string(64, 'A'), "sha512:" + std::string(64, 'a')}) {
        EXPECT_FALSE(docker::IsDigest(bad)) << bad;
    }
    for (const char* good : {"linux/amd64", "linux/arm64/v8", "windows/amd64"}) EXPECT_TRUE(docker::IsPlatform(good)) << good;
    for (const char* bad : {"linux", "linux/", "/amd64", "linux/arm64/v8/x", "linux amd64"}) EXPECT_FALSE(docker::IsPlatform(bad)) << bad;
}

TEST(DOCKER002, S05_CheckNamesTheTaskTheParamAndTheValue) {
    auto names = [](const std::string& f) { return "docker." + f; };
    auto j = docker::CheckPull(pullFields("docker.io/library/busybox", "latest"), "busybox", "linux/amd64", names);
    auto* e = std::get_if<docker::FieldError>(&j);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "digest");
    for (const char* s : {"\"busybox\"", "docker.digest", "\"latest\""}) EXPECT_NE(e->message.find(s), std::string::npos) << e->message;
    j = docker::CheckPull(pullFields("busybox", digest), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<docker::FieldError>(&j));
    EXPECT_EQ(std::get<docker::FieldError>(j).field, "image");
    j = docker::CheckPull(pullFields("docker.io/library/busybox:1.36", digest), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<docker::FieldError>(&j));
    j = docker::CheckPull(pullFields("docker.io/library/busybox", digest, "", "linux"), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<docker::FieldError>(&j));
    EXPECT_EQ(std::get<docker::FieldError>(j).field, "platform");
}

TEST(DOCKER002, NameAndPlatformDefaultToTheImageAndTheConfiguration) {
    auto j = docker::CheckPull(pullFields("docker.io/library/busybox", digest), "busybox", "linux/arm64");
    ASSERT_TRUE(std::get_if<docker::PullJob>(&j));
    EXPECT_EQ(std::get<docker::PullJob>(j).name, "docker.io/library/busybox");
    EXPECT_EQ(std::get<docker::PullJob>(j).platform, "linux/arm64");
}

TEST(DOCKER002, TheFingerprintCoversImageDigestAndPlatformButNotName) {
    auto a = std::get<docker::PullJob>(docker::CheckPull(pullFields("docker.io/library/busybox", digest, "busybox:1.36"), "t", "linux/amd64"));
    auto b = std::get<docker::PullJob>(docker::CheckPull(pullFields("docker.io/library/busybox", digest, "other:1"), "t", "linux/amd64"));
    auto c = std::get<docker::PullJob>(docker::CheckPull(pullFields("docker.io/library/busybox", digest, "busybox:1.36"), "t", "linux/arm64"));
    EXPECT_EQ(docker::PullInfluences(a), docker::PullInfluences(b));
    EXPECT_NE(docker::PullInfluences(a), docker::PullInfluences(c));
    EXPECT_EQ(docker::PullOutputs("busybox"), (std::vector<std::string>{"busybox.oci.tar", "busybox.digest"}));
}

TEST(DOCKER003, RefsMustBeReferencesWithATag) {
    cxx::FieldValues f;
    f["archive"] = dsl::Value::Generated("job", "app.oci.tar");
    f["refs"] = dsl::Value::List({dsl::Value::String("registry.example/app:1.0")});
    auto j = docker::CheckPush(f, "app.push");
    ASSERT_TRUE(std::get_if<docker::PushJob>(&j));
    EXPECT_EQ(std::get<docker::PushJob>(j).refs.at(0).tag, "1.0");
    for (const char* bad : {"registry.example/app", "app:1.0", "registry.example/app@sha256:" "0000"}) {
        f["refs"] = dsl::Value::List({dsl::Value::String(bad)});
        auto k = docker::CheckPush(f, "app.push", [](const std::string& n) { return "docker." + n; });
        auto* e = std::get_if<docker::FieldError>(&k);
        ASSERT_TRUE(e) << bad;
        EXPECT_NE(e->message.find("docker.refs"), std::string::npos) << e->message;
        EXPECT_NE(e->message.find(bad), std::string::npos) << e->message;
    }
    EXPECT_TRUE(docker::NeverCached("docker.push"));
    EXPECT_FALSE(docker::NeverCached("docker.pull"));
}

TEST_F(ConfigFileTest, DOCKER003_AnAuthEntryGivesUserAndPassword) {
    // jolt:s3cret, base64.
    auto c = docker::CredentialsFor("registry.example", config(R"({"auths":{"registry.example":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    auto* got = std::get_if<std::optional<docker::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->username, "jolt");
    EXPECT_EQ((*got)->password, "s3cret");
}

TEST_F(ConfigFileTest, DOCKER003_AnIdentityTokenIsUsed) {
    auto c = docker::CredentialsFor("registry.example", config(R"({"auths":{"https://registry.example/v1/":{"identitytoken":"refresh-me"}}})"));
    auto* got = std::get_if<std::optional<docker::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->identitytoken, "refresh-me");
}

TEST_F(ConfigFileTest, DOCKER003_DockerHubsEntryIsDockerIos) {
    auto c = docker::CredentialsFor("docker.io", config(R"({"auths":{"https://index.docker.io/v1/":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    auto* got = std::get_if<std::optional<docker::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->username, "jolt");
}

TEST_F(ConfigFileTest, DOCKER003_CredentialHelpersArentRun) {
    // Only credsStore and credHelpers: no credentials, so requests are anonymous.
    auto c = docker::CredentialsFor("registry.example",
                                    config(R"({"credsStore":"desktop","credHelpers":{"registry.example":"ecr-login"},"auths":{"registry.example":{}}})"));
    auto* got = std::get_if<std::optional<docker::Credentials>>(&c);
    ASSERT_TRUE(got);
    EXPECT_FALSE(*got);
}

TEST_F(ConfigFileTest, DOCKER003_NoFileOrNoEntryIsAnonymous) {
    auto c = docker::CredentialsFor("registry.example", dir / "missing.json");
    ASSERT_TRUE(std::get_if<std::optional<docker::Credentials>>(&c));
    EXPECT_FALSE(std::get<std::optional<docker::Credentials>>(c));
    c = docker::CredentialsFor("other.example", config(R"({"auths":{"registry.example":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    EXPECT_FALSE(std::get<std::optional<docker::Credentials>>(c));
}

TEST_F(ConfigFileTest, DOCKER003_AMalformedEntryIsAnErrorWithoutTheSecret) {
    // "nocolon" in base64: no user:password.
    auto c = docker::CredentialsFor("registry.example", config(R"({"auths":{"registry.example":{"auth":"bm9jb2xvbg=="}}})"));
    auto* e = std::get_if<std::string>(&c);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->find("bm9jb2xvbg=="), std::string::npos) << *e;
    EXPECT_EQ(e->find("nocolon"), std::string::npos) << *e;
    c = docker::CredentialsFor("registry.example", config("not json"));
    EXPECT_TRUE(std::get_if<std::string>(&c));
}

TEST(DOCKER003, TheConfigFileIsDockerConfigsElseHomes) {
    const char* saved = std::getenv("DOCKER_CONFIG");
    std::string keep = saved ? saved : "";
    ::setenv("DOCKER_CONFIG", "/some/dir", 1);
    EXPECT_EQ(docker::ConfigFile(), fs::path("/some/dir/config.json"));
    ::unsetenv("DOCKER_CONFIG");
    const char* home = std::getenv("HOME");
    EXPECT_EQ(docker::ConfigFile(), fs::path(home ? home : "") / ".docker" / "config.json");
    if (saved) ::setenv("DOCKER_CONFIG", keep.c_str(), 1);
}

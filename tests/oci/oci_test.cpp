// Unit tests of the primitives oci.pull and oci.push (DOCKER-002,
// DOCKER-003): references, digests and platforms, the checks of their
// fields, and the credentials of a Docker config file.
#include "oci/build.hpp"
#include "oci/oci.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

using namespace jolt;
namespace filepath = gopp::filepath;
namespace gos = gopp::os;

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
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(gos::TempDir(), "jolt-docker-config-" + std::to_string(gos::Getpid()) + "-" +
                                                 ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)gos::MkdirAll(dir, 0777);
    }
    void TearDown() override { (void)gos::RemoveAll(dir); }
    std::string config(const std::string& text) {
        (void)gos::WriteFile(filepath::Join(dir, "config.json"), text, 0666);
        return filepath::Join(dir, "config.json").str();
    }
};

}  // namespace

TEST(DOCKER002, ReferencesNeedARegistry) {
    auto r = oci::ParseReference("docker.io/library/busybox");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->registry, "docker.io");
    EXPECT_EQ(r->repository, "library/busybox");
    EXPECT_EQ(r->tag, "");
    r = oci::ParseReference("localhost:5000/team/app:1.0");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->registry, "localhost:5000");
    EXPECT_EQ(r->repository, "team/app");
    EXPECT_EQ(r->tag, "1.0");
    EXPECT_EQ(r->String(), "localhost:5000/team/app:1.0");
    r = oci::ParseReference("ghcr.io/o/app@" + digest);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->digest, digest);
    for (const char* bad : {"busybox", "busybox:1.36", "library/busybox", "docker.io/", "docker.io/Upper", "docker.io/a//b", "docker.io/a:", "docker.io/a@latest"}) {
        EXPECT_FALSE(oci::ParseReference(bad)) << bad;
    }
}

TEST(DOCKER002, DigestsAndPlatforms) {
    EXPECT_TRUE(oci::IsDigest(digest));
    for (std::string bad : {std::string("latest"), "sha256:" + std::string(63, 'a'), "sha256:" + std::string(64, 'A'), "sha512:" + std::string(64, 'a')}) {
        EXPECT_FALSE(oci::IsDigest(bad)) << bad;
    }
    for (const char* good : {"linux/amd64", "linux/arm64/v8", "windows/amd64"}) EXPECT_TRUE(oci::IsPlatform(good)) << good;
    for (const char* bad : {"linux", "linux/", "/amd64", "linux/arm64/v8/x", "linux amd64"}) EXPECT_FALSE(oci::IsPlatform(bad)) << bad;
}

TEST(DOCKER002, S05_CheckNamesTheTaskTheParamAndTheValue) {
    auto names = [](const std::string& f) { return "oci." + f; };
    auto j = oci::CheckPull(pullFields("docker.io/library/busybox", "latest"), "busybox", "linux/amd64", names);
    auto* e = std::get_if<oci::FieldError>(&j);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "digest");
    for (const char* s : {"\"busybox\"", "oci.digest", "\"latest\""}) EXPECT_NE(e->message.find(s), std::string::npos) << e->message;
    j = oci::CheckPull(pullFields("busybox", digest), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    EXPECT_EQ(std::get<oci::FieldError>(j).field, "image");
    j = oci::CheckPull(pullFields("docker.io/library/busybox:1.36", digest), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    j = oci::CheckPull(pullFields("docker.io/library/busybox", digest, "", "linux"), "busybox", "linux/amd64", names);
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    EXPECT_EQ(std::get<oci::FieldError>(j).field, "platform");
}

TEST(DOCKER002, NameAndPlatformDefaultToTheImageAndTheConfiguration) {
    auto j = oci::CheckPull(pullFields("docker.io/library/busybox", digest), "busybox", "linux/arm64");
    ASSERT_TRUE(std::get_if<oci::PullJob>(&j));
    EXPECT_EQ(std::get<oci::PullJob>(j).name, "docker.io/library/busybox");
    EXPECT_EQ(std::get<oci::PullJob>(j).platform, "linux/arm64");
}

TEST(DOCKER002, TheFingerprintCoversImageDigestAndPlatformButNotName) {
    auto a = std::get<oci::PullJob>(oci::CheckPull(pullFields("docker.io/library/busybox", digest, "busybox:1.36"), "t", "linux/amd64"));
    auto b = std::get<oci::PullJob>(oci::CheckPull(pullFields("docker.io/library/busybox", digest, "other:1"), "t", "linux/amd64"));
    auto c = std::get<oci::PullJob>(oci::CheckPull(pullFields("docker.io/library/busybox", digest, "busybox:1.36"), "t", "linux/arm64"));
    EXPECT_EQ(oci::PullInfluences(a), oci::PullInfluences(b));
    EXPECT_NE(oci::PullInfluences(a), oci::PullInfluences(c));
    EXPECT_EQ(oci::PullOutputs("busybox"), (std::vector<std::string>{"busybox.oci.tar", "busybox.digest"}));
}

TEST(DOCKER003, RefsMustBeReferencesWithATag) {
    cxx::FieldValues f;
    f["archive"] = dsl::Value::Generated("job", "app.oci.tar");
    f["refs"] = dsl::Value::List({dsl::Value::String("registry.example/app:1.0")});
    auto j = oci::CheckPush(f, "app.push");
    ASSERT_TRUE(std::get_if<oci::PushJob>(&j));
    EXPECT_EQ(std::get<oci::PushJob>(j).refs.at(0).tag, "1.0");
    for (const char* bad : {"registry.example/app", "app:1.0", "registry.example/app@sha256:" "0000"}) {
        f["refs"] = dsl::Value::List({dsl::Value::String(bad)});
        auto k = oci::CheckPush(f, "app.push", [](const std::string& n) { return "oci." + n; });
        auto* e = std::get_if<oci::FieldError>(&k);
        ASSERT_TRUE(e) << bad;
        EXPECT_NE(e->message.find("oci.refs"), std::string::npos) << e->message;
        EXPECT_NE(e->message.find(bad), std::string::npos) << e->message;
    }
    EXPECT_TRUE(oci::NeverCached("oci.push"));
    EXPECT_FALSE(oci::NeverCached("oci.pull"));
}

TEST_F(ConfigFileTest, DOCKER003_AnAuthEntryGivesUserAndPassword) {
    // jolt:s3cret, base64.
    auto c = oci::CredentialsFor("registry.example", config(R"({"auths":{"registry.example":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    auto* got = std::get_if<std::optional<oci::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->username, "jolt");
    EXPECT_EQ((*got)->password, "s3cret");
}

TEST_F(ConfigFileTest, DOCKER003_AnIdentityTokenIsUsed) {
    auto c = oci::CredentialsFor("registry.example", config(R"({"auths":{"https://registry.example/v1/":{"identitytoken":"refresh-me"}}})"));
    auto* got = std::get_if<std::optional<oci::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->identitytoken, "refresh-me");
}

TEST_F(ConfigFileTest, DOCKER003_DockerHubsEntryIsDockerIos) {
    auto c = oci::CredentialsFor("docker.io", config(R"({"auths":{"https://index.docker.io/v1/":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    auto* got = std::get_if<std::optional<oci::Credentials>>(&c);
    ASSERT_TRUE(got && *got);
    EXPECT_EQ((*got)->username, "jolt");
}

TEST_F(ConfigFileTest, DOCKER003_CredentialHelpersArentRun) {
    // Only credsStore and credHelpers: no credentials, so requests are anonymous.
    auto c = oci::CredentialsFor("registry.example",
                                    config(R"({"credsStore":"desktop","credHelpers":{"registry.example":"ecr-login"},"auths":{"registry.example":{}}})"));
    auto* got = std::get_if<std::optional<oci::Credentials>>(&c);
    ASSERT_TRUE(got);
    EXPECT_FALSE(*got);
}

TEST_F(ConfigFileTest, DOCKER003_NoFileOrNoEntryIsAnonymous) {
    auto c = oci::CredentialsFor("registry.example", filepath::Join(dir, "missing.json").str());
    ASSERT_TRUE(std::get_if<std::optional<oci::Credentials>>(&c));
    EXPECT_FALSE(std::get<std::optional<oci::Credentials>>(c));
    c = oci::CredentialsFor("other.example", config(R"({"auths":{"registry.example":{"auth":"am9sdDpzM2NyZXQ="}}})"));
    EXPECT_FALSE(std::get<std::optional<oci::Credentials>>(c));
}

TEST_F(ConfigFileTest, DOCKER003_AMalformedEntryIsAnErrorWithoutTheSecret) {
    // "nocolon" in base64: no user:password.
    auto c = oci::CredentialsFor("registry.example", config(R"({"auths":{"registry.example":{"auth":"bm9jb2xvbg=="}}})"));
    auto* e = std::get_if<std::string>(&c);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->find("bm9jb2xvbg=="), std::string::npos) << *e;
    EXPECT_EQ(e->find("nocolon"), std::string::npos) << *e;
    c = oci::CredentialsFor("registry.example", config("not json"));
    EXPECT_TRUE(std::get_if<std::string>(&c));
}

TEST(DOCKER003, TheConfigFileIsDockerConfigsElseHomes) {
    auto [keep, saved] = gos::LookupEnv("DOCKER_CONFIG");
    (void)gos::Setenv("DOCKER_CONFIG", "/some/dir");
    EXPECT_EQ(oci::ConfigFile(), std::string("/some/dir/config.json"));
    (void)gos::Unsetenv("DOCKER_CONFIG");
    EXPECT_EQ(oci::ConfigFile(), filepath::Join(gos::Getenv("HOME"), ".docker", "config.json").str());
    if (saved) (void)gos::Setenv("DOCKER_CONFIG", keep);
}

// ---- DOCKER-001: planning a Dockerfile

namespace {

oci::BuildJob buildJob(std::map<std::string, std::string> args = {}, std::string target = "") {
    oci::BuildJob j;
    j.buildargs = std::move(args);
    j.target = std::move(target);
    j.platform = "linux/amd64";
    j.tags = {"app"};
    j.compression = "none";
    return j;
}

}  // namespace

TEST(DOCKER001, S13_RunNetworkHostIsAnErrorNamingItsLine) {
    auto p = oci::PlanBuild("FROM busybox:1.36\n# a comment\nRUN --network=host wget -O /x https://files.example/x\n", buildJob(), {"busybox:1.36"});
    auto* e = std::get_if<oci::DockerfileError>(&p);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->line, 3);
    EXPECT_NE(e->message.find("--network=host"), std::string::npos) << e->message;
}

TEST(DOCKER001, RunInAStageThatIsntBuiltIsNoError) {
    auto p = oci::PlanBuild("FROM busybox:1.36 AS tools\nRUN make\nFROM scratch\nCOPY a /a\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    EXPECT_EQ(std::get<oci::Plan>(p).built, (std::vector<std::size_t>{1}));
    EXPECT_TRUE(std::get<oci::Plan>(p).runs.empty());
}

// DOCKER-004: each RUN of a built stage is a step of the plan, with what it
// reads; its flags are parsed.
TEST(DOCKER004, S01_EachRunIsAStepOfThePlan) {
    auto p = oci::PlanBuild("FROM busybox:1.36\nRUN useradd -m builder\nCOPY hello.sh /usr/local/bin/hello\nRUN chmod 755 /usr/local/bin/hello\n", buildJob(),
                            {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    const oci::Plan& plan = std::get<oci::Plan>(p);
    ASSERT_EQ(plan.runs.size(), 2u);
    EXPECT_EQ(plan.runs[0].line, 2);
    EXPECT_EQ(plan.runs[0].index, 0u);
    EXPECT_EQ(plan.runs[1].line, 4);
    EXPECT_EQ(plan.runs[0].images, (std::vector<std::string>{"busybox:1.36"}));
    EXPECT_EQ(oci::RunOutput(plan, plan.runs[1]), "run-0-line4.layer.tar");
    // The first step reads no file of the context; the second reads the
    // COPY's.
    std::vector<std::string> listing = {"hello.sh", "other"};
    auto first = oci::ContextFiles(plan, listing, 0, 0);
    ASSERT_TRUE(std::get_if<std::vector<std::string>>(&first));
    EXPECT_TRUE(std::get<std::vector<std::string>>(first).empty());
    auto second = oci::ContextFiles(plan, listing, 0, 2);
    EXPECT_EQ(std::get<std::vector<std::string>>(second), (std::vector<std::string>{"hello.sh"}));
}

TEST(DOCKER004, ParseRunFlagsAndMounts) {
    auto r = oci::ParseRun("--network=none --mount=type=cache,target=/var/cache/apt,sharing=locked apt-get update", {});
    ASSERT_TRUE(std::get_if<oci::RunStep>(&r)) << std::get<std::string>(r);
    const auto& s = std::get<oci::RunStep>(r);
    EXPECT_EQ(s.network, "none");
    ASSERT_EQ(s.mounts.size(), 1u);
    EXPECT_EQ(s.mounts[0].type, "cache");
    EXPECT_EQ(s.mounts[0].id, "/var/cache/apt");
    EXPECT_EQ(s.mounts[0].sharing, "locked");
    EXPECT_FALSE(s.exec);
    EXPECT_EQ(s.script, "apt-get update");
    auto x = oci::ParseRun("[\"/bin/arch\", \"-x\"]", {});
    ASSERT_TRUE(std::get_if<oci::RunStep>(&x));
    EXPECT_TRUE(std::get<oci::RunStep>(x).exec);
    EXPECT_EQ(std::get<oci::RunStep>(x).argv, (std::vector<std::string>{"/bin/arch", "-x"}));
    auto secret = oci::ParseRun("--mount=type=secret,id=npmrc cat /run/secrets/npmrc", {});
    ASSERT_TRUE(std::get_if<oci::RunStep>(&secret));
    EXPECT_EQ(std::get<oci::RunStep>(secret).mounts[0].target, "/run/secrets/npmrc");
}

TEST(DOCKER004, S08_AnSshMountIsAnError) {
    auto r = oci::ParseRun("--mount=type=ssh git clone git@example.org:x.git", {});
    ASSERT_TRUE(std::get_if<std::string>(&r));
    EXPECT_NE(std::get<std::string>(r).find("ssh"), std::string::npos) << std::get<std::string>(r);
    auto u = oci::ParseRun("--mount=type=bind,target=/x,colour=red true", {});
    ASSERT_TRUE(std::get_if<std::string>(&u));
    EXPECT_NE(std::get<std::string>(u).find("colour"), std::string::npos) << std::get<std::string>(u);
}

TEST(DOCKER001, S05_AFromNothingProvidesNamesItsLine) {
    auto p = oci::PlanBuild("ARG BASE=alpine:3.20\nFROM ${BASE}\n", buildJob(), {"busybox:1.36"});
    auto* e = std::get_if<oci::DockerfileError>(&p);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->line, 2);
    EXPECT_NE(e->message.find("alpine:3.20"), std::string::npos) << e->message;
    // A build argument overrides the default.
    p = oci::PlanBuild("ARG BASE=alpine:3.20\nFROM ${BASE}\n", buildJob({{"BASE", "busybox:1.36"}}), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p));
    EXPECT_EQ(std::get<oci::Plan>(p).images, (std::vector<std::string>{"busybox:1.36"}));
}

TEST(DOCKER001, S14_StagesAndWhatEachReads) {
    auto p = oci::PlanBuild("FROM busybox:1.36 AS docs\nCOPY docs/ /docs/\nFROM busybox:1.36 AS assets\nCOPY assets /assets\n"
                            "FROM scratch\nCOPY --from=docs /docs /d\nCOPY --from=1 /assets /a\n",
                            buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p));
    const auto& plan = std::get<oci::Plan>(p);
    EXPECT_EQ(plan.built, (std::vector<std::size_t>{0, 1, 2}));
    EXPECT_EQ(plan.target, 2u);
    EXPECT_EQ(plan.stage_deps.at(2), (std::vector<std::size_t>{0, 1}));
    EXPECT_TRUE(plan.stage_deps.at(0).empty());
    EXPECT_EQ(oci::StageLabel(plan, 0), "docs");
    EXPECT_EQ(oci::StageLabel(plan, 2), "2");
    // Each stage reads only its own files of the context.
    std::vector<std::string> listing = {"assets/logo.svg", "docs/a.html", "docs/b/c.html", "other.txt"};
    EXPECT_EQ(std::get<std::vector<std::string>>(oci::ContextFiles(plan, listing, 0)), (std::vector<std::string>{"docs/a.html", "docs/b/c.html"}));
    EXPECT_EQ(std::get<std::vector<std::string>>(oci::ContextFiles(plan, listing, 1)), (std::vector<std::string>{"assets/logo.svg"}));
    EXPECT_TRUE(std::get<std::vector<std::string>>(oci::ContextFiles(plan, listing, 2)).empty());
}

TEST(DOCKER001, SourcesMatchFilesDirectoriesAndWildcards) {
    auto p = oci::PlanBuild("FROM scratch\nCOPY *.txt dir \"with space.md\" /x/\n", buildJob(), {});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p));
    std::vector<std::string> listing = {"a.txt", "b.md", "dir/x", "dir/y/z", "with space.md"};
    EXPECT_EQ(std::get<std::vector<std::string>>(oci::ContextFiles(std::get<oci::Plan>(p), listing)),
              (std::vector<std::string>{"a.txt", "dir/x", "dir/y/z", "with space.md"}));
    p = oci::PlanBuild("FROM scratch\nCOPY missing /x\n", buildJob(), {});
    auto files = oci::ContextFiles(std::get<oci::Plan>(p), listing);
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&files));
    EXPECT_EQ(std::get<oci::DockerfileError>(files).line, 2);
}

TEST(DOCKER001, UnsupportedFlagsAndChownByNameAreErrors) {
    for (const char* text : {"FROM scratch\nCOPY --link a /a\n", "FROM scratch\nCOPY --chown=app:app a /a\n", "FROM scratch\nADD https://x/y /y\n",
                             "FROM scratch\nSHELL [\"/bin/bash\"]\n", "FROM --platform=linux/arm64 scratch\n", "COPY a /a\nFROM scratch\n"}) {
        auto p = oci::PlanBuild(text, buildJob(), {});
        auto* e = std::get_if<oci::DockerfileError>(&p);
        ASSERT_TRUE(e) << text;
        EXPECT_GT(e->line, 0) << text;
    }
    auto p = oci::PlanBuild("FROM scratch\nCOPY a /a\n", buildJob({}, "nope"), {});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
}

TEST(DOCKER001, TheDefaultTagIsTheTaskAndBadTagsAreErrors) {
    cxx::FieldValues f;
    f["context"] = dsl::Value::Path("app");
    auto j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", false, {});
    ASSERT_TRUE(std::get_if<oci::BuildJob>(&j));
    EXPECT_EQ(std::get<oci::BuildJob>(j).tags, (std::vector<std::string>{"app.image"}));
    EXPECT_EQ(std::get<oci::BuildJob>(j).source, "app/Dockerfile");
    j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", true, {});
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    f["tags"] = dsl::Value::List({dsl::Value::String("Bad Tag")});
    j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", true, {});
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    f["tags"] = dsl::Value::List({dsl::Value::String("app-base:1")});
    j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", true, {});
    ASSERT_TRUE(std::get_if<oci::BuildJob>(&j));
}

// S18: each compression names the archive after it.
TEST(DOCKER001, S18_TheArchiveIsNamedAfterItsCompression) {
    for (std::string c : {"none", "gz", "bz2", "xz", "zst", "lz4"}) {
        cxx::FieldValues f;
        f["context"] = dsl::Value::Path("app");
        f["compression"] = dsl::Value::String(c);
        auto j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", false, {});
        ASSERT_TRUE(std::get_if<oci::BuildJob>(&j)) << c;
        auto outputs = oci::BuildOutputs("app.image", std::get<oci::BuildJob>(j), oci::Plan{});
        ASSERT_FALSE(outputs.empty());
        EXPECT_EQ(outputs[0], c == "none" ? "app.image.oci.tar" : "app.image.oci.tar." + c);
    }
}

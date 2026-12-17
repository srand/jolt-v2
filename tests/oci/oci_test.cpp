// Unit tests of the primitives oci.pull and oci.push (DOCKER-002,
// DOCKER-003): references, digests and platforms, the checks of their
// fields, and the credentials of a Docker config file.
#include "oci/build.hpp"
#include "files/paths.hpp"
#include "oci/layout.hpp"
#include "oci/oci.hpp"

#include <gtest/gtest.h>

#include <format>
#include <optional>
#include <set>
#include <utility>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

using namespace jolt;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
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

// Outside the stable syntax (DOCKER-005 rule 7).
TEST(DOCKER001, UnsupportedFlagsAndInstructionsAreErrors) {
    for (const char* text : {"FROM scratch\nCOPY --colour a /a\n", "FROM scratch\nCOPY --chown= a /a\n", "FROM scratch\nADD https://x/y /y\n",
                             "FROM scratch\nSHELL /bin/bash\n", "FROM scratch\nCROSSBUILD x\n", "COPY a /a\nFROM scratch\n"}) {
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

// DOCKER-005: the whole stable Dockerfile syntax.
TEST(DOCKER005, HereDocumentsDirectivesAndTheNewInstructionsParse) {
    auto p = oci::PlanBuild("# syntax=docker/dockerfile:1\nFROM busybox:1.36\nRUN <<EOF\necho one\necho two\nEOF\n"
                            "RUN cat <<-'END' > /x\n\tliteral $HOME\n\tEND\nSHELL [\"/bin/bash\", \"-c\"]\nHEALTHCHECK --interval=1m30s --retries=3 CMD [\"true\"]\n"
                            "ONBUILD COPY a /a\nMAINTAINER me\n",
                            buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    const oci::Plan& plan = std::get<oci::Plan>(p);
    const auto& ins = plan.stages[0].instructions;
    ASSERT_EQ(ins.size(), 6u);
    ASSERT_EQ(ins[0].heredocs.size(), 1u);
    EXPECT_EQ(ins[0].heredocs[0].body, "echo one\necho two\n");
    EXPECT_EQ(ins[1].line, 7);
    ASSERT_EQ(ins[1].heredocs.size(), 1u);
    EXPECT_EQ(ins[1].heredocs[0].body, "literal $HOME\n");
    EXPECT_FALSE(ins[1].heredocs[0].expand);
    EXPECT_EQ(ins[2].line, 10);
    // A command that is only a here-document is its text; else the shell
    // reads the documents after the command.
    auto only = oci::ParseRun(ins[0].args, {}, ins[0].heredocs);
    EXPECT_EQ(std::get<oci::RunStep>(only).script, "echo one\necho two\n");
    auto after = oci::ParseRun(ins[1].args, {}, ins[1].heredocs);
    EXPECT_EQ(std::get<oci::RunStep>(after).script, "cat <<-'END' > /x\nliteral $HOME\nEND");
    EXPECT_EQ(oci::OnBuildTriggers(plan), (std::vector<std::string>{"COPY a /a"}));
    // A here-document is part of what a fingerprint covers.
    EXPECT_EQ(oci::InstructionText(ins[0]).size(), 5u);
}

TEST(DOCKER005, AnUnendedHereDocumentAndABadHealthcheckAreErrors) {
    auto p = oci::PlanBuild("FROM busybox:1.36\nRUN <<EOF\necho\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
    EXPECT_EQ(std::get<oci::DockerfileError>(p).line, 2);
    p = oci::PlanBuild("FROM busybox:1.36\nHEALTHCHECK --interval=soon CMD true\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
    EXPECT_NE(std::get<oci::DockerfileError>(p).message.find("--interval=soon"), std::string::npos);
    p = oci::PlanBuild("FROM busybox:1.36\nSHELL /bin/bash -c\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
}

TEST(DOCKER005, S04_S05_AddOfAnUnpinnedUrlOrRepositoryIsAnErrorNamingItsLine) {
    auto p = oci::PlanBuild("FROM busybox:1.36\nADD https://files.example/test.txt /test.txt\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
    EXPECT_EQ(std::get<oci::DockerfileError>(p).line, 2);
    EXPECT_NE(std::get<oci::DockerfileError>(p).message.find("--checksum is required"), std::string::npos);
    p = oci::PlanBuild("FROM busybox:1.36\nADD --checksum=md5:abc https://files.example/test.txt /test.txt\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
    p = oci::PlanBuild("FROM busybox:1.36\nADD https://git.example/lib.git#main /src/lib\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
    EXPECT_NE(std::get<oci::DockerfileError>(p).message.find("the ref must be a full commit id"), std::string::npos);
    // Pinned, neither is a file of the context.
    p = oci::PlanBuild("FROM busybox:1.36\nADD https://git.example/lib.git#0123456789abcdef0123456789abcdef01234567 /src/lib\n"
                       "ADD --checksum=sha256:9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08 https://files.example/test.txt /test.txt\n",
                       buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    EXPECT_TRUE(std::get<oci::Plan>(p).sources.empty());
    // COPY never fetches.
    p = oci::PlanBuild("FROM busybox:1.36\nCOPY https://files.example/test.txt /test.txt\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p));
}

TEST(DOCKER005, S09_AnOnbuildOfFromMaintainerOrOnbuildIsAnError) {
    for (const char* kw : {"FROM busybox:1.36", "MAINTAINER me", "ONBUILD RUN true"}) {
        auto p = oci::PlanBuild(std::format("FROM busybox:1.36\nONBUILD {}\n", kw), buildJob(), {"busybox:1.36"});
        ASSERT_TRUE(std::get_if<oci::DockerfileError>(&p)) << kw;
        EXPECT_EQ(std::get<oci::DockerfileError>(p).line, 2);
    }
}

TEST(DOCKER005, TriggersOfABaseRunAfterItsFrom) {
    oci::BuildJob j = buildJob();
    j.onbuild["base:1"] = {"COPY app.conf /etc/app.conf", "RUN make"};
    auto p = oci::PlanBuild("FROM base:1\nCOPY x /x\n", j, {"base:1"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    const oci::Plan& plan = std::get<oci::Plan>(p);
    const auto& ins = plan.stages[0].instructions;
    ASSERT_EQ(ins.size(), 3u);
    EXPECT_TRUE(ins[0].trigger);
    EXPECT_EQ(ins[0].keyword, "COPY");
    EXPECT_EQ(ins[1].keyword, "RUN");
    ASSERT_EQ(plan.runs.size(), 1u);
    EXPECT_EQ(plan.runs[0].line, 1);
    auto files = oci::ContextFiles(plan, {"app.conf", "x"});
    EXPECT_EQ(std::get<std::vector<std::string>>(files), (std::vector<std::string>{"app.conf", "x"}));
    // An earlier stage's own triggers run in the stage built on it.
    p = oci::PlanBuild("FROM base:1 AS b\nONBUILD COPY y /y\nFROM b\n", buildJob(), {"base:1"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p));
    EXPECT_EQ(std::get<oci::Plan>(p).stages[1].instructions.size(), 1u);
}

TEST(DOCKER005, DockerignorePatterns) {
    std::vector<std::string> listing = {"a.log", "src/b.log", "src/main.c", "logs/x", "logs/keep", "deep/a/b/c.tmp", "Dockerfile"};
    EXPECT_EQ(oci::Unignored(listing, "# comment\n*.log\n"), (std::vector<std::string>{"src/b.log", "src/main.c", "logs/x", "logs/keep", "deep/a/b/c.tmp",
                                                                                        "Dockerfile"}));
    EXPECT_EQ(oci::Unignored(listing, "**/*.log\nlogs\n!logs/keep\n**/*.tmp\n"), (std::vector<std::string>{"src/main.c", "logs/keep", "Dockerfile"}));
    EXPECT_TRUE(oci::IgnorePatternMatches("src", "src/main.c"));
    EXPECT_FALSE(oci::IgnorePatternMatches("sr?/x", "src/main.c"));
    oci::BuildJob j = buildJob();
    j.source = "app/Dockerfile";
    j.context = "app";
    auto files = [](std::set<std::string> have) { return [have](const std::string& p) { return have.contains(p); }; };
    EXPECT_EQ(oci::IgnoreFile(j, files({"app/Dockerfile.dockerignore", "app/.dockerignore"})), std::optional<std::string>("app/Dockerfile.dockerignore"));
    EXPECT_EQ(oci::IgnoreFile(j, files({"app/.dockerignore"})), std::optional<std::string>("app/.dockerignore"));
    EXPECT_EQ(oci::IgnoreFile(j, files({})), std::nullopt);
}

TEST(DOCKER005, CopyExcludeLeavesOutWhatItMatches) {
    auto p = oci::PlanBuild("FROM busybox:1.36\nCOPY --link --parents --exclude=*.md --exclude=**/*.bak docs/ /out/\n", buildJob(), {"busybox:1.36"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    auto files = oci::ContextFiles(std::get<oci::Plan>(p), {"docs/README.md", "docs/a/x.txt", "docs/a/y.bak", "other"});
    EXPECT_EQ(std::get<std::vector<std::string>>(files), (std::vector<std::string>{"docs/a/x.txt"}));
}

// ---- DOCKER-006

TEST(DOCKER006, FromPlatformAndTheAutomaticPlatformArguments) {
    oci::BuildJob j = buildJob();
    j.platform = "linux/arm64/v8";
    j.build_platform = "linux/amd64";
    auto p = oci::PlanBuild("FROM --platform=$BUILDPLATFORM base:1 AS tools\nFROM base:1\nARG TARGETARCH\nARG TARGETVARIANT\n"
                            "COPY hello-${TARGETARCH}-${TARGETVARIANT} /hello\n",
                            j, {"base:1"});
    ASSERT_TRUE(std::get_if<oci::Plan>(&p)) << std::get<oci::DockerfileError>(p).message;
    const oci::Plan& plan = std::get<oci::Plan>(p);
    ASSERT_EQ(plan.stages.size(), 2u);
    EXPECT_EQ(plan.stages[0].platform, "linux/amd64");
    EXPECT_EQ(plan.stages[1].platform, "linux/arm64/v8");
    auto files = oci::ContextFiles(plan, {"hello-amd64-", "hello-arm64-v8"});
    ASSERT_TRUE(std::get_if<std::vector<std::string>>(&files));
    EXPECT_EQ(std::get<std::vector<std::string>>(files), (std::vector<std::string>{"hello-arm64-v8"}));
    // A platform that isn't one, and another flag, are errors naming the line.
    for (const char* text : {"FROM scratch\nFROM --platform=arm64 base:1\n", "FROM --pull=always base:1\n"}) {
        auto e = oci::PlanBuild(text, buildJob(), {"base:1"});
        ASSERT_TRUE(std::get_if<oci::DockerfileError>(&e)) << text;
        EXPECT_EQ(std::get<oci::DockerfileError>(e).line, std::string(text).starts_with("FROM scratch") ? 2 : 1) << text;
    }
}

TEST(DOCKER006, PlatformsOfTheJobAreCheckedAndKeptInOrder) {
    cxx::FieldValues f;
    f["context"] = dsl::Value::Path("app");
    f["platforms"] = dsl::Value::List({dsl::Value::String("linux/arm64"), dsl::Value::String("linux/amd64")});
    auto j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", false, {});
    ASSERT_TRUE(std::get_if<oci::BuildJob>(&j));
    EXPECT_EQ(std::get<oci::BuildJob>(j).platforms, (std::vector<std::string>{"linux/arm64", "linux/amd64"}));
    // BUILDPLATFORM's default is the job's platform.
    EXPECT_EQ(std::get<oci::BuildJob>(j).build_platform, "linux/amd64");
    f["platforms"] = dsl::Value::List({dsl::Value::String("linux/arm64"), dsl::Value::String("linux/arm64")});
    j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", false, {});
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    EXPECT_NE(std::get<oci::FieldError>(j).message.find("\"linux/arm64\" twice"), std::string::npos);
    f["platforms"] = dsl::Value::List({dsl::Value::String("arm64")});
    j = oci::CheckBuild(f, "app.image", "app", "linux/amd64", false, {});
    ASSERT_TRUE(std::get_if<oci::FieldError>(&j));
    EXPECT_NE(std::get<oci::FieldError>(j).message.find("\"arm64\""), std::string::npos);
    EXPECT_EQ(oci::PlatformLabel("linux/arm64/v8"), "linux-arm64-v8");
}

TEST(DOCKER006, AnIndexListsEachPlatformsImageInOrder) {
    const std::string a = "sha256:" + std::string(64, 'a'), b = "sha256:" + std::string(64, 'b');
    oci::Document d = oci::IndexOf({{"linux/amd64", a, 10}, {"linux/arm64/v8", b, 20}});
    EXPECT_EQ(d.mediaType, "application/vnd.oci.image.index.v1+json");
    const gopp::json::Value& ms = std::as_const(d.value)["manifests"];
    ASSERT_EQ(ms.size(), 2u);
    EXPECT_EQ(ms[std::size_t{0}]["digest"].AsString().str(), a);
    EXPECT_EQ(ms[std::size_t{0}]["platform"]["architecture"].AsString().str(), "amd64");
    EXPECT_EQ(ms[std::size_t{1}]["platform"]["os"].AsString().str(), "linux");
    EXPECT_EQ(ms[std::size_t{1}]["platform"]["variant"].AsString().str(), "v8");
    EXPECT_EQ(ms[std::size_t{1}]["size"].AsNumber(), 20);
    // The same images in the same order give the same bytes.
    EXPECT_EQ(oci::IndexOf({{"linux/amd64", a, 10}, {"linux/arm64/v8", b, 20}}).bytes, d.bytes);
    EXPECT_NE(oci::IndexOf({{"linux/arm64/v8", b, 20}, {"linux/amd64", a, 10}}).bytes, d.bytes);
}

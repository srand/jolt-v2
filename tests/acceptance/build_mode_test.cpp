// jolt build's build modes on the command line and in client.conf
// (DIST-007): how the options select the mode, and the errors before the
// build starts. The scenarios that run jobs on the client or the cluster
// (S01 to S07, S11) are in remote_test.cpp.
#include "cli/main.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::testing;

namespace {

// A workspace without a scheduler or a shared cache, and the task lib,
// which has no jobs.
const char* workspace = R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

class BuildModeTest : public ::testing::Test {
protected:
    std::string base, ws, config;  // config: $XDG_CONFIG_HOME/jolt

    void SetUp() override {
        base = Join(TempDir(), "jolt-build-mode-" + std::to_string(gopp::os::Getpid()) + "-" +
                                   ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        config = Join(base, "xdg", "jolt");
        WriteFile(Join(ws, "jolt.workspace"), workspace);
        WriteFile(Join(ws, "lib/jolt.build"), "task lib {\n}\n");
    }
    void TearDown() override { RemoveAll(base); }

    std::string conf() const { return Join(config, "client.conf"); }

    struct Run {
        int code;
        std::string out, err;
    };
    // jolt <args> in the workspace, with $XDG_CONFIG_HOME/jolt/client.conf
    // the test's (DSL-026) and no token there; the local cache under base.
    Run run(std::vector<std::string> args) {
        // On Windows %APPDATA%\jolt\client.conf and %LOCALAPPDATA%\jolt.
#if defined(_WIN32)
        const char* configVar = "APPDATA";
        const char* cacheVar = "LOCALAPPDATA";
#else
        const char* configVar = "XDG_CONFIG_HOME";
        const char* cacheVar = "XDG_CACHE_HOME";
#endif
        auto [savedXdg, hadXdg] = gopp::os::LookupEnv(configVar);
        auto [savedCache, hadCache] = gopp::os::LookupEnv(cacheVar);
        auto [savedToken, hadToken] = gopp::os::LookupEnv("JOLT_TOKEN");
        gopp::os::Setenv(configVar, Dir(config));
        gopp::os::Setenv(cacheVar, Join(base, "xdg-cache"));
        gopp::os::Unsetenv("JOLT_TOKEN");
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        auto restore = [](const char* name, const gopp::string& v, bool had) {
            if (had) gopp::os::Setenv(name, v);
            else gopp::os::Unsetenv(name);
        };
        restore(configVar, savedXdg, hadXdg);
        restore(cacheVar, savedCache, hadCache);
        restore("JOLT_TOKEN", savedToken, hadToken);
        return {code, out.String().str(), err.String().str()};
    }
    // The build didn't start: no jolt.log, no .jolt/out.
    bool started() const { return Exists(Join(ws, ".jolt", "log")) || Exists(Join(ws, ".jolt", "out")); }
    static bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
};

}  // namespace

TEST_F(BuildModeTest, DIST007_S08_TwoDifferentModesOnOneCommandLineAreAUsageError) {
    struct Row {
        std::vector<std::string> options;
        std::string first, second;
    };
    for (const Row& row : {Row{{"-r", "-l"}, "-r", "-l"}, Row{{"--local", "--remote-only"}, "--local", "--remote-only"}, Row{{"-l", "-rr"}, "-l", "-rr"}}) {
        std::vector<std::string> args{"build"};
        args.insert(args.end(), row.options.begin(), row.options.end());
        args.push_back("lib");
        auto r = run(args);
        EXPECT_EQ(r.code, 2) << row.first << " " << row.second << ": " << r.err;
        EXPECT_TRUE(contains(r.err, row.first + " and " + row.second + " select different build modes")) << r.err;
        EXPECT_FALSE(started());
    }
    // In one group of short options too.
    auto r = run({"build", "-lr", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "-l and -r select different build modes")) << r.err;
}

TEST_F(BuildModeTest, DIST007_TheSameModeTwiceIsAsIfGivenOnce) {
    // Remote modes without a scheduler: the error names the one mode, so the
    // options were taken as one.
    for (const auto& options : {std::vector<std::string>{"--remote", "--remote"}, std::vector<std::string>{"-rr", "--remote-only"},
                                std::vector<std::string>{"--remote-only", "-r", "-r"}}) {
        std::vector<std::string> args{"build"};
        args.insert(args.end(), options.begin(), options.end());
        args.push_back("lib");
        auto r = run(args);
        EXPECT_EQ(r.code, 2) << r.err;
        EXPECT_FALSE(contains(r.err, "different build modes")) << r.err;
        EXPECT_TRUE(contains(r.err, "needs a scheduler in jolt.workspace or client.conf")) << r.err;
    }
    // Local modes need no scheduler: the build runs.
    for (const auto& options : {std::vector<std::string>{"--local", "-l"}, std::vector<std::string>{"-ll", "--local-only"}, std::vector<std::string>{"-l", "-l", "--local-only"}}) {
        std::vector<std::string> args{"build", "-v"};
        args.insert(args.end(), options.begin(), options.end());
        args.push_back("lib");
        auto r = run(args);
        EXPECT_EQ(r.code, 0) << r.err;
    }
}

TEST_F(BuildModeTest, DIST007_AShortOptionGivenTwiceIsItsDoubledForm) {
    // -r -r is -rr, which needs a scheduler like -rr.
    auto r = run({"build", "-r", "-r", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "the build mode remote-only, selected with -rr,")) << r.err;
    auto once = run({"build", "-r", "lib"});
    EXPECT_EQ(once.code, 2) << once.err;
    EXPECT_TRUE(contains(once.err, "the build mode remote, selected with -r,")) << once.err;
    // -l -l is -ll; -v names it.
    auto ll = run({"build", "-v", "-l", "-l", "lib"});
    EXPECT_EQ(ll.code, 0) << ll.err;
    EXPECT_TRUE(contains(ll.out, "mode local-only from -ll\n")) << ll.out;
    auto l = run({"build", "-lv", "lib"});
    EXPECT_EQ(l.code, 0) << l.err;
    EXPECT_TRUE(contains(l.out, "mode local from -l\n")) << l.out;
    auto lng = run({"build", "-v", "--local-only", "lib"});
    EXPECT_EQ(lng.code, 0) << lng.err;
    EXPECT_TRUE(contains(lng.out, "mode local-only from --local-only\n")) << lng.out;
}

// Not in the requirement: a short option given more than twice selects no
// mode of its own; it is a usage error (open question of the
// implementation, DIST-007 rule 2 names only once and twice).
TEST_F(BuildModeTest, DIST007_AShortOptionGivenThreeTimesIsAUsageError) {
    auto r = run({"build", "-rrr", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "-r is given 3 times")) << r.err;
}

TEST_F(BuildModeTest, DIST007_WithoutAnOptionOrClientConfTheModeIsLocal) {
    auto r = run({"build", "-v", "lib"});
    EXPECT_EQ(r.code, 0) << r.err;
    EXPECT_TRUE(contains(r.out, "mode local by default\n")) << r.out;
}

TEST_F(BuildModeTest, DIST007_S06_VerboseNamesTheModeAndClientConf) {
    WriteFile(conf(), "mode = \"local-only\"\n");
    auto r = run({"build", "-v", "lib"});
    EXPECT_EQ(r.code, 0) << r.err;
    EXPECT_TRUE(contains(r.out, "mode local-only from " + conf() + " line 1\n")) << r.out;
}

TEST_F(BuildModeTest, DIST007_S07_AModeOptionReplacesClientConfs) {
    // client.conf's remote would need a scheduler; -ll replaces it.
    WriteFile(conf(), "mode = \"remote\"\n");
    auto r = run({"build", "-v", "-ll", "lib"});
    EXPECT_EQ(r.code, 0) << r.err;
    EXPECT_TRUE(contains(r.out, "mode local-only from -ll\n")) << r.out;
}

TEST_F(BuildModeTest, DIST007_S09_AnUnknownModeInClientConfIsAnError) {
    WriteFile(conf(), "\n\nmode = \"cluster\"\n");
    auto r = run({"build", "lib"});
    EXPECT_NE(r.code, 0) << r.err;
    EXPECT_TRUE(contains(r.err, conf() + ":3:")) << r.err;
    EXPECT_TRUE(contains(r.err, "\"cluster\"")) << r.err;
    EXPECT_TRUE(contains(r.err, "local, local-only, remote and remote-only")) << r.err;
    EXPECT_FALSE(started());
}

TEST_F(BuildModeTest, DIST007_S10_ARemoteModeFromClientConfWithoutASchedulerIsAnErrorNamingClientConf) {
    WriteFile(conf(), "mode = \"remote-only\"\n");
    auto r = run({"build", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "the build mode remote-only, selected in " + conf() + " line 1, needs a scheduler in jolt.workspace or client.conf"))
        << r.err;
    EXPECT_FALSE(started());
}

TEST_F(BuildModeTest, DIST001_S40_RemoteOnlyWithoutASchedulerIsAnError) {
    auto r = run({"build", "--remote-only", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "--remote-only")) << r.err;
    EXPECT_TRUE(contains(r.err, "needs a scheduler in jolt.workspace or client.conf")) << r.err;
    EXPECT_FALSE(started());
}

TEST_F(BuildModeTest, DIST007_ClusterOnlyIsGone) {
    auto r = run({"build", "--remote", "--cluster-only", "lib"});
    EXPECT_EQ(r.code, 2) << r.err;
    EXPECT_TRUE(contains(r.err, "unknown flag: --cluster-only")) << r.err;
    auto help = run({"build", "--help"});
    EXPECT_EQ(help.code, 0);
    for (const char* option : {"--local ", "--local-only", "--remote ", "--remote-only", "-ll", "-rr"}) {
        EXPECT_TRUE(contains(help.out, option)) << option << "\n" << help.out;
    }
    EXPECT_FALSE(contains(help.out, "cluster-only")) << help.out;
}

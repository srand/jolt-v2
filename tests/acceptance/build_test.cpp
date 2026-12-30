// End-to-end tests of jolt build, run in-process on real workspaces: the
// scenarios that jolt build can already carry out.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <sstream>

using namespace jolt::testing;

namespace {

class BuildTest : public ::testing::Test {
protected:
    std::string ws;
    gopp::bytes::Buffer out, err;

    void SetUp() override {
        ws = Join(TempDir(), "jolt-build-" + std::to_string(gopp::os::Getpid()) + "-" +
                             ::testing::UnitTest::GetInstance()->current_test_info()->name(), "ws");
        RemoveAll(Dir(ws));
        MkdirAll(ws);
        write("jolt.workspace", "workspace {\n}\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text);
    }
    int build(std::vector<std::string> args = {}, std::string cwd = {}) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        args.insert(args.begin(), "build");
        return jolt::cli::Main(args, cwd.empty() ? ws : cwd, out, err);
    }
    std::string errors() { return err.String().str(); }
};

}  // namespace

TEST_F(BuildTest, DSL001_S01_WellFormedRecipeParses) {
    write("app/jolt.build", "# The application\ntask app {\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = { LEVEL = \"2\" }\n}\n");
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.cache_dir = Join(Dir(ws), "cache");
    auto r = jolt::engine::RunSession(o);
    bool parsed = false;
    for (const auto& j : r.jobs) {
        if (j.kind == "parse" && j.name == "app/jolt.build") parsed = j.state == jolt::engine::State::succeeded;
    }
    // No syntax error. (Evaluating it is another matter: no rule declares cxx.sources, DSL-008.)
    EXPECT_TRUE(parsed);
}

TEST_F(BuildTest, DSL001_S02_SyntaxErrorNamesFileLineColumn) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  # sources\n  cxx.sources = [\"main.cpp\"\n  cxx.defines = []\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:3:28: expected"), std::string::npos) << errors();
    EXPECT_NE(errors().find("\"]\""), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL001_S03_SyntaxErrorsFromSeveralRecipesAreReportedTogether) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // DSL-001 rule 7: the errors of every recipe parsed so far. A recipe
    // that a running discover finds only after the first error stopped the
    // build isn't parsed (ENGINE-003 rules 8 and 14), so the test makes
    // sure b's parse runs when a's fails: a's parse waits, up to 10 s, for
    // b's to start (with jolt build's order, either may come first).
    write("a/jolt.build", "task a {\n  x = [\n}\n");
    write("b/jolt.build", "task b {\n  y = (\n}\n");
    std::atomic<bool> aRunning{false}, bRunning{false};
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {};
    o.cache_dir = Join(Dir(ws), "cache");
    o.before_parse = [&](const std::string& rel) {
        std::atomic<bool>& self = rel == "a/jolt.build" ? aRunning : bRunning;
        std::atomic<bool>& other = rel == "a/jolt.build" ? bRunning : aRunning;
        self = true;
        for (int k = 0; k < 10000 && !other.load(); ++k) gopp::time::Sleep(gopp::time::Millisecond);
    };
    auto r = jolt::engine::RunSession(o);
    std::string errs;
    for (const auto& e : r.errors) errs += e + "\n";
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errs.find("a/jolt.build:"), std::string::npos) << errs;
    EXPECT_NE(errs.find("b/jolt.build:"), std::string::npos) << errs;
}

TEST_F(BuildTest, DSL001_S04_RuleMayNotBeDefinedInRecipe) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n}\n\n\n\n\nrule mine {\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:7:"), std::string::npos) << errors();
    EXPECT_NE(errors().find(".rules file"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL001_S05_TwoStatementsOnOneLineAreAnError) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  cxx.sources = [\"main.cpp\"]  cxx.defines = [\"X\"]\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:2:31:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("its own line"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL017_S02_UnformattedRecipeFailsTheBuild) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires=[lib]\n}\n");
    EXPECT_EQ(build({"app"}), 1);
    EXPECT_NE(errors().find("app/jolt.build:3:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("jolt fmt"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL017_UnformattedRulesFileFailsTheBuild) {
    write("jolt.workspace", "workspace {\n  rules = \"build/rules\"\n}\n");
    write("build/rules/x.rules", "rule  x {\n}\n");
    EXPECT_EQ(build(), 1);
    EXPECT_NE(errors().find("build/rules/x.rules:1:"), std::string::npos) << errors();
}

// An error in jolt.workspace exits with 2 (DSL-011 rule 10).
TEST_F(BuildTest, DSL017_UnformattedWorkspaceFileFailsTheBuild) {
    write("jolt.workspace", "workspace  {\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:1:"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL011_S01_ExcludedDirectoriesAreNotDiscovered) {
    write("jolt.workspace", "workspace {\n  exclude = [\"third_party\"]\n}\n");
    write("third_party/zlib/jolt.build", "this is not a recipe\n");
    build();
    EXPECT_EQ(errors().find("third_party"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL011_S10_ARulesDirectoryThatDoesntExistIsAnErrorNamingItsEntry) {
    write("jolt.workspace", "workspace {\n  default_config = host\n  exclude        = []\n  include        = []\n"
                            "  rules          = [\"build/rules\", \"tools/rulez\"]\n}\n");
    write("build/rules/x.rules", "host fmtr\n");
    write("jolt.build", "task default {\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:5:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("the rules directory \"tools/rulez\" doesn't exist"), std::string::npos) << errors();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log"))) << "it built";
}

// The single directory of rules = "<dir>" the same (DSL-011 rule 3), and a
// rules directory that isn't a directory.
TEST_F(BuildTest, DSL011_ARulesDirectoryThatIsntADirectoryIsAnErrorNamingItsEntry) {
    write("jolt.build", "task default {\n}\n");
    write("jolt.workspace", "workspace {\n  rules = \"rulez\"\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("the rules directory \"rulez\" doesn't exist"), std::string::npos) << errors();
    write("rulez", "");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("the rules directory \"rulez\" isn't a directory"), std::string::npos) << errors();
}

TEST_F(BuildTest, DSL011_S11_ARulesDirectoryListedTwiceIsAnError) {
    write("jolt.workspace", "workspace {\n  default_config = host\n  exclude        = []\n  include        = []\n"
                            "  rules          = [\n    \"build/rules\",\n    \"./build/rules/\",\n  ]\n}\n");
    write("build/rules/x.rules", "host fmtr\n");
    write("jolt.build", "task default {\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:7:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("the rules directory \"build/rules\" is listed twice, on lines 6 and 7"), std::string::npos) << errors();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log"))) << "it built";
}

TEST_F(BuildTest, DSL011_S03_ClearTextAddressIsRejected) {
    write("jolt.workspace", "workspace {\n  cache { url = \"http://cache.example:9090\" }\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("http://cache.example:9090"), std::string::npos) << errors();
}

// DSL-011 rule 10: an error in jolt.workspace is found before the build
// starts, and jolt build and every command that reads jolt.workspace exit
// with code 2 (ENGINE-003 rule 13).
TEST_F(BuildTest, DSL011_S12_AnErrorInJoltWorkspaceExitsWithCode2) {
    write("jolt.workspace", "workspace {\n  default_config = host\n  rules          = []\n  cache { url = \"http://cache.example:9090\" }\n}\n");
    write("jolt.build", "task default {\n}\n");
    EXPECT_EQ(build(), 2);
    EXPECT_NE(errors().find("jolt.workspace:4:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("http://cache.example:9090"), std::string::npos) << errors();
    // Before any job ran: no log of a build.
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log"))) << "it built";
    // The other commands that read jolt.workspace (jolt clean <request>
    // reports what jolt inspect does; it opens the local cache first).
    for (std::vector<std::string> args : {std::vector<std::string>{"list"}, {"inspect", "default"}, {}}) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        EXPECT_EQ(jolt::cli::Main(args, ws, out, err), 2) << (args.empty() ? std::string("jolt") : args[0]) << "\n" << errors();
        EXPECT_NE(errors().find("jolt.workspace:4:"), std::string::npos) << errors();
    }
}

// Rule 10 for each part of jolt.workspace: a config block, an include
// entry, an included workspace's jolt.workspace and a syntax error.
TEST_F(BuildTest, DSL011_EveryErrorInAJoltWorkspaceExitsWithCode2) {
    write("jolt.build", "task default {\n}\n");
    const std::string config = "config c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gccc\"\n}\n";
    write("jolt.workspace", "workspace {\n  default_config = c\n}\n\n" + config);
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("jolt.workspace:8:"), std::string::npos) << errors();
    // An include entry that names no workspace (DSL-022).
    write("jolt.workspace", "workspace {\n  include = [\"third_party/missing\"]\n}\n");
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    // An include entry object with an unknown field (DSL-030).
    write("jolt.workspace", "workspace {\n  include = [{ dir = \"lib\", name = \"x\" }]\n}\n");
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    // An error in an included workspace's jolt.workspace.
    write("lib/jolt.workspace", "workspace {\n  bogus = 1\n}\n");
    write("jolt.workspace", "workspace {\n  include = [\"lib\"]\n}\n");
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("lib/jolt.workspace:2:"), std::string::npos) << errors();
    // An include entry's tasks naming a task the included workspace
    // doesn't define, found once every recipe is parsed (DSL-030 rule 7).
    write("lib/jolt.workspace", "workspace {\n}\n");
    write("lib/a/jolt.build", "task a {\n}\n");
    write("jolt.workspace", "workspace {\n  include = [{ dir = \"lib\", tasks = [\"b\"] }]\n}\n");
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("\"b\""), std::string::npos) << errors();
    // A syntax error.
    write("jolt.workspace", "workspace {\n  include = [\n");
    EXPECT_EQ(build(), 2) << errors();
    EXPECT_NE(errors().find("jolt.workspace:"), std::string::npos) << errors();
}

// DSL-011 last rule and S06, DSL-005: host_toolchain names the toolchain of
// the builtin configuration host, here a definition of the glibc gcc (or of
// the gcc on PATH, without one): the client says host uses it, and lib's
// compile in host has the identity of its compile in a configuration that
// names that toolchain.
TEST_F(BuildTest, DSL011_S06_HostToolchainNamesTheToolchainOfTheBuiltinConfigurationHost) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto cc = OnPath("x86_64-unknown-linux-gnu-gcc");
    if (!cc) cc = OnPath("gcc");
    if (!cc) GTEST_SKIP() << "no gcc on PATH";
    // On macOS as they are named: the ar beside them isn't beside
    // Homebrew's own.
    const std::string gcc = OnMacOS ? *cc : Canonical(*cc);
    std::string gxx = Join(Dir(gcc), "g++");
    if (!Exists(gxx)) gxx = Canonical(OnPath("g++").value_or(""));  // Homebrew's are gcc-16 and g++-16
    write("jolt.workspace", "workspace {\n  host_toolchain = \"gcc-gnu\"\n  rules          = \"build/rules\"\n}\n\nconfig linux-amd64-gnu {\n"
                            "  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc-gnu\"\n}\n");
    write("build/rules/toolchains.rules", "toolchain gcc-gnu : gcc {\n  cc  = \"" + gcc + "\"\n  cxx = \"" + gxx + "\"\n}\n");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"lib.c\"]\n}\n");
    write("lib/lib.c", "int lib(void) { return 1; }\n");
    std::string printed;
    auto compile = [&](const std::string& request) -> std::optional<jolt::ident::Digest> {
        jolt::engine::SessionOptions o;
        o.cwd = ws;
        o.cache_dir = Join(Dir(ws), "cache");
        o.print = [&](const std::string& s) { printed += s; };
        auto r = jolt::engine::InspectTask(o, request, jolt::engine::InspectLevel::debug);
        for (const auto& e : r.errors) ADD_FAILURE() << e;
        if (!r.inspection) return std::nullopt;
        for (const auto& j : r.inspection->jobs) {
            if (j.kind == "cxx.compile" && !j.influences) printed += j.name + " has no influences\n";
            if (j.kind == "cxx.compile" && j.influences) return j.influences->toolchain;
        }
        return std::nullopt;
    };
    auto host = compile("lib@host");
    if (!host) {
        // Why: a build says it.
        jolt::engine::SessionOptions o;
        o.cwd = ws;
        o.requests = {"lib@host"};
        o.cache_dir = Join(Dir(ws), "cache");
        o.run_jobs = true;
        for (const auto& e : jolt::engine::RunSession(o).errors) printed += e + "\n";
    }
    ASSERT_TRUE(host) << printed;
    EXPECT_EQ(host, compile("lib@linux-amd64-gnu"));
    // The client says which toolchain host uses.
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {"lib@host"};
    o.cache_dir = Join(Dir(ws), "cache");
    auto r = jolt::engine::RunSession(o);
    std::string notes;
    for (const auto& n : r.notes) notes += n + "\n";
    EXPECT_NE(notes.find("the builtin configuration host uses gcc-gnu for " + std::string(jolt::testing::OnMacOS ? "macos/arm64" : "linux/amd64")), std::string::npos) << notes;
}

namespace {

// What a build of lib@host in ws prints about the builtin configuration
// host at its end (those of its notes), with the local cache directory
// cache beside ws; nothing with skip set when the machine has no toolchain
// for host.
std::string hostNotes(const std::string& ws, const std::string& cache, bool* skip = nullptr) {
    jolt::engine::SessionOptions o;
    o.cwd = ws;
    o.requests = {"lib@host"};
    o.cache_dir = Join(Dir(ws), cache);
    auto r = jolt::engine::RunSession(o);
    std::string errs, notes;
    for (const auto& e : r.errors) errs += e + "\n";
    for (const auto& n : r.notes) {
        if (n.find("the builtin configuration host") != std::string::npos) notes += n + "\n";
    }
    if (skip && errs.find("no toolchain found for the builtin configuration host") != std::string::npos) {
        *skip = true;
        return {};
    }
    EXPECT_EQ(r.exit_code, 0) << errs;
    return notes;
}

}  // namespace

// DSL-005 rule 8 and S13: the client prints the toolchain of the builtin
// configuration host the first time a build of the checkout uses host, and
// not again while it is the same; what it last printed is kept in the local
// cache, so a build with another local cache directory prints it, and jolt
// inspect, which prints none, doesn't count as having printed it.
TEST_F(BuildTest, DSL005_S13_TheHostToolchainIsPrintedByTheFirstBuildThatUsesItNotByTheNext) {
    write("lib/jolt.build", "task lib {\n}\n");
    const std::string says = "the builtin configuration host uses ";
    {
        jolt::engine::SessionOptions o;
        o.cwd = ws;
        o.cache_dir = Join(Dir(ws), "cache");
        (void)jolt::engine::InspectTask(o, "lib@host", jolt::engine::InspectLevel::jobs);
    }
    bool skip = false;
    const std::string first = hostNotes(ws, "cache", &skip);
    if (skip) GTEST_SKIP() << "no toolchain for the builtin configuration host";
    ASSERT_TRUE(first.starts_with(says)) << first;
    EXPECT_EQ(hostNotes(ws, "cache"), "");
    EXPECT_EQ(hostNotes(ws, "cache"), "");
    // Another local cache directory knows nothing of what was printed.
    EXPECT_EQ(hostNotes(ws, "cache2"), first);
    EXPECT_EQ(hostNotes(ws, "cache2"), "");
    // Another checkout has yet to print its own.
    const std::string other = Join(Dir(ws), "ws2");
    WriteFile(Join(other, "jolt.workspace"), "workspace {\n}\n");
    WriteFile(Join(other, "lib/jolt.build"), "task lib {\n}\n");
    EXPECT_EQ(hostNotes(other, "cache"), first);
    EXPECT_EQ(hostNotes(other, "cache"), "");
    EXPECT_EQ(hostNotes(ws, "cache"), "");
}

// DSL-005 rule 8 and S14: when the toolchain of host changes, here because
// jolt.workspace names one with host_toolchain, and then no longer does, the
// next build prints it, once.
TEST_F(BuildTest, DSL005_S14_TheHostToolchainIsPrintedAgainWhenItChanges) {
    write("lib/jolt.build", "task lib {\n}\n");
    write("rules/toolchains.rules", "toolchain gcc-gnu : gcc { version = \"14\" }\n");
    const std::string unnamed = "workspace {\n  rules = \"rules\"\n}\n";
    const std::string named = "workspace {\n  host_toolchain = \"gcc-gnu\"\n  rules          = \"rules\"\n}\n";
    write("jolt.workspace", unnamed);
    bool skip = false;
    const std::string first = hostNotes(ws, "cache", &skip);
    if (skip) GTEST_SKIP() << "no toolchain for the builtin configuration host";
    ASSERT_TRUE(first.starts_with("the builtin configuration host uses ")) << first;
    EXPECT_EQ(first.find("gcc-gnu"), std::string::npos) << first;
    write("jolt.workspace", named);
    const std::string changed = hostNotes(ws, "cache");
    EXPECT_TRUE(changed.starts_with("the builtin configuration host uses gcc-gnu for ")) << changed;
    EXPECT_EQ(hostNotes(ws, "cache"), "");
    write("jolt.workspace", unnamed);
    EXPECT_EQ(hostNotes(ws, "cache"), first);
    EXPECT_EQ(hostNotes(ws, "cache"), "");
}

// DSL-011 last rule and S07: host_toolchain names a C/C++ toolchain; a rust
// toolchain, or a name that isn't a toolchain, is an error naming it and
// its location, and the build doesn't start.
TEST_F(BuildTest, DSL011_S07_HostToolchainNamingARustToolchainIsAnError) {
    write("jolt.workspace", "workspace {\n  host_toolchain = \"rust\"\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    EXPECT_EQ(build({"lib"}), 2);
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("\"rust\""), std::string::npos) << errors();
    EXPECT_NE(errors().find("host_toolchain names a C/C++ toolchain"), std::string::npos) << errors();
    write("jolt.workspace", "workspace {\n  host_toolchain = \"gcc14\"\n}\n");
    EXPECT_EQ(build({"lib"}), 2);
    EXPECT_NE(errors().find("jolt.workspace:2:"), std::string::npos) << errors();
    EXPECT_NE(errors().find("no toolchain named \"gcc14\""), std::string::npos) << errors();
}

TEST_F(BuildTest, ENGINE001_S03_RunningOutsideAnyWorkspaceFails) {
    std::string elsewhere = Join(Dir(ws), "elsewhere");
    MkdirAll(elsewhere);
    EXPECT_EQ(build({}, elsewhere), 2);
    EXPECT_NE(errors().find("no jolt.workspace found in"), std::string::npos) << errors();
}

TEST_F(BuildTest, ENGINE003_S12_ErrorBeforeTheBuildStartsExitsWith2) {
    std::string elsewhere = Join(Dir(ws), "elsewhere");
    MkdirAll(elsewhere);
    EXPECT_EQ(build({}, elsewhere), 2);
}


// ENGINE-013: a bare jolt.
namespace {

class BareJoltTest : public ::testing::Test {
protected:
    std::string ws;
    gopp::bytes::Buffer out, err;

    void SetUp() override {
        ws = Join(TempDir(), "jolt-bare-" + std::to_string(gopp::os::Getpid()) + "-" +
                             ::testing::UnitTest::GetInstance()->current_test_info()->name(), "ws");
        RemoveAll(Dir(ws));
        MkdirAll(ws);
        write("jolt.workspace", "workspace {\n}\n");
        write("app/jolt.build", "task app {\n}\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text);
    }
    int run(std::vector<std::string> args, std::string cwd = {}) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        return jolt::cli::Main(std::move(args), cwd.empty() ? ws : cwd, out, err);
    }
    std::string help() {
        gopp::bytes::Buffer o, e;
        EXPECT_EQ(jolt::cli::Main({"--help"}, Dir(ws), o, e), 0);
        return o.String().str();
    }
};

}  // namespace

TEST_F(BareJoltTest, ENGINE013_S01_ABareJoltBuildsTheTaskNamedDefault) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    EXPECT_EQ(run({}), 0) << err.String().str();
    EXPECT_TRUE(Exists(Join(ws, ".jolt/log/latest"))) << "no build ran";
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S01_TheTaskNamedDefaultIsInstantiated) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // What default requires is instantiated, so a missing dependency fails it,
    // as with jolt build (ENGINE-002).
    write("jolt.build", "task default {\n  requires = [missing]\n}\n");
    // The first build of a checkout also says which toolchain host uses
    // (DSL-005 rule 8): the two compared here come after it.
    EXPECT_EQ(run({"build"}), 1);
    EXPECT_EQ(run({}), 1);
    std::string bare = err.String().str();
    EXPECT_NE(bare.find("\"missing\""), std::string::npos) << bare;
    EXPECT_EQ(run({"build"}), 1);
    EXPECT_EQ(bare, err.String().str());
}

TEST_F(BareJoltTest, ENGINE013_S02_GlobalFlagsAloneStillBuildTheTaskNamedDefault) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("jolt.build", "task default {\n  requires = [missing]\n}\n");
    // Jobs run in parallel: -v's lines may come in another order. And the
    // request's job, which is done but for its end when the task instance
    // it asked for fails, ends as succeeded or, if the failure comes
    // first, as cancelled (ENGINE-003 rule 8): either is the same build.
    auto either = [](std::string s) {
        const std::pair<std::string_view, std::string_view> same[] = {
            {"cancelled request default", "succeeded request default"},
            {"5 succeeded, 1 failed, 1 cancelled", "6 succeeded, 1 failed, 0 cancelled"},
        };
        for (const auto& [from, to] : same) {
            if (auto at = s.find(from); at != std::string::npos) s.replace(at, from.size(), to);
        }
        return s;
    };
    auto lines = [&](std::string s) {
        std::vector<std::string> v;
        std::istringstream in(either(std::move(s)));
        for (std::string l; std::getline(in, l);) v.push_back(l);
        std::sort(v.begin(), v.end());
        return v;
    };
    // After the checkout's first build, whose notes have one more (DSL-005
    // rule 8).
    EXPECT_EQ(run({"build"}), 1);
    EXPECT_EQ(run({"-v"}), 1);
    auto bareOut = lines(out.String().str());
    std::string bareErr = either(err.String().str());
    EXPECT_EQ(run({"build", "-v"}), 1);
    EXPECT_EQ(bareOut, lines(out.String().str()));
    EXPECT_EQ(bareErr, either(err.String().str()));
    EXPECT_NE(bareErr.find("\"missing\""), std::string::npos) << bareErr;
    EXPECT_FALSE(bareOut.empty()) << "-v made no difference";
}

TEST_F(BareJoltTest, ENGINE013_S03_WithoutADefaultTaskABareJoltPrintsTheHelp) {
    MkdirAll(Join(ws, ".jolt/out/keep"));
    EXPECT_EQ(run({}), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/keep"))) << "a bare jolt changed .jolt/out";
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log"))) << "a bare jolt wrote a log";
}

TEST_F(BareJoltTest, ENGINE013_S03_GlobalFlagsAloneWithoutADefaultTaskPrintTheHelp) {
    EXPECT_EQ(run({"-v"}), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
}

TEST_F(BareJoltTest, ENGINE013_ATaskNamedDefaultThatAComponentGeneratesIsBuilt) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // Not only task blocks define tasks: a component named default generates
    // one (DSL-010).
    write("jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("rules/gen.classes", "class gen {\n  task ${name} {\n    requires = [missing]\n  }\n}\n");
    write("jolt.build", "component default {\n  use class.gen\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("\"missing\""), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S04_OutsideAWorkspaceABareJoltPrintsTheHelp) {
    std::string elsewhere = Join(Dir(ws), "elsewhere");
    MkdirAll(elsewhere);
    EXPECT_EQ(run({}, elsewhere), 0);
    EXPECT_EQ(out.String().str(), help());
    EXPECT_EQ(err.String().str(), "");
}

TEST_F(BareJoltTest, ENGINE013_S05_ASyntaxErrorIsReportedNotTheHelp) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  x = 1\n  y = [\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("app/jolt.build:"), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_S05_ADuplicateTaskIsReportedNotTheHelp) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("other/jolt.build", "task app {\n}\n");
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("app"), std::string::npos) << err.String().str();
    EXPECT_EQ(out.String().str().find("Usage:"), std::string::npos) << out.String().str();
}

TEST_F(BareJoltTest, ENGINE013_AnyOtherCommandLineIsUnchanged) {
    // An argument that isn't a command is still an unknown command (ADR-0011).
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    EXPECT_EQ(run({"app"}), 2);
    EXPECT_NE(err.String().str().find("unknown command \"app\""), std::string::npos) << err.String().str();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log"))) << "it built";
    // A flag only jolt build accepts is still unknown to jolt.
    EXPECT_EQ(run({"--force"}), 2);
    EXPECT_NE(err.String().str().find("unknown flag"), std::string::npos) << err.String().str();
}

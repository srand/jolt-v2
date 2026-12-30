// End-to-end tests of included workspaces (DSL-022): a workspace's
// jolt.workspace lists include = [...], and the recipes of each included
// workspace, with its own rules directory, are part of the build.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>

using namespace jolt::engine;
using jolt::dsl::DeclaredJob;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

std::string config(const std::string& name, const std::string& arch) {
    return "config " + name + " {\n  os        = \"linux\"\n  arch      = \"" + arch + "\"\n  toolchain = \"gcc\"\n}\n";
}

class IncludeTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    // The Background of DSL-022.feature: app-ws includes third_party/lib.
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "include-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "app-ws");
        cache = Join(base, "cache");
        rootWorkspace("[\"third_party/lib\"]");
        write("rules/.keep", "");
        libWorkspace("");
        write("third_party/lib/rules/.keep", "");
        write("third_party/lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["src/lib.cpp"]
  cxx.headers = ["include/lib.h"]
  export headers { incpaths = ["include"] }
}
)");
        write("third_party/lib/include/lib.h", "#pragma once\nint lib();\n");
        write("third_party/lib/src/lib.cpp", "#include \"lib.h\"\nint lib() { return 42; }\n");
        write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp"]
}
)");
        write("app/main.cpp", "#include <cstdio>\n#include \"lib.h\"\nint main() { std::printf(\"%d\\n\", lib()); }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    void rootWorkspace(const std::string& include) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n  include        = " + include +
                                    "\n}\n" + config("linux-amd64-gcc", "amd64"));
    }
    // third_party/lib/jolt.workspace, with more settings and blocks.
    void libWorkspace(const std::string& settings, const std::string& blocks = "") {
        write("third_party/lib/jolt.workspace", "workspace {\n  default_config = linux-arm64-gcc\n  rules          = \"rules\"\n  exclude        = [\"tests\"]\n" +
                                                    settings + "}\n" + config("linux-arm64-gcc", "arm64") + blocks);
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), rel.ends_with("jolt.workspace") ? OfThisMachine(text) : text);
    }
    SessionResult session(std::vector<std::string> requests, bool jobs, const std::string& cwd = {}) {
        printed.clear();
        SessionOptions o;
        o.cwd = cwd.empty() ? ws : cwd;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    SessionResult build(std::vector<std::string> requests, const std::string& cwd = {}) { return session(std::move(requests), true, cwd); }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static std::vector<const DeclaredJob*> jobs(const InstanceInfo* i, const std::string& kind) {
        std::vector<const DeclaredJob*> out;
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
        return out;
    }
    static std::string args(const DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.text;
        }
        return s;
    }
    static std::string runProgram(const std::string& p) { return jolt::ident::Output({p}).value_or(""); }
    // The names of the jobs whose commands ran.
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
};

}  // namespace

TEST_F(IncludeTest, DSL022_S01_ATaskOfTheIncludingWorkspaceBuildsAnIncludedTaskFromTheIncludedRecipes) {
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // The jobs of lib are those third_party/lib/jolt.build declares.
    const InstanceInfo* lib = instance(r, "lib@linux-amd64-gcc");
    ASSERT_NE(lib, nullptr);
    auto compiles = jobs(lib, "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_EQ(compiles[0]->fields.at("source").text, "third_party/lib/src/lib.cpp");
    auto archives = jobs(lib, "cxx.archive");
    ASSERT_EQ(archives.size(), 1u);
    // app links the archive of lib.
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    bool linked = false;
    for (const auto& a : links[0]->fields.at("archives").items) linked = linked || a.producer == archives[0]->id;
    EXPECT_TRUE(linked) << links[0]->fields.at("archives").String();

    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    auto b = build({"app"});
    ASSERT_EQ(b.exit_code, 0) << errors(b) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

TEST_F(IncludeTest, DSL022_S02_TheCommandLineRequestsAnIncludedTaskByItsOwnName) {
    auto e = evaluate({"lib"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    ASSERT_NE(instance(e, "lib@linux-amd64-gcc"), nullptr);  // the workspace root's configuration
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    auto r = build({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a")));
    EXPECT_FALSE(Exists(Join(ws, "third_party/lib/.jolt")));
}

TEST_F(IncludeTest, DSL022_S03_ATaskNameDefinedInBothWorkspacesIsAnError) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp"]
}

task lib {
  use rule.cxx.library
  cxx.sources = ["main.cpp"]
}
)");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("the task \"lib\" is defined twice"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("app/jolt.build line 7"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("third_party/lib/jolt.build line 1"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_S04_TheIncludedWorkspacesOwnExcludeListAppliesToItsTree) {
    write("third_party/lib/tests/jolt.build", "task lib.tests {\n  use rule.cxx.executable\n  cxx.sources = [\"t.cpp\"]\n}\n");
    auto r = evaluate({"lib.tests"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("there is no task named \"lib.tests\""), std::string::npos) << errors(r);
}

// DSL-022-S05 has its presets in *.rules files, which DSL-001 and DSL-020
// don't allow (a preset is defined in a jolt.build): left open. Rule 7 for
// rules, which S05 shows for presets: the same rule name in two
// workspaces' rules directories, each workspace's recipes get their own.
TEST_F(IncludeTest, DSL022_TheSameRuleNameInTwoRulesDirectoriesEachWorkspacesRecipesGetTheirOwn) {
    auto rule = [](const std::string& word) {
        return "rule greet {\n  job {\n    outputs = [\"greet.txt\"]\n    run     = [\"echo\", \"" + word + "\"]\n  }\n}\n";
    };
    write("rules/greet.rules", rule("root"));
    write("third_party/lib/rules/greet.rules", rule("lib"));
    write("app/jolt.build", "task app {\n  use rule.greet\n  requires = [lib]\n}\n");
    write("third_party/lib/jolt.build", "task lib {\n  use rule.greet\n}\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto greetApp = jobs(instance(r, "app@linux-amd64-gcc"), "job");
    auto greetLib = jobs(instance(r, "lib@linux-amd64-gcc"), "job");
    ASSERT_EQ(greetApp.size(), 1u);
    ASSERT_EQ(greetLib.size(), 1u);
    EXPECT_EQ(args(*greetApp[0]), "echo root");
    EXPECT_EQ(args(*greetLib[0]), "echo lib");
}

// Rule 7 for presets, as DSL-020 defines them, in jolt.build files: each
// workspace's recipes see their own.
TEST_F(IncludeTest, DSL022_S05_IncludedRecipesSeeTheirOwnWorkspacesPresets) {
    write("app/jolt.build", R"(preset strict {
  cxx.flags = ["-Wall"]
}

task app {
  use rule.cxx.executable
  use preset.strict
  requires    = [lib]
  cxx.sources = ["main.cpp"]
}
)");
    write("third_party/lib/jolt.build", R"(preset strict {
  cxx.flags = ["-Wextra"]
}

task lib {
  use rule.cxx.library
  use preset.strict
  cxx.sources = ["src/lib.cpp"]
  cxx.headers = ["include/lib.h"]
  export headers { incpaths = ["include"] }
}
)");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto flags = [&](const std::string& inst) {
        auto c = jobs(instance(r, inst), "cxx.compile");
        return c.empty() ? std::string("(no compile)") : c[0]->fields.at("flags").String();
    };
    EXPECT_NE(flags("app@linux-amd64-gcc").find("-Wall"), std::string::npos) << flags("app@linux-amd64-gcc");
    EXPECT_EQ(flags("app@linux-amd64-gcc").find("-Wextra"), std::string::npos) << flags("app@linux-amd64-gcc");
    EXPECT_NE(flags("lib@linux-amd64-gcc").find("-Wextra"), std::string::npos) << flags("lib@linux-amd64-gcc");
    EXPECT_EQ(flags("lib@linux-amd64-gcc").find("-Wall"), std::string::npos) << flags("lib@linux-amd64-gcc");
}

TEST_F(IncludeTest, DSL022_S06_ARuleOnlyTheIncludingWorkspaceDefinesIsntVisibleToIncludedRecipes) {
    write("rules/gen.rules", "rule gen {\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"true\"]\n  }\n}\n");
    write("third_party/lib/jolt.build", R"(task lib {
  use rule.cxx.library
  use rule.gen
  cxx.sources = ["src/lib.cpp"]
}
)");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("third_party/lib/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("rule.gen"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_S07_AnIncludedTasksJobsHitTheCacheEntriesOfTheProjectBuiltOnItsOwn) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    libWorkspace("", config("linux-amd64-gcc", "amd64"));
    auto alone = build({"lib@linux-amd64-gcc"}, Join(ws, "third_party/lib"));
    ASSERT_EQ(alone.exit_code, 0) << errors(alone) << printed;
    ASSERT_FALSE(ran(alone).empty());
    const InstanceInfo* before = instance(alone, "lib@linux-amd64-gcc");
    ASSERT_NE(before, nullptr);

    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Every job of lib is found in the cache: only the jobs of app run.
    auto names = ran(r);
    EXPECT_FALSE(names.empty());
    for (const auto& n : names) EXPECT_TRUE(n.starts_with("app@linux-amd64-gcc ")) << n;
    const InstanceInfo* after = instance(r, "lib@linux-amd64-gcc");
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->fingerprints, before->fingerprints);
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

TEST_F(IncludeTest, DSL022_S08_AnIncludeEntryThatNamesNoWorkspaceIsAnError) {
    rootWorkspace("[\"third_party/missing\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:4:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"third_party/missing\" doesn't exist"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_S09_AnIncludeEntryOutsideTheWorkspaceRootIsAnError) {
    MkdirAll(Join(Dir(ws), "lib"));
    WriteFile(Join(Dir(ws), "lib", "jolt.workspace"), "workspace {\n}\n");
    rootWorkspace("[\"../lib\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:4:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"../lib\" is outside the workspace root"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_S10_TheSameWorkspaceIncludedTwiceIsAnError) {
    libWorkspace("  include        = [\"deps/zlib\"]\n");
    write("third_party/lib/deps/zlib/jolt.workspace", "workspace {\n}\n");
    rootWorkspace("[\"third_party/lib\", \"third_party/lib/deps/zlib\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("third_party/lib/jolt.workspace:5:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("jolt.workspace line 4"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("included twice"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_S11_AWorkspaceIncludedByAnIncludedWorkspaceIsPartOfTheBuild) {
    libWorkspace("  include        = [\"deps/zlib\"]\n");
    write("third_party/lib/deps/zlib/jolt.workspace", "workspace {\n}\n");
    write("third_party/lib/deps/zlib/jolt.build", R"(task zlib {
  use rule.cxx.library
  cxx.sources = ["z.cpp"]
  cxx.headers = ["z.h"]
  export headers { incpaths = ["."] }
}
)");
    write("third_party/lib/deps/zlib/z.h", "#pragma once\nint z();\n");
    write("third_party/lib/deps/zlib/z.cpp", "#include \"z.h\"\nint z() { return 2; }\n");
    write("third_party/lib/jolt.build", R"(task lib {
  use rule.cxx.library
  requires    = [zlib]
  cxx.sources = ["src/lib.cpp"]
  cxx.headers = ["include/lib.h"]
  export headers { incpaths = ["include"] }
}
)");
    write("third_party/lib/src/lib.cpp", "#include \"lib.h\"\n#include \"z.h\"\nint lib() { return 40 + z(); }\n");
    auto e = evaluate({"app"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    auto compiles = jobs(instance(e, "zlib@linux-amd64-gcc"), "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_EQ(compiles[0]->fields.at("source").text, "third_party/lib/deps/zlib/z.cpp");
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

// Rule 2's other errors, each naming the include entry's file and line.
TEST_F(IncludeTest, DSL022_AnIncludeEntryOfTheWorkspacesOwnRootIsAnError) {
    rootWorkspace("[\".\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:4:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the workspace's own root"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_AnIncludedDirectoryWithoutAJoltWorkspaceIsAnError) {
    write("vendor/x/jolt.build", "task x {\n  use rule.cxx.library\n  cxx.sources = [\"x.cpp\"]\n}\n");
    rootWorkspace("[\"vendor/x\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:4:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"vendor/x\" holds no jolt.workspace"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_AnIncludedDirectoryTheExcludeListExcludesIsAnError) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  exclude        = [\"third_party\"]\n  rules          = \"rules\"\n"
                            "  include        = [\"third_party/lib\"]\n}\n" +
                                config("linux-amd64-gcc", "amd64"));
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:5:21:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("excluded"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_AnIncludeEntryWhoseSymbolicLinkLeadsOutsideTheRootIsAnError) {
    MkdirAll(Join(Dir(ws), "elsewhere"));
    WriteFile(Join(Dir(ws), "elsewhere", "jolt.workspace"), "workspace {\n}\n");
    Symlink(Join(Dir(ws), "elsewhere"), Join(ws, "linked"));
    rootWorkspace("[\"linked\"]");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"linked\" is outside the workspace root"), std::string::npos) << errors(r);
}

// Rule 6: the included jolt.workspace's config blocks are parsed and
// checked, and its default_config isn't used.
TEST_F(IncludeTest, DSL022_AnIncludedJoltWorkspaceIsCheckedButItsConfigurationsArentUsed) {
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(instance(r, "lib@linux-amd64-gcc"), nullptr);
    auto other = evaluate({"lib@linux-arm64-gcc"});
    EXPECT_NE(other.exit_code, 0);
    EXPECT_NE(errors(other).find("there is no configuration named \"linux-arm64-gcc\""), std::string::npos) << errors(other);
    libWorkspace("  colour         = \"red\"\n");
    auto bad = evaluate({"lib"});
    EXPECT_NE(bad.exit_code, 0);
    EXPECT_NE(errors(bad).find("third_party/lib/jolt.workspace:5:"), std::string::npos) << errors(bad);
}

// Rule 3: the included workspace's output directory .jolt is never walked.
TEST_F(IncludeTest, DSL022_TheIncludedWorkspacesOutputDirectoryIsntWalked) {
    write("third_party/lib/.jolt/stale/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"x.cpp\"]\n}\n");
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
}

// Rule 7 for system libraries: one the included workspace's rules directory
// defines isn't visible to the including workspace's recipes.
TEST_F(IncludeTest, DSL022_ASystemLibraryOfTheIncludedWorkspaceIsntVisibleToTheIncludingOne) {
    write("third_party/lib/rules/system.rules", "syslib zlib { libs = [\"z\"] }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib, syslib.zlib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("app/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("there is no system library named \"syslib.zlib\""), std::string::npos) << errors(r);
}

// A recipe of the workspace root sees no rule of an included workspace's
// rules directory either.
TEST_F(IncludeTest, DSL022_ARuleOnlyTheIncludedWorkspaceDefinesIsntVisibleToTheIncludingOne) {
    write("third_party/lib/rules/gen.rules", "rule gen {\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"true\"]\n  }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.gen\n  requires = [lib]\n}\n");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("app/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("rule.gen"), std::string::npos) << errors(r);
}

// The language server's diagnostics know the included tasks, and offer the
// rules the checked recipe's workspace sees, not an included one's
// (IDE-001, DSL-022).
TEST_F(IncludeTest, DSL022_TheLanguageServerKnowsIncludedTasksAndOnlyTheRulesTheRecipeSees) {
    write("third_party/lib/rules/gen.rules", "rule gen {\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"true\"]\n  }\n}\n");
    SessionOptions o;
    o.cwd = Join(ws, "app");
    auto c = CheckRecipe(o, "app/jolt.build");
    EXPECT_TRUE(c.errors.empty()) << c.errors.front();
    auto has = [](const std::vector<Symbol>& list, const std::string& name) {
        return std::any_of(list.begin(), list.end(), [&](const Symbol& y) { return y.name == name; });
    };
    EXPECT_TRUE(has(c.symbols.tasks, "lib"));
    EXPECT_TRUE(has(c.symbols.rules, "cxx.library"));
    EXPECT_FALSE(has(c.symbols.rules, "gen"));
}

// An included workspace lists its own rules directories, relative to its
// root; its recipes see the rules of each of them, the including
// workspace's recipes none of them (DSL-022, DSL-011 rule 3).
TEST_F(IncludeTest, DSL011_AnIncludedWorkspacesRecipesSeeTheRulesOfEachOfItsRulesDirectories) {
    write("third_party/lib/jolt.workspace", "workspace {\n  default_config = linux-arm64-gcc\n  rules          = [\"rules\", \"tools/rules\"]\n}\n" +
                                                config("linux-arm64-gcc", "arm64"));
    write("third_party/lib/rules/gen.rules", "rule gen {\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"gen\"]\n  }\n}\n");
    write("third_party/lib/tools/rules/stylecheck.rules", "rule stylecheck {\n  job {\n    outputs = [\"stylecheck.txt\"]\n    run     = [\"stylecheck\"]\n  }\n}\n");
    write("third_party/lib/jolt.build", "task lib {\n  use rule.gen\n  use rule.stylecheck\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n}\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto lib = jobs(instance(r, "lib@linux-amd64-gcc"), "job");
    ASSERT_EQ(lib.size(), 2u);
    EXPECT_EQ(args(*lib[0]), "gen");
    EXPECT_EQ(args(*lib[1]), "stylecheck");
    EXPECT_EQ(lib[1]->file, "third_party/lib/tools/rules/stylecheck.rules");

    write("app/jolt.build", "task app {\n  use rule.stylecheck\n  requires = [lib]\n}\n");
    r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("app/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("rule.stylecheck"), std::string::npos) << errors(r);
}

// Its rules directory that doesn't exist is an error naming its entry in
// its own jolt.workspace (DSL-011 rule 3).
TEST_F(IncludeTest, DSL011_AnIncludedWorkspacesRulesDirectoryThatDoesntExistIsAnError) {
    write("third_party/lib/jolt.workspace", "workspace {\n  default_config = linux-arm64-gcc\n  rules          = [\"rules\", \"tools/rulez\"]\n}\n" +
                                                config("linux-arm64-gcc", "arm64"));
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("third_party/lib/jolt.workspace:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the rules directory \"tools/rulez\" doesn't exist"), std::string::npos) << errors(r);
}

TEST_F(IncludeTest, DSL022_ASystemLibraryOfAnIncludedWorkspaceIsNamedWithItsDirectory) {
    // Each workspace's system libraries are its own, so one defined in an
    // included workspace is named with that workspace's directory.
    write("third_party/lib/rules/system.rules", "syslib zlib { libs = [\"z\"] }\n");
    write("third_party/lib/jolt.build", R"(task lib {
  use rule.cxx.library
  requires    = [syslib.zlib]
  cxx.sources = ["src/lib.cpp"]
  cxx.headers = ["include/lib.h"]
  export headers { incpaths = ["include"] }
}
)");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    bool named = false, bare = false;
    for (const auto& i : r.instances) {
        if (i.name.starts_with("syslib.zlib in third_party/lib")) named = true;
        if (i.name.starts_with("syslib.zlib@") || i.name == "syslib.zlib") bare = true;
    }
    EXPECT_TRUE(named);
    EXPECT_FALSE(bare);
}

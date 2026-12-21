// End-to-end tests of task instances that require each other
// (ENGINE-019): two C++ libraries whose compiles read each other's headers
// build and link, since only jobs and the artifacts they read depend on
// each other; a cycle of jobs, or of artifacts whose export blocks read
// each other, is an error.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class CyclicRequiresTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    // The Background: a and b require each other, and app requires a.
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "cyclic-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("a/jolt.build", library("a", "b"));
        write("b/jolt.build", library("b", "a"));
        write("a/include/a.h", "#pragma once\n#include <string>\nstd::string a_name();\nstd::string a_greeting();\n");
        write("b/include/b.h", "#pragma once\n#include <string>\nstd::string b_name();\nstd::string b_greeting();\n");
        write("a/a.cpp", "#include \"a.h\"\n#include \"b.h\"\nstd::string a_name() { return \"a\"; }\n"
                         "std::string a_greeting() { return a_name() + \" \" + b_name(); }\n");
        write("b/b.cpp", "#include \"a.h\"\n#include \"b.h\"\nstd::string b_name() { return \"b\"; }\n"
                         "std::string b_greeting() { return b_name() + \" \" + a_name(); }\n");
        write("app/jolt.build", R"(task app {
  requires    = [a]
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
        write("app/main.cpp", "#include <cstdio>\n#include \"a.h\"\n#include \"b.h\"\n"
                              "int main() { std::printf(\"%s\\n%s\\n\", a_greeting().c_str(), b_greeting().c_str()); }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    // The library name, which requires other; extra: more lines of its
    // body, and of its export headers block.
    static std::string library(const std::string& name, const std::string& other, const std::string& extra = {}, const std::string& exported = {}) {
        return "task " + name + " {\n  requires    = [" + other + "]\n  cxx.sources = [\"" + name + ".cpp\"]\n  cxx.headers = [\"include/" + name +
               ".h\"]\n" + extra + "  export headers {\n    incpaths = [\"include\"]\n" + exported + "  }\n  use rule.cxx.library\n}\n";
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The library name, which requires others, with its header and source.
    void libraryWithFiles(const std::string& name, const std::string& others) {
        write(name + "/jolt.build", library(name, others));
        write(name + "/include/" + name + ".h", "#pragma once\n");
        write(name + "/" + name + ".cpp", "#include \"" + name + ".h\"\n");
    }
    SessionResult run(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
    static const jolt::dsl::DeclaredJob* job(const SessionResult& r, const std::string& instance, const std::string& kind) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) return &j;
            }
        }
        return nullptr;
    }
    // The paths of a list field of a job, in order.
    static std::vector<std::string> paths(const jolt::dsl::DeclaredJob* j, const std::string& field) {
        std::vector<std::string> out;
        if (!j) return out;
        auto f = j->fields.find(field);
        if (f == j->fields.end()) return out;
        for (const auto& v : f->second.items) out.push_back(v.text);
        return out;
    }
    // The executed jobs whose names hold text.
    static std::size_t executed(const SessionResult& r, const std::string& text) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job" && j.name.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
    static bool has(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }
    using V = std::vector<std::string>;
};

}  // namespace

TEST_F(CyclicRequiresTest, ENGINE019_S01_TwoLibrariesThatRequireEachOtherBuildAndLink) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    jolt::ident::OutputOptions o;
    EXPECT_EQ(jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")}, o).value_or(""), "a b\nb a\n");
}

TEST_F(CyclicRequiresTest, ENGINE019_S02_EachTaskInstanceOfACycleIsInstantiatedOnce) {
    auto r = run({"app", "b"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"a@linux-amd64-gcc", "app@linux-amd64-gcc", "b@linux-amd64-gcc"}));
    for (const char* n : {"a@linux-amd64-gcc", "app@linux-amd64-gcc", "b@linux-amd64-gcc"}) {
        EXPECT_EQ(std::count_if(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "instantiate" && j.name == n; }), 1) << n;
    }
}

TEST_F(CyclicRequiresTest, ENGINE019_S03_ACompileWaitsForTheOtherLibrarysHeadersOnly) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"a"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "a@linux-amd64-gcc cxx.compile"), 1u) << printed;
    EXPECT_EQ(executed(r, "a@linux-amd64-gcc cxx.archive"), 1u) << printed;
    EXPECT_EQ(executed(r, "b@linux-amd64-gcc cxx."), 0u) << printed;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/a/archive/liba.a")));
}

TEST_F(CyclicRequiresTest, ENGINE019_S04_ATaskSeesEachTaskOfACycleOnceAndNeverItself) {
    auto r = run({"app", "a"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.link"), "archives"), (V{"liba.a", "libb.a"}));
    EXPECT_EQ(paths(job(r, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "b/include"}));
    EXPECT_EQ(paths(job(r, "b@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"b/include", "a/include"}));
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "b/include"}));
}

TEST_F(CyclicRequiresTest, ENGINE019_S05_TasksWithoutRulesThatRequireEachOtherBuild) {
    write("x/jolt.build", "task x { requires = [y] }\ntask y { requires = [x] }\n");
    auto r = run({"x"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(names(r), (V{"x@linux-amd64-gcc", "y@linux-amd64-gcc"}));
    EXPECT_EQ(executed(r, ""), 0u) << printed;
}

TEST_F(CyclicRequiresTest, ENGINE019_S06_TwoSharedLibrariesThatRequireEachOtherAreACycleOfJobs) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("a/jolt.build", library("a", "b", "  cxx.shared  = true\n"));
    write("b/jolt.build", library("b", "a", "  cxx.shared  = true\n"));
    auto r = run({"a"}, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "a dependency cycle: the job \"a@linux-amd64-gcc cxx.link liba.so\" -> the artifact \"shared\" of \"b@linux-amd64-gcc\" -> the "
                       "job \"b@linux-amd64-gcc cxx.link libb.so\" -> the artifact \"shared\" of \"a@linux-amd64-gcc\" -> the job "
                       "\"a@linux-amd64-gcc cxx.link liba.so\""))
        << e;
    EXPECT_EQ(executed(r, "cxx.link"), 0u) << printed;
}

TEST_F(CyclicRequiresTest, ENGINE019_S07_ArtifactsWhoseFieldsReadEachOtherAreAnEvaluationError) {
    write("a/jolt.build", library("a", "b", "", "    defines += b.headers.defines\n"));
    write("b/jolt.build", library("b", "a", "", "    defines += a.headers.defines\n"));
    auto r = run({"a"}, false);
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_TRUE(has(e, "a cycle of artifacts that read each other: the artifact \"headers\" of \"a@linux-amd64-gcc\" reads the artifact \"headers\" "
                       "of \"b@linux-amd64-gcc\" (a/jolt.build:7:25), which reads the artifact \"headers\" of \"a@linux-amd64-gcc\" "
                       "(b/jolt.build:7:25)"))
        << e;
}

TEST_F(CyclicRequiresTest, ENGINE019_S08_ACycleDoesntCountTowardTheLimitOnAChainOfDependencies) {
    write("app/jolt.build", "task app {\n  requires    = [a, b]\n  cxx.sources = [\"main.cpp\"]\n  use rule.cxx.executable\n}\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // Each once, in the order the entries are merged in (DSL-009 rule 6).
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.link"), "archives"), (V{"libb.a", "liba.a"}));
}

TEST_F(CyclicRequiresTest, ENGINE019_S09_ATaskInstanceThatRequiresItselfIsAnError) {
    write("a/jolt.build", library("a", "b, a"));
    auto r = run({"a"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(has(errors(r), "a/jolt.build:2:21: the task instance \"a@linux-amd64-gcc\" requires itself")) << errors(r);
}

// Rule 4: an entry of the same task with other parameters is another task
// instance.
TEST_F(CyclicRequiresTest, ENGINE019_AnEntryOfTheSameTaskWithOtherParametersIsNoError) {
    write("p/jolt.build", "task p {\n  param mode: string = \"top\"\n  switch mode {\n    case \"top\" {\n      requires = [p { mode = \"leaf\" }]\n    }\n  }\n}\n");
    auto r = run({"p"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"p:mode=leaf@linux-amd64-gcc", "p@linux-amd64-gcc"}));
}

// Rule 5: a cycle of three, and what passes through it: c sees a through
// b only as far as the entries don't lead back.
TEST_F(CyclicRequiresTest, ENGINE019_ACycleOfThreePassesEachOnesHeadersOnce) {
    write("b/jolt.build", library("b", "c"));
    write("c/jolt.build", library("c", "a"));
    write("c/include/c.h", "#pragma once\n");
    write("c/c.cpp", "#include \"c.h\"\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "b/include", "c/include"}));
    EXPECT_EQ(paths(job(r, "b@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"b/include", "c/include", "a/include"}));
    EXPECT_EQ(paths(job(r, "c@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"c/include", "a/include", "b/include"}));
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.link"), "archives"), (V{"liba.a", "libb.a", "libc.a"}));
}

// Rule 5: a task instance reached by two paths of entries is collected
// once, where the dependency order first reaches it: d through b, before c.
TEST_F(CyclicRequiresTest, ENGINE019_ATaskInstanceReachedTwiceIsCollectedWhereFirstReached) {
    write("a/jolt.build", library("a", "b, c"));
    write("b/jolt.build", library("b", "d"));
    libraryWithFiles("c", "d");
    libraryWithFiles("d", "a");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "b/include", "d/include", "c/include"}));
    EXPECT_EQ(paths(job(r, "c@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"c/include", "d/include", "a/include", "b/include"}));
}

// Rule 5: a task instance reached through a private entry first, and then
// through one that passes it up, is passed up.
TEST_F(CyclicRequiresTest, ENGINE019_ATaskInstanceReachedPrivatelyFirstIsPassedUpThroughAnotherEntry) {
    write("a/jolt.build", library("a", "private b, c"));
    write("b/jolt.build", library("b", "d"));
    libraryWithFiles("c", "d");
    libraryWithFiles("d", "a");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "c/include", "d/include"}));
}

// Rule 5: each task instance of a cycle is collected once whatever the
// number of paths of entries to it, so that task instances that all
// require each other evaluate (a path to each other one through every
// order of the rest would never end).
TEST_F(CyclicRequiresTest, ENGINE019_TaskInstancesThatAllRequireEachOtherEvaluate) {
    const int n = 40;
    V expected;
    for (int i = 0; i < n; ++i) {
        std::string others;
        for (int j = 0; j < n; ++j) {
            if (j != i) others += (others.empty() ? "" : ", ") + std::format("l{}", j);
        }
        libraryWithFiles(std::format("l{}", i), others);
        expected.push_back(std::format("l{}/include", i));
    }
    write("app/jolt.build", "task app {\n  requires    = [l0]\n  cxx.sources = [\"main.cpp\"]\n  use rule.cxx.executable\n}\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "l0@linux-amd64-gcc", "cxx.compile"), "incpaths"), expected);
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"), expected);
}

// Rule 5: not through a private entry.
TEST_F(CyclicRequiresTest, ENGINE019_APrivateEntryOfACyclePassesNothingUp) {
    write("a/jolt.build", library("a", "private b"));
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(paths(job(r, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include"}));
    EXPECT_EQ(paths(job(r, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"), (V{"a/include", "b/include"}));
}

// Rule 11: an artifact whose fields read nothing of the cycle is read by
// name, with its values, by a task instance that requires it back.
TEST_F(CyclicRequiresTest, ENGINE019_ATaskReadsByNameAnArtifactOfOneThatRequiresItBack) {
    write("a/jolt.build", library("a", "b", "  cxx.defines = b.headers.defines\n"));
    write("b/jolt.build", library("b", "a", "", "    defines  = [\"B_API=1\"]\n"));
    auto r = run({"a"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* compile = job(r, "a@linux-amd64-gcc", "cxx.compile");
    ASSERT_NE(compile, nullptr);
    std::string defines;
    for (const auto& v : compile->fields.at("defines").items) defines += v.String() + " ";
    EXPECT_TRUE(has(defines, "B_API=1")) << defines;
}

// An evaluation error of one of them is reported as it is, and the other
// fails with it.
TEST_F(CyclicRequiresTest, ENGINE019_AnEvaluationErrorOfOneFailsBoth) {
    write("b/jolt.build", library("b", "a", "  cxx.bogus   = 1\n"));
    auto r = run({"app"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(has(errors(r), "cxx.bogus")) << errors(r);
    EXPECT_FALSE(has(errors(r), "cycle")) << errors(r);
}

// A tool is evaluated before the task that runs it: a tool that requires
// that task is still a cycle.
TEST_F(CyclicRequiresTest, ENGINE019_AToolThatRequiresTheTaskThatRunsItIsStillACycle) {
    write("rules/gen.rules", "rule gen {\n  tool gen = task app\n  job {\n    outputs = [\"g.txt\"]\n    run     = [\"${gen}\", \"${out}/g.txt\"]\n  }\n}\n");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\nconfig linux-amd64-gcc {\n  os        = "
                            "\"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("a/jolt.build", library("a", "b", "  use rule.gen\n"));
    auto r = run({"a"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(has(errors(r), "a dependency cycle: ")) << errors(r);
}

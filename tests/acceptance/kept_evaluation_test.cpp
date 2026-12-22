// End-to-end tests of kept evaluations (ENGINE-020, ADR-0025): a task
// instance is evaluated again only when something its evaluation read has
// changed, and a build with a kept evaluation is the build that evaluating
// gives.
#include "engine/session.hpp"
#include "keep/store.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class KeptEvaluationTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    // The Background: lib, with its sources by a glob, and app, which
    // requires it.
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "kept-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        write("lib/jolt.build", lib(""));
        write("lib/include/lib.h", "#pragma once\nint lib_a();\n");
        write("lib/src/a.cpp", "#include \"lib.h\"\nint lib_a() { return 1; }\n");
        write("app/jolt.build", R"(task app {
  param flavor: string = "plain"
  requires    = [lib]
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
        write("app/main.cpp", "#include \"lib.h\"\nint main() { return lib_a() - 1; }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    // lib's recipe; exported: more lines of its export headers block.
    static std::string lib(const std::string& exported, const std::string& before = "") {
        return before + "task lib {\n  cxx.sources = glob(\"src/*.cpp\")\n  cxx.headers = [\"include/lib.h\"]\n  export headers {\n    incpaths = [\"include\"]\n" +
               exported + "  }\n  use rule.cxx.library\n}\n";
    }
    // A file last modified an hour ago, so that the index trusts its time
    // (DIST-001's 2 s rule).
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
        SetModTime(Join(ws, rel), gopp::time::Now().UnixNano() - 3600LL * 1000000000LL);
    }
    SessionResult run(std::vector<std::string> requests, bool jobs, bool evaluate = false) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.kept = true;
        o.evaluate = evaluate;
        o.verbosity = 2;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    bool has(const std::string& x) const { return printed.find(x) != std::string::npos; }
    // Whether the debug output says that a task instance's kept evaluation
    // is used, and why it is evaluated if it says that.
    bool used(const std::string& task) const { return has("kept: " + task + "@linux-amd64-gcc: its kept evaluation is used\n"); }
    std::string why(const std::string& task) const {
        const std::string head = "kept: " + task + "@linux-amd64-gcc: evaluated because ";
        auto at = printed.find(head);
        if (at == std::string::npos) return "";
        return printed.substr(at + head.size(), printed.find('\n', at) - at - head.size());
    }
    // The executed jobs whose names hold text.
    static std::size_t executed(const SessionResult& r, const std::string& text) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job" && j.name.find(text) != std::string::npos ? 1 : 0;
        return n;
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
    static std::vector<std::string> strings(const jolt::dsl::DeclaredJob* j, const std::string& field) {
        std::vector<std::string> out;
        if (!j) return out;
        auto f = j->fields.find(field);
        if (f == j->fields.end()) return out;
        for (const auto& v : f->second.items) out.push_back(v.kind == jolt::dsl::Value::Kind::path ? v.text : v.Plain());
        return out;
    }
    using V = std::vector<std::string>;
};

}  // namespace

TEST_F(KeptEvaluationTest, ENGINE020_S01_ABuildWithNothingChangedEvaluatesNoTask) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto first = run({"app"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_FALSE(used("lib")) << printed;
    EXPECT_FALSE(used("app")) << printed;
    EXPECT_EQ(why("lib"), "no evaluation of it is kept") << printed;
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_EQ(executed(r, ""), 0u) << printed;
    // The same jobs as evaluating gave.
    ASSERT_TRUE(job(r, "app@linux-amd64-gcc", "cxx.compile"));
    EXPECT_EQ(strings(job(r, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"), strings(job(first, "app@linux-amd64-gcc", "cxx.compile"), "incpaths"));
    EXPECT_EQ(strings(job(r, "app@linux-amd64-gcc", "cxx.link"), "archives"), (V{"liblib.a"}));
}

TEST_F(KeptEvaluationTest, ENGINE020_S02_AnEditedSourceFileChangesNoEvaluation) {
    JOLT_SKIP_LINUX_WORKSPACE();
    ASSERT_EQ(run({"app"}, true).exit_code, 0) << printed;
    write("lib/src/a.cpp", "#include \"lib.h\"\nint lib_a() { return 2 - 1; }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_EQ(executed(r, "lib@linux-amd64-gcc cxx.compile"), 1u) << printed;
}

TEST_F(KeptEvaluationTest, ENGINE020_S03_AFileThatAGlobNewlyMatchesEvaluatesItsTaskAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    ASSERT_EQ(run({"app"}, true).exit_code, 0) << printed;
    write("lib/src/new.cpp", "int lib_new() { return 0; }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "glob(\"lib/src/*.cpp\") matches other files") << printed;
    EXPECT_EQ(executed(r, "lib@linux-amd64-gcc cxx.compile src/new.cpp"), 1u) << printed;
    // A file that it no longer matches, too.
    Remove(Join(ws, "lib/src/new.cpp"));
    auto back = run({"app"}, false);
    EXPECT_EQ(why("lib"), "glob(\"lib/src/*.cpp\") matches other files") << printed;
}

TEST_F(KeptEvaluationTest, ENGINE020_S04_AChangedRecipeEvaluatesItsTaskAndThoseThatGetSomethingElseFromIt) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    write("lib/jolt.build", lib("    defines  = [\"LIB_NEW\"]\n"));
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "its recipe file lib/jolt.build changed") << printed;
    EXPECT_EQ(why("app"), "\"lib@linux-amd64-gcc\" gives it something else") << printed;
    EXPECT_EQ(strings(job(r, "app@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"LIB_NEW"}));
    // Kept again, with the define.
    auto again = run({"app"}, false);
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_EQ(strings(job(again, "app@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"LIB_NEW"}));
}

TEST_F(KeptEvaluationTest, ENGINE020_S05_AChangedRecipeThatGivesTheSameLeavesTheTasksAboveItKept) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    write("lib/jolt.build", lib("", "# The library.\n"));
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "its recipe file lib/jolt.build changed") << printed;
    EXPECT_TRUE(used("app")) << printed;
}

TEST_F(KeptEvaluationTest, ENGINE020_S06_AnotherParameterValueIsAnotherKeptEvaluation) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    auto r = run({"app:flavor=other"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("kept: app:flavor=other@linux-amd64-gcc: evaluated because no evaluation of it is kept\n")) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    run({"app"}, false);
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    run({"app:flavor=other"}, false);
    EXPECT_TRUE(has("kept: app:flavor=other@linux-amd64-gcc: its kept evaluation is used\n")) << printed;
}

TEST_F(KeptEvaluationTest, ENGINE020_S07_TheOptionToEvaluateAgainIgnoresTheKeptEvaluations) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    auto r = run({"app"}, false, /*evaluate=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "of --evaluate") << printed;
    EXPECT_EQ(why("app"), "of --evaluate") << printed;
    // What it evaluated is kept.
    run({"app"}, false);
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
}

TEST_F(KeptEvaluationTest, ENGINE020_S08_TaskInstancesThatRequireEachOtherAreKeptTogether) {
    auto member = [](const std::string& name, const std::string& other, const std::string& exported) {
        return "task " + name + " {\n  requires    = [" + other + "]\n  cxx.sources = [\"" + name + ".cpp\"]\n  cxx.headers = [\"include/" + name +
               ".h\"]\n  export headers {\n    incpaths = [\"include\"]\n" + exported + "  }\n  use rule.cxx.library\n}\n";
    };
    for (const std::string n : {"a", "b"}) {
        write(n + "/include/" + n + ".h", "#pragma once\n");
        write(n + "/" + n + ".cpp", "#include \"a.h\"\n#include \"b.h\"\n");
    }
    write("a/jolt.build", member("a", "b", ""));
    write("b/jolt.build", member("b", "a", ""));
    auto first = run({"a"}, false);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto same = run({"a"}, false);
    ASSERT_EQ(same.exit_code, 0) << errors(same) << printed;
    EXPECT_TRUE(used("a")) << printed;
    EXPECT_TRUE(used("b")) << printed;
    EXPECT_EQ(strings(job(same, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"), strings(job(first, "a@linux-amd64-gcc", "cxx.compile"), "incpaths"));
    write("b/jolt.build", member("b", "a", "    defines  = [\"B_NEW\"]\n"));
    auto r = run({"a"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(used("a")) << printed;
    EXPECT_FALSE(used("b")) << printed;
    EXPECT_FALSE(why("a").empty()) << printed;
    EXPECT_EQ(strings(job(r, "a@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"B_NEW"}));
}

TEST_F(KeptEvaluationTest, ENGINE020_S09_AKeptEvaluationThatCantBeReadIsReplaced) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    // Every kept file of lib, overwritten with other bytes.
    const std::string dir = jolt::ident::Hex(jolt::ident::HashBytes(std::string("lib@linux-amd64-gcc")));
    std::size_t overwritten = 0;
    for (const auto& root : ReadDirNames(jolt::keep::Store::DirOf(cache))) {
        const std::string of = Join(jolt::keep::Store::DirOf(cache), root, dir);
        for (const auto& f : ReadDirNames(of)) {
            WriteFile(Join(of, f), "other bytes");
            ++overwritten;
        }
    }
    ASSERT_EQ(overwritten, 1u);
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "its kept evaluation can't be read") << printed;
    EXPECT_TRUE(used("app")) << printed;
    run({"app"}, false);
    EXPECT_TRUE(used("lib")) << printed;
}

// Rule 5: a task instance whose jobs create jobs is evaluated in every
// build, and so is one that requires it.
TEST_F(KeptEvaluationTest, ENGINE020_ATaskInstanceWhoseJobsCreateJobsIsNotKept) {
    write("lib/jolt.build", "task lib {\n  cxx.sources = glob(\"src/*.cpp\")\n  cxx.modules = true\n  cxx.headers = [\"include/lib.h\"]\n  export headers {\n"
                            "    incpaths = [\"include\"]\n  }\n  use rule.cxx.library\n}\n");
    auto first = run({"app"}, false);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(used("lib")) << printed;
    EXPECT_FALSE(used("app")) << printed;
}

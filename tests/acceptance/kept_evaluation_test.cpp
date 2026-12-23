// End-to-end tests of kept evaluations (ENGINE-020, ADR-0025): a task
// instance is evaluated again only when something its evaluation read has
// changed, and a build with a kept evaluation is the build that evaluating
// gives.
#include "cache/local.hpp"
#include "engine/session.hpp"
#include "keep/store.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class KeptEvaluationTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;
    std::function<void(SessionOptions&)> with;  // the command's other options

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
        if (with) with(o);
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
    // The fingerprints of every task instance's jobs.
    static std::map<std::string, std::vector<std::string>> fingerprints(const SessionResult& r) {
        std::map<std::string, std::vector<std::string>> out;
        for (const auto& i : r.instances) out[i.name] = i.fingerprints;
        return out;
    }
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

// Rule 3: a glob is checked against the workspace index, which holds
// nothing of the directories discovery doesn't walk into (ENGINE-001): what
// a glob matches there is read from the disk.
TEST_F(KeptEvaluationTest, ENGINE020_AGlobIntoAHiddenDirectoryIsCheckedToo) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", "task lib {\n  cxx.sources = glob(\"**/*.cpp\")\n  cxx.headers = [\"include/lib.h\"]\n  export headers {\n    incpaths = "
                            "[\"include\"]\n  }\n  use rule.cxx.library\n}\n");
    write("lib/.gen/g.cpp", "int lib_g() { return 0; }\n");
    ASSERT_EQ(run({"app"}, true).exit_code, 0) << printed;
    auto same = run({"app"}, true);
    ASSERT_EQ(same.exit_code, 0) << errors(same) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    write("lib/.gen/new.cpp", "int lib_new() { return 0; }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("lib"), "glob(\"lib/**/*.cpp\") matches other files") << printed;
    EXPECT_EQ(executed(r, "lib@linux-amd64-gcc cxx.compile .gen/new.cpp"), 1u) << printed;
    // And in a directory the walk lists, below one more.
    write("lib/src/deep/more.cpp", "int lib_more() { return 0; }\n");
    auto deep = run({"app"}, true);
    ASSERT_EQ(deep.exit_code, 0) << errors(deep) << printed;
    EXPECT_EQ(why("lib"), "glob(\"lib/**/*.cpp\") matches other files") << printed;
    EXPECT_EQ(executed(deep, "lib@linux-amd64-gcc cxx.compile src/deep/more.cpp"), 1u) << printed;
    auto again = run({"app"}, true);
    EXPECT_TRUE(used("lib")) << printed;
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

// S10: the check (rule 10) evaluates a task instance whose kept evaluation
// is usable too, and fails naming the task instance and what differs.
TEST_F(KeptEvaluationTest, ENGINE020_S10_TheCheckFindsAKeptEvaluationThatDiffersFromEvaluating) {
    write("lib/jolt.build", lib("    defines  = [\"LIB_ONE\"]\n"));
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    // lib's kept evaluation, with another define: the file is its magic,
    // the build of Jolt, the evaluation and the hash of those.
    const std::string dir = jolt::ident::Hex(jolt::ident::HashBytes(std::string("lib@linux-amd64-gcc")));
    std::size_t changed = 0;
    for (const auto& root : ReadDirNames(jolt::keep::Store::DirOf(cache))) {
        const std::string of = Join(jolt::keep::Store::DirOf(cache), root, dir);
        for (const auto& f : ReadDirNames(of)) {
            std::string all = ReadFile(Join(of, f));
            ASSERT_GT(all.size(), 32u);
            std::string body = all.substr(0, all.size() - 32);
            auto at = body.find("LIB_ONE");
            ASSERT_NE(at, std::string::npos);
            for (; at != std::string::npos; at = body.find("LIB_ONE", at)) body.replace(at, 7, "LIB_TWO");
            const auto hash = jolt::ident::HashBytes(body);
            body.append(reinterpret_cast<const char*>(hash.data()), hash.size());
            WriteFile(Join(of, f), body);
            ++changed;
        }
    }
    ASSERT_EQ(changed, 1u);
    // Without the check, the kept evaluation is what the build uses.
    const std::string saved(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    auto plain = run({"app"}, false);
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"app"}, false);
    if (saved.empty()) gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    else gopp::os::Setenv("JOLT_CHECK_KEPT", saved);
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib@linux-amd64-gcc"), std::string::npos) << e;
    EXPECT_NE(e.find("defines of its artifact headers"), std::string::npos) << e;
    EXPECT_NE(e.find("LIB_TWO"), std::string::npos) << e;
    EXPECT_NE(e.find("LIB_ONE"), std::string::npos) << e;
}

// Rule 7: jolt clean's removal of the local cache removes kept evaluations,
// and rule 8: they count in the cache's size and are evicted with it.
TEST_F(KeptEvaluationTest, ENGINE020_KeptEvaluationsCountInTheCacheAndGoWithIt) {
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    auto opened = jolt::cache::LocalCache::Open(cache);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened));
    auto& lc = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
    std::uint64_t kept = 0;
    std::vector<std::string> files;
    std::function<void(const std::string&)> walk = [&](const std::string& d) {
        for (const auto& n : ReadDirNames(d)) {
            const std::string p = Join(d, n);
            auto [fi, err] = gopp::os::Stat(p);
            if (err) continue;
            if (fi->IsDir()) walk(p);
            else kept += static_cast<std::uint64_t>(fi->Size()), files.push_back(p);
        }
    };
    walk(jolt::keep::Store::DirOf(cache));
    ASSERT_GT(kept, 0u);
    const std::uint64_t size = lc.Size();
    // Without them the cache is that much smaller.
    const std::string aside = cache + ".kept";
    ASSERT_FALSE(gopp::os::Rename(jolt::keep::Store::DirOf(cache), aside));
    EXPECT_EQ(lc.Size(), size - kept);
    ASSERT_FALSE(gopp::os::Rename(aside, jolt::keep::Store::DirOf(cache)));
    // jolt clean's removal takes them.
    auto removed = lc.RemoveAll();
    EXPECT_GE(removed.freed, kept);
    for (const auto& f : files) EXPECT_TRUE(gopp::os::Stat(f).second) << f;
    // And the build after it evaluates, and keeps again.
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(used("lib")) << printed;
    run({"app"}, false);
    EXPECT_TRUE(used("lib")) << printed;
}

// Rule 2 a: a rule the evaluation looked up. A changed rules file
// evaluates the tasks that use a rule of it, and no other.
TEST_F(KeptEvaluationTest, ENGINE020_AChangedRulesFileEvaluatesTheTasksThatUseItsRules) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    auto say = [](const std::string& text) {
        return "rule say {\n  job {\n    outputs = [\"said.txt\"]\n    run     = [\"/bin/echo\", \"" + text + "\"]\n  }\n}\n";
    };
    write("rules/say.rules", say("one"));
    write("rules/other.rules", "rule other {\n  job {\n    outputs = [\"o.txt\"]\n    run     = [\"/bin/true\"]\n  }\n}\n");
    write("say/jolt.build", "task say {\n  use rule.say\n}\n");
    ASSERT_EQ(run({"say", "app"}, false).exit_code, 0) << printed;
    run({"say", "app"}, false);
    EXPECT_TRUE(used("say")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    // A rules file none of them uses.
    write("rules/other.rules", "rule other {\n  job {\n    outputs = [\"p.txt\"]\n    run     = [\"/bin/true\"]\n  }\n}\n");
    run({"say", "app"}, false);
    EXPECT_TRUE(used("say")) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    // The rules file of say's rule.
    write("rules/say.rules", say("two"));
    auto r = run({"say", "app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(why("say"), "the rule say it uses is another, or its rules file changed") << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    const auto* j = job(r, "say@linux-amd64-gcc", "job");
    ASSERT_NE(j, nullptr);
    // A rule that appears where there was none.
    write("say/jolt.build", "task say {\n  use rule.say\n}\n\ntask late {\n  use rule.later\n}\n");
    EXPECT_NE(run({"late"}, false).exit_code, 0);
    write("rules/later.rules", "rule later {\n  job {\n    outputs = [\"l.txt\"]\n    run     = [\"/bin/true\"]\n  }\n}\n");
    auto late = run({"late"}, false);
    EXPECT_EQ(late.exit_code, 0) << errors(late) << printed;
}

// Rule 2 h: the options of the command. --salt is no part of an
// evaluation: a salted build uses the kept evaluations, and its jobs get the
// fingerprints that evaluating gives them.
TEST_F(KeptEvaluationTest, ENGINE020_ASaltedBuildUsesKeptEvaluationsAndGetsTheSaltedFingerprints) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto plain = run({"app"}, true);
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    with = [](SessionOptions& o) { o.salt = "quarantine"; };
    auto salted = run({"app"}, true);
    ASSERT_EQ(salted.exit_code, 0) << errors(salted) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_GE(executed(salted, "cxx.compile"), 2u) << printed;
    EXPECT_NE(fingerprints(salted), fingerprints(plain));
    auto evaluated = run({"app"}, true, /*evaluate=*/true);
    ASSERT_EQ(evaluated.exit_code, 0) << errors(evaluated) << printed;
    EXPECT_EQ(fingerprints(evaluated), fingerprints(salted));
    EXPECT_EQ(executed(evaluated, "cxx.compile"), 0u) << printed;
}

// --force: the forced task instance's jobs run again, from its kept
// evaluation.
TEST_F(KeptEvaluationTest, ENGINE020_AForcedBuildUsesKeptEvaluationsAndRunsTheJobsAgain) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto plain = run({"app"}, true);
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    with = [](SessionOptions& o) { o.force = true; };
    auto forced = run({"app"}, true);
    ASSERT_EQ(forced.exit_code, 0) << errors(forced) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_GE(executed(forced, "app@linux-amd64-gcc"), 2u) << printed;  // its compile and its link
    EXPECT_EQ(executed(forced, "lib@linux-amd64-gcc"), 0u) << printed;
    EXPECT_NE(fingerprints(forced).at("app@linux-amd64-gcc"), fingerprints(plain).at("app@linux-amd64-gcc"));
    EXPECT_EQ(fingerprints(forced).at("lib@linux-amd64-gcc"), fingerprints(plain).at("lib@linux-amd64-gcc"));
}

// -d: another default of a parameter is another task instance's
// evaluation, and the build is the one that evaluating gives.
TEST_F(KeptEvaluationTest, ENGINE020_AnotherDefaultOfAParameterIsEvaluated) {
    write("app/jolt.build", R"(task app {
  param flavor: string = "plain"
  requires    = [lib]
  cxx.sources = ["main.cpp"]
  cxx.defines = ["FLAVOR_${flavor}"]
  use rule.cxx.executable
}
)");
    ASSERT_EQ(run({"app"}, false).exit_code, 0) << printed;
    auto plain = run({"app"}, false);
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_EQ(strings(job(plain, "app@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"FLAVOR_plain"}));
    with = [](SessionOptions& o) { o.defaults = {{"-d", "app:flavor=spicy"}}; };
    auto spicy = run({"app"}, false);
    ASSERT_EQ(spicy.exit_code, 0) << errors(spicy) << printed;
    EXPECT_FALSE(used("app:flavor=spicy")) << printed;
    EXPECT_TRUE(used("lib")) << printed;
    EXPECT_EQ(strings(job(spicy, "app:flavor=spicy@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"FLAVOR_spicy"}));
    auto again = run({"app"}, false);
    EXPECT_TRUE(used("app:flavor=spicy")) << printed;
    EXPECT_EQ(strings(job(again, "app:flavor=spicy@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"FLAVOR_spicy"}));
    with = nullptr;
    auto back = run({"app"}, false);
    EXPECT_TRUE(used("app")) << printed;
    EXPECT_EQ(strings(job(back, "app@linux-amd64-gcc", "cxx.compile"), "defines"), (V{"FLAVOR_plain"}));
}

// Rule 2 f: a program that is replaced where it is. An evaluation holds
// no program's content, so the kept evaluation is used, and the job that
// runs the program gets another fingerprint and runs again.
TEST_F(KeptEvaluationTest, ENGINE020_AProgramReplacedWhereItIsRunsItsJobsAgainFromTheKeptEvaluation) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto [sh, lerr] = gopp::os::exec::LookPath("sh");
    if (lerr) GTEST_SKIP() << "no sh on PATH";
    auto [real, rerr] = gopp::filepath::EvalSymlinks(sh);
    ASSERT_FALSE(rerr);
    const std::string bin = Join(Dir(ws), "bin");
    MkdirAll(bin);
    ASSERT_TRUE(CopyFile(real.str(), Join(bin, "jtsh")));
    ASSERT_TRUE(Chmod(Join(bin, "jtsh"), 0755));
    const std::string savedPath(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", bin + ":" + savedPath);
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/say.rules", "host jtsh {\n}\n\nrule say {\n  use host.jtsh\n  job {\n    outputs = [\"said.txt\"]\n"
                             "    run     = [\"${host.jtsh}\", \"-c\", \"echo said > ${out}/said.txt\"]\n  }\n  export said {\n    files = outputs(\".txt\")\n  }\n}\n");
    write("say/jolt.build", "task say {\n  use rule.say\n}\n");
    auto first = run({"say"}, true);
    gopp::os::Setenv("PATH", savedPath);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_EQ(executed(first, "say@"), 1u) << printed;
    gopp::os::Setenv("PATH", bin + ":" + savedPath);
    auto second = run({"say"}, true);
    EXPECT_TRUE(used("say")) << printed;
    EXPECT_EQ(executed(second, "say@"), 0u) << printed;
    // The same program with a byte more, at the same path.
    WriteFile(Join(bin, "jtsh"), ReadFile(Join(bin, "jtsh")) + std::string(1, '\0'), 0755);
    auto third = run({"say"}, true);
    gopp::os::Setenv("PATH", savedPath);
    ASSERT_EQ(third.exit_code, 0) << errors(third) << printed;
    EXPECT_TRUE(used("say")) << printed;
    EXPECT_EQ(executed(third, "say@"), 1u) << printed;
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

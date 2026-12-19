// One job per file that an earlier job of a rule writes into an output
// directory, with for each f in outputs("<dir>/<pattern>") (DSL-031).
// Through the build session on a real workspace whose jobs run in
// sandboxes; the test program's helper stands in for a test program that
// lists its suites into one file each (split), for the suites' runs (copy)
// and for a merge of their reports.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// The Background's rule.suites.run: the listing job writes one file per
// suite into suites/ (line 7 of the rule is its inputs), and the for each
// (line 11) declares a job per file (line 12, its inputs on line 13) that
// writes the suite's report, <suite>.xml. body goes in the for each's body
// after that job, from line 17. With merge, a job with after_failure =
// true reads every report and writes merged.xml.
struct RuleText {
    std::string inputs = "[f]";     // the created job's inputs
    std::string body;               // more of the for each's body
    std::string pattern = "suites/*.txt";
    bool merge = false;
    std::string reportFiles = "outputs(\".xml\")";
};

std::string suitesRule(const RuleText& t) {
    std::string s = R"(rule suites.run {
  param listing: path
  param status: string = "0"
  use host.jolttest

  job {
    inputs  = [listing]
    outputs = ["suites/"]
    run     = ["${host.jolttest}", "__jolt-test", "split", "--exit", status, listing, "${out}/suites"]
  }
  for each f in outputs(")" + t.pattern + R"(") {
    job {
      inputs  = )" + t.inputs + R"(
      outputs = ["${f.stem}.xml"]
      run     = ["${host.jolttest}", "__jolt-test", "copy", f, "${out}/${f.stem}.xml"]
    }
)" + t.body + R"(  }
)";
    if (t.merge) {
        s += R"(  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = ["merged.xml"]
    run           = ["${host.jolttest}", "__jolt-test", "merge", "${out}/merged.xml"] + outputs(".xml")
  }
)";
    }
    s += "  export report {\n    files: list<path> = " + t.reportFiles + "\n  }\n}\n";
    return s;
}

class ForEachOutputsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    gopp::sync::Mutex printedMu;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        jolt::testing::HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "for-each-outputs-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/hosts.rules", "host jolttest\n");
        rule(RuleText{});
        write("tests/suites.list", "Parser=parse_empty,parse_long\nLexer=lex_number\n");
        unittests("");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void rule(const RuleText& t) { write("build/rules/suites.rules", suitesRule(t)); }
    void unittests(const std::string& lines) {
        write("tests/jolt.build", "task unittests {\n  use rule.suites.run {\n    listing = \"suites.list\"\n" + lines + "  }\n}\n");
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt", "out", "linux-amd64-gcc", rel); }
    std::string shown() {
        std::lock_guard g(printedMu);
        return printed;
    }
    static std::string job(const std::string& output) { return "unittests@linux-amd64-gcc job " + output; }
    static bool ran(const SessionResult& r, const std::string& output) {
        return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "job" && j.name == job(output); });
    }
    static const JobInfo* executed(const SessionResult& r, const std::string& output) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == job(output)) return &j;
        }
        return nullptr;
    }

    SessionResult run(std::vector<std::string> requests) {
        {
            std::lock_guard g(printedMu);
            printed.clear();
        }
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) {
            std::lock_guard g(printedMu);
            printed += s;
        };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s + r.summary + "\n";
    }
    static bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
};

}  // namespace

TEST_F(ForEachOutputsTest, DSL031_S01_OneJobIsCreatedPerListedFile) {
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    const JobInfo* listing = executed(r, "suites/");
    ASSERT_NE(listing, nullptr) << shown();
    for (const char* suite : {"Lexer", "Parser"}) {
        const JobInfo* j = executed(r, std::string(suite) + ".xml");
        ASSERT_NE(j, nullptr) << suite << "\n" << shown();
        EXPECT_GT(j->started, listing->finished) << suite << " ran before the listing ended";
    }
    EXPECT_EQ(ReadFile(out("unittests/report/Lexer.xml")), "lex_number\n");
    EXPECT_EQ(ReadFile(out("unittests/report/Parser.xml")), "parse_empty\nparse_long\n");
}

TEST_F(ForEachOutputsTest, DSL031_S02_ACachedListingCreatesTheSameJobsWithoutRunning) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << shown();
    RemoveAll(Join(ws, ".jolt", "out"));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    EXPECT_FALSE(ran(r, "suites/")) << shown();
    EXPECT_FALSE(ran(r, "Lexer.xml")) << shown();
    EXPECT_FALSE(ran(r, "Parser.xml")) << shown();
    // Their artifacts are placed from the cache.
    EXPECT_EQ(ReadFile(out("unittests/report/Parser.xml")), "parse_empty\nparse_long\n");
    EXPECT_EQ(ReadFile(out("unittests/report/Lexer.xml")), "lex_number\n");
}

TEST_F(ForEachOutputsTest, DSL031_S03_AChangedSuiteRerunsOnlyItsJob) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << shown();
    write("tests/suites.list", "Parser=parse_empty,parse_long,parse_nested\nLexer=lex_number\n");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    EXPECT_TRUE(ran(r, "suites/")) << shown();
    EXPECT_TRUE(ran(r, "Parser.xml")) << shown();
    EXPECT_FALSE(ran(r, "Lexer.xml")) << "its file is the same\n" << shown();
    EXPECT_EQ(ReadFile(out("unittests/report/Parser.xml")), "parse_empty\nparse_long\nparse_nested\n");
}

TEST_F(ForEachOutputsTest, DSL031_S04_AFailedListingCreatesNothing) {
    unittests("    status  = \"1\"\n");
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const JobInfo* listing = executed(r, "suites/");
    ASSERT_NE(listing, nullptr) << errors(r) << shown();
    EXPECT_EQ(listing->state, State::failed) << shown();
    EXPECT_TRUE(contains(errors(r), job("suites/"))) << errors(r);
    for (const auto& j : r.jobs) {
        EXPECT_FALSE(contains(j.name, ".xml")) << j.name << " was created";
    }
}

TEST_F(ForEachOutputsTest, DSL031_S05_APatternOutsideAForEachIsAnError) {
    // Line 7: the listing job's inputs.
    std::string text = suitesRule(RuleText{});
    const std::string line7 = "    inputs  = [listing]\n";
    ASSERT_EQ(text.find(line7), text.find("    inputs"));
    text.replace(text.find(line7), line7.size(), "    inputs  = [listing] + outputs(\"suites/*.txt\")\n");
    write("build/rules/suites.rules", text);
    auto r = run({"unittests"});
    EXPECT_NE(r.exit_code, 0) << shown();
    EXPECT_TRUE(contains(errors(r), "build/rules/suites.rules:7:")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "for each")) << errors(r);
    EXPECT_FALSE(ran(r, "suites/")) << shown();
}

TEST_F(ForEachOutputsTest, DSL031_S06_AnExportInsideTheCreatedBlockIsAnError) {
    // Line 17: the export block after the for each's job.
    RuleText t;
    t.body = "    export more {\n      files = [f]\n    }\n";
    rule(t);
    auto r = run({"unittests"});
    EXPECT_NE(r.exit_code, 0) << shown();
    EXPECT_TRUE(contains(errors(r), "build/rules/suites.rules:17:")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "an export block")) << errors(r);
    EXPECT_FALSE(ran(r, "suites/")) << "it fails when evaluated, before the listing runs\n" << shown();
}

TEST_F(ForEachOutputsTest, DSL031_S07_AFileNameOutsideTheAllowedCharactersFailsTheListing) {
    write("tests/suites.list", "Parser Tests=parse_empty\nLexer=lex_number\n");
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    EXPECT_TRUE(contains(errors(r), "\"suites/Parser Tests.txt\"")) << errors(r);
    EXPECT_TRUE(contains(errors(r), job("suites/"))) << errors(r);
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name == job("suites/")) {
            EXPECT_EQ(j.state, State::failed);
        }
        EXPECT_FALSE(contains(j.name, ".xml")) << j.name << " was created";
    }
}

TEST_F(ForEachOutputsTest, DSL031_S08_AMergeJobWaitsForTheCreatedJobs) {
    RuleText t;
    t.merge = true;
    t.reportFiles = "outputs(\"merged.xml\")";
    rule(t);
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    const JobInfo* merge = executed(r, "merged.xml");
    ASSERT_NE(merge, nullptr) << shown();
    for (const char* suite : {"Lexer", "Parser"}) {
        const JobInfo* j = executed(r, std::string(suite) + ".xml");
        ASSERT_NE(j, nullptr) << suite << "\n" << shown();
        EXPECT_GT(merge->started, j->finished) << "the merge ran before " << suite;
    }
    const std::string merged = ReadFile(out("unittests/report/merged.xml"));
    for (const char* c : {"parse_empty", "parse_long", "lex_number"}) EXPECT_TRUE(contains(merged, c)) << c << "\n" << merged;
    EXPECT_FALSE(contains(merged, "absent")) << merged;
}

TEST_F(ForEachOutputsTest, DSL031_S09_ACreatedJobsOutputCanBeRequested) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << shown();
    auto r = run({"unittests:Parser.xml"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << shown();
    EXPECT_FALSE(ran(r, "Parser.xml")) << "a cache hit\n" << shown();
    EXPECT_FALSE(ran(r, "suites/")) << shown();
    EXPECT_TRUE(contains(shown(), job("Parser.xml"))) << "its hit is shown\n" << shown();
    EXPECT_FALSE(contains(shown(), job("Lexer.xml"))) << "only the job of Parser.txt is needed\n" << shown();
}

TEST_F(ForEachOutputsTest, DSL031_S11_APatternThatDoesntStartWithAnOutputDirectoryIsAnError) {
    RuleText t;
    t.pattern = "*.txt";
    rule(t);
    auto r = run({"unittests"});
    EXPECT_NE(r.exit_code, 0) << shown();
    EXPECT_TRUE(contains(errors(r), "build/rules/suites.rules:11:")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "\"*.txt\"")) << errors(r);
    EXPECT_TRUE(contains(errors(r), "must start with an output directory")) << errors(r);
}

// Rule 7: an error in the body names its location, the creating job and
// the file.
TEST_F(ForEachOutputsTest, DSL031_Rule7_AnErrorInTheBodyNamesTheLocationTheCreatingJobAndTheFile) {
    RuleText t;
    t.inputs = "[f, 3]";
    rule(t);
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const std::string e = errors(r);
    EXPECT_TRUE(contains(e, "build/rules/suites.rules:13:")) << e;
    EXPECT_TRUE(contains(e, job("suites/"))) << e;
    EXPECT_TRUE(contains(e, "\"suites/Lexer.txt\"")) << e;
}

// Rule 9: a created job that declares an output another job of the task
// instance declares fails the build, naming both jobs' locations.
TEST_F(ForEachOutputsTest, DSL031_Rule9_TwoJobsThatDeclareTheSameOutputFailTheBuild) {
    RuleText t;
    t.body = "    job {\n      outputs = [\"same.txt\"]\n      run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/same.txt\", \"x\"]\n    }\n";
    rule(t);
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const std::string e = errors(r);
    EXPECT_TRUE(contains(e, "\"same.txt\"")) << e;
    EXPECT_TRUE(contains(e, "build/rules/suites.rules:17:")) << e;
}

// Rule 9, for two declared jobs (the user's decision of 2026-12-19): a job
// after the for each that declares the listing job's output fails the
// build before any job runs, naming the output and both jobs' locations.
TEST_F(ForEachOutputsTest, DSL031_Rule9_TwoDeclaredJobsThatDeclareTheSameOutputFailTheBuild) {
    std::string text = suitesRule(RuleText{});
    const std::string exportLine = "  export report {";
    ASSERT_NE(text.find(exportLine), std::string::npos);
    // Line 18: a second job whose output is the listing job's (line 6).
    text.insert(text.find(exportLine), "  job {\n    outputs = [\"suites/\"]\n    run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/x\", \"x\"]\n  }\n");
    write("build/rules/suites.rules", text);
    auto r = run({"unittests"});
    EXPECT_EQ(r.exit_code, 1) << errors(r) << shown();
    const std::string e = errors(r);
    EXPECT_TRUE(contains(e, "both declare the output \"suites/\"")) << e;
    EXPECT_TRUE(contains(e, "build/rules/suites.rules:6:")) << e;
    EXPECT_TRUE(contains(e, "build/rules/suites.rules:18:")) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name << " ran";
}

// Rule 11: jolt inspect -v marks the listing job as creating jobs when it
// runs, and once it is in the local cache follows it with the jobs it
// creates, each marked as created by it (ENGINE-009 rule 16).
TEST_F(ForEachOutputsTest, DSL031_Rule11_InspectListsTheJobsACachedListingCreates) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    const std::string listing = job("suites/");
    auto before = InspectTask(o, "unittests", InspectLevel::jobs);
    ASSERT_EQ(before.exit_code, 0) << (before.errors.empty() ? std::string() : before.errors.front());
    bool found = false;
    for (const auto& j : before.inspection->jobs) {
        EXPECT_FALSE(j.created_by) << j.name;
        if (j.name == listing) {
            found = true;
            EXPECT_TRUE(j.creates_when_run);
        }
    }
    EXPECT_TRUE(found);
    auto built = run({"unittests"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << shown();
    auto r = InspectTask(o, "unittests", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    std::vector<std::string> created;
    for (const auto& j : r.inspection->jobs) {
        if (j.name == listing) {
            EXPECT_FALSE(j.creates_when_run);
        }
        if (j.created_by) {
            EXPECT_EQ(*j.created_by, listing) << j.name;
            created.push_back(j.name);
        }
    }
    std::sort(created.begin(), created.end());
    EXPECT_EQ(created, (std::vector<std::string>{job("Lexer.xml"), job("Parser.xml")}));
}

// ENGINE-006 rule 14: a job that gave its CPUs back counts as succeeded
// while it goes on, and as failed from when what it does then fails: here
// the listing job, whose for each's body has an error (rule 7), fails when
// it creates its jobs, after giving its CPU back. It is held there
// (SessionOptions::cpus_given_back) until a status has counted it.
TEST_F(ForEachOutputsTest, ENGINE006_Rule14_AJobThatFailsAfterGivingItsCpusBackCountsAsFailed) {
    RuleText t;
    t.inputs = "[f, 3]";
    rule(t);
    gopp::sync::Mutex mu;
    std::vector<BuildStatus> seen;
    std::optional<BuildStatus> held;  // while the listing job is held
    bool holding = false;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"unittests"};
    o.cache_dir = cache;
    o.status = [&](const BuildStatus& s) {
        std::lock_guard g(mu);
        seen.push_back(s);
        if (holding && !held) held = s;
    };
    o.cpus_given_back = [&](const std::string& name, bool) {
        if (name != job("suites/")) return;
        {
            std::lock_guard g(mu);
            holding = true;
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;) {
            {
                std::lock_guard g(mu);
                if (held) break;
            }
            if (std::chrono::steady_clock::now() > deadline) break;
            gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
        std::lock_guard g(mu);
        holding = false;
    };
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    const JobInfo* listing = executed(r, "suites/");
    ASSERT_NE(listing, nullptr) << errors(r);
    EXPECT_EQ(listing->state, State::failed);
    std::lock_guard g(mu);
    ASSERT_TRUE(held.has_value()) << "no status while the listing job was held";
    ASSERT_FALSE(seen.empty());
    const BuildStatus& last = seen.back();
    std::string all;
    for (const auto& s : seen) all += std::format("[{} run {} wait {} ok {} failed] ", s.running, s.waiting, s.succeeded, s.failed);
    // Held: succeeded, not running, not failed yet.
    EXPECT_EQ(held->running, 0u) << all;
    EXPECT_EQ(held->failed, 0u) << all;
    EXPECT_GE(held->succeeded, 1u) << all;
    // Then failed, and no more succeeded.
    EXPECT_EQ(last.failed, 1u) << all;
    EXPECT_EQ(last.succeeded + 1, held->succeeded) << all;
}

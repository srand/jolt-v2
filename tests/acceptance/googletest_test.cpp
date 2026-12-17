// End-to-end tests of rule.googletest.run (CXX-007) and of its parallel
// mode (CXX-008): a real googletest program, lib.tests, built with
// rule.cxx.executable against googletest as a system library (DSL-018) and
// the shared library lib, run by the task unittests.
#include "acceptance/compose.hpp"
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <gtest/gtest.h>

#include <regex>

#include <algorithm>
#include <cstdlib>
#include <sstream>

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

// The Background of CXX-007.
const char* unittests7 = R"(task unittests {
  param filter: string = "*"
  requires = [lib, lib.tests]
  use rule.googletest.run { filter = filter }
}
)";

// The Background of CXX-008.
const char* unittests8 = R"(task unittests {
  param filter: string = "*"
  param parallel: bool = false
  requires = [lib.tests]
  use rule.googletest.run {
    filter   = filter
    parallel = parallel
  }
}
)";

// The tests of lib.tests; extra goes into each test, and main gets
// mainExtra before googletest starts.
std::string testsSource(const std::string& nested = "true", const std::string& extra = "", const std::string& mainExtra = "") {
    return R"(#include <gtest/gtest.h>
#include <chrono>
#include <csignal>
#include <cstring>
)"
           // The project's test program sleeps with std::this_thread (in
           // the test data, not Jolt's code: ADR-0021's check reads include
           // lines at a line's start).
           "#include <thread>\n"
           R"(#include "lib.h"
TEST(Parser, Empty) {
  )" + extra + R"(
  EXPECT_EQ(lib(), 1);
}
TEST(Parser, Nested) {
  )" + extra + R"(
  EXPECT_TRUE()" + nested + R"();
}
TEST(Lexer, Numbers) {
  )" + extra + R"(
}
TEST(Lexer, DISABLED_Unicode) {
}
int main(int argc, char** argv) {
  )" + mainExtra + R"(
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
)";
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

std::size_t count(const std::string& s, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1)) ++n;
    return n;
}

class GoogletestTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "googletest-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
        write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.shared  = true
  cxx.sources = ["lib.cpp"]
  cxx.headers = ["lib.h"]
  export headers { incpaths = ["."] }
}

task lib.tests {
  use rule.cxx.executable
  requires    = [lib, syslib.googletest]
  cxx.sources = ["tests.cpp"]
}
)");
        write("lib/lib.h", "#pragma once\nint lib();\n");
        write("lib/lib.cpp", "#include \"lib.h\"\nint lib() { return 1; }\n");
        write("lib/tests.cpp", testsSource());
        write("tests/jolt.build", unittests7);
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }

    SessionResult run(std::vector<std::string> requests, bool keepGoing = false, bool force = false, std::optional<int> cpus = std::nullopt) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.keep_going = keepGoing;
        o.force = force;
        if (cpus) {
            o.cpus = cpus;
            o.cpu_slots_dir = Join(base, "cpus");
        }
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* unittests(const SessionResult& r) {
        for (const auto& i : r.instances) {
            if (i.task == "unittests") return &i;
        }
        return nullptr;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        const InstanceInfo* i = unittests(r);
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
        return out;
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
    // The executed jobs whose names end with suffix: those that ran a
    // command, or merged reports.
    static std::vector<const JobInfo*> ran(const SessionResult& r, const std::string& suffix) {
        std::vector<const JobInfo*> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.ends_with(suffix)) out.push_back(&j);
        }
        return out;
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(" " + kind + " ") != std::string::npos) ++n;
        }
        return n;
    }
    // The report artifact's directory of the unittests instance.
    std::string reportDir(const SessionResult& r) const {
        const InstanceInfo* i = unittests(r);
        std::string dir = Join(ws, ".jolt/out/linux-amd64-gcc");
        for (const auto& name : ReadDirNames(dir)) {
            if (name.starts_with("unittests")) return Join(dir, name, "report");
        }
        return i ? Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report") : std::string();
    }
    static std::vector<std::string> files(const std::string& dir) {
        std::vector<std::string> out = ReadDirNames(dir);
        std::sort(out.begin(), out.end());
        return out;
    }
    // The test cases a JUnit report holds, as Suite.Name.
    static std::vector<std::string> testCases(const std::string& xml) {
        std::vector<std::string> out;
        std::string suite;
        for (std::size_t at = 0; (at = xml.find('<', at)) != std::string::npos; ++at) {
            auto attr = [&](const std::string& name) {
                std::size_t end = xml.find('>', at);
                std::size_t a = xml.find(" " + name + "=\"", at);
                if (a == std::string::npos || a > end) return std::string();
                a += name.size() + 3;
                return xml.substr(a, xml.find('"', a) - a);
            };
            if (xml.compare(at, 11, "<testsuite ") == 0) suite = attr("name");
            if (xml.compare(at, 10, "<testcase ") == 0) out.push_back(suite + "." + attr("name"));
        }
        return out;
    }
};

}  // namespace

// ---- CXX-007

TEST_F(GoogletestTest, CXX007_S01_TheTaskRunsTheProgramsItRequiresAndPublishesTheirReports) {
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u) << "one job for lib.tests, none for lib";
    EXPECT_TRUE(runs[0]->fields.at("program").producer.starts_with("lib.tests@")) << runs[0]->fields.at("program").String();
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 1u);
    EXPECT_EQ(files(reportDir(r)), std::vector<std::string>{"lib.tests.xml"});
    // lib is a shared library: the program found it beside itself.
    EXPECT_EQ(testCases(readFile(Join(reportDir(r), "lib.tests.xml"))),
              (std::vector<std::string>{"Parser.Empty", "Parser.Nested", "Lexer.Numbers", "Lexer.DISABLED_Unicode"}));
    EXPECT_NE(readFile(Join(reportDir(r), "lib.tests.xml")).find("tests=\"4\" failures=\"0\" disabled=\"1\""), std::string::npos)
        << "all 3 tests ran, and the disabled one didn't";
}

TEST_F(GoogletestTest, CXX007_S02_AParamForwardedFromTheCommandLineSelectsTheTests) {
    auto r = run({"unittests:filter=Parser*"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_NE(args(*runs[0]).find("--gtest_filter=Parser*"), std::string::npos) << args(*runs[0]);
    EXPECT_EQ(testCases(readFile(Join(reportDir(r), "lib.tests.xml"))), (std::vector<std::string>{"Parser.Empty", "Parser.Nested"}));
}

// The task's param filter reaches the rule's param filter through the
// right side of the use block, which reads the task body (DSL-008).
TEST_F(GoogletestTest, DSL008_S31_TheRightSideOfAUseBlockReadsTheTaskBody) {
    write("tests/jolt.build", unittests7);
    auto r = run({"unittests:filter=DSL001*"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(runs[0]->fields.at("filter").Plain(), "DSL001*");
    EXPECT_NE(args(*runs[0]).find("--gtest_filter=DSL001*"), std::string::npos) << args(*runs[0]);
}

TEST_F(GoogletestTest, CXX007_S03_AFailedTestFailsTheBuildAndIsNamedInTheError) {
    write("lib/tests.cpp", testsSource("false"));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("unittests"), std::string::npos) << e;
    EXPECT_NE(e.find("lib.tests"), std::string::npos) << e;
    EXPECT_NE(e.find("failed: Parser.Nested"), std::string::npos) << e;
    // Its line, followed by the program's output.
    std::size_t line = printed.find("failed unittests");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find(" googletest.run lib.tests.xml", line), std::string::npos) << printed;
    EXPECT_NE(printed.find("[  FAILED  ] Parser.Nested", line), std::string::npos) << printed;
    EXPECT_FALSE(Exists(Join(reportDir(r), "lib.tests.xml")));
}

TEST_F(GoogletestTest, CXX007_S04_AProgramThatCrashesWithoutAReportIsReportedWithItsSignal) {
    write("lib/tests.cpp", testsSource("true", "", "if (argc > 1) std::raise(SIGSEGV);"));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("\"lib.tests\" wrote no report: it was killed by SIGSEGV"), std::string::npos) << e;
}

TEST_F(GoogletestTest, CXX007_S05_APassingRunWithTheSameProgramAndOptionsIsFoundInTheCache) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_EQ(ranOfKind(first, "googletest.run"), 1u);
    auto again = run({"unittests"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.run"), 0u) << "the program doesn't run";
    EXPECT_EQ(printed.find("googletest.run"), std::string::npos) << printed;
    EXPECT_EQ(files(reportDir(again)), std::vector<std::string>{"lib.tests.xml"});
}

TEST_F(GoogletestTest, CXX007_S06_ChangingAnOptionRunsTheProgramAgain) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto again = run({"unittests:filter=Lexer*"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.run"), 1u);
    EXPECT_EQ(testCases(readFile(Join(reportDir(again), "lib.tests.xml"))), (std::vector<std::string>{"Lexer.Numbers", "Lexer.DISABLED_Unicode"}));
    EXPECT_NE(readFile(Join(reportDir(again), "lib.tests.xml")).find("tests=\"2\" failures=\"0\" disabled=\"1\""), std::string::npos)
        << "only Lexer.Numbers ran";
}

TEST_F(GoogletestTest, CXX007_S07_TheRecipeSetsGoogletestsOptions) {
    write("tests/jolt.build", R"(task unittests {
  param filter: string = "*"
  requires = [lib, lib.tests]
  use rule.googletest.run {
    filter  = filter
    shuffle = true
    seed    = 42
    repeat  = 3
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u);
    std::string a = args(*runs[0]);
    for (const char* opt : {" --gtest_shuffle", " --gtest_random_seed=42", " --gtest_repeat=3"}) EXPECT_NE(a.find(opt), std::string::npos) << a;
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 1u);
}

TEST_F(GoogletestTest, CXX007_S08_AnOptionOutsideGoogletestsRangeIsAnEvaluationError) {
    write("tests/jolt.build", R"(task unittests {
  param filter: string = "*"
  requires = [lib, lib.tests]
  use rule.googletest.run {
    filter = filter
    repeat = 0
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("tests/jolt.build:6:"), std::string::npos) << e;
    EXPECT_NE(e.find("repeat (googletest.repeat) is 0, outside googletest's range: at least 1"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 0u);
}

TEST_F(GoogletestTest, CXX007_S09_ARunnerThatRequiresNoProgramIsAnEvaluationError) {
    write("tests/jolt.build", R"(task unittests {
  param filter: string = "*"
  requires = [lib]
  use rule.googletest.run { filter = filter }
}
)");
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("tests/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("the task \"unittests\" uses rule.googletest.run but requires no task with a program to run"), std::string::npos) << e;
}

// CXX-007-S11: a task runs a googletest program it builds itself, setting
// program from the result of an earlier use line: one googletest.run job
// runs the program the task's link job produces, after that job, and the
// report artifact holds <task>.xml.
TEST_F(GoogletestTest, CXX007_S11_ATaskRunsAGoogletestProgramItBuildsItself) {
    write("tests/jolt.build", R"(task selftest {
  exe = use rule.cxx.executable { sources = ["test.cpp"] }
  use rule.googletest.run { program = [exe.program] }
  requires = [syslib.googletest]
}
)");
    write("tests/test.cpp", "#include <gtest/gtest.h>\nTEST(Self, Works) { EXPECT_EQ(1, 1); }\nint main(int argc, char** argv) {\n"
                            "  ::testing::InitGoogleTest(&argc, argv);\n  return RUN_ALL_TESTS();\n}\n");
    auto r = run({"selftest"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "selftest@linux-amd64-gcc";
    const InstanceInfo* self = nullptr;
    for (const auto& i : r.instances) {
        if (i.name == inst) self = &i;
    }
    ASSERT_NE(self, nullptr);
    const jolt::dsl::DeclaredJob *link = nullptr, *test = nullptr;
    std::size_t tests = 0;
    for (const auto& j : self->jobs) {
        if (j.kind == "cxx.link") link = &j;
        if (j.kind == "googletest.run") {
            test = &j;
            ++tests;
        }
    }
    ASSERT_NE(link, nullptr);
    ASSERT_EQ(tests, 1u);
    EXPECT_EQ(test->fields.at("program").producer, link->id) << test->fields.at("program").String();
    auto linked = ran(r, "cxx.link selftest"), runs = ran(r, "googletest.run selftest.xml");
    ASSERT_EQ(linked.size(), 1u) << printed;
    ASSERT_EQ(runs.size(), 1u) << printed;
    EXPECT_LT(linked[0]->finished, runs[0]->started) << printed;
    const std::string report = Join(ws, ".jolt/out/linux-amd64-gcc/selftest/report");
    EXPECT_EQ(files(report), std::vector<std::string>{"selftest.xml"});
    EXPECT_EQ(testCases(readFile(Join(report, "selftest.xml"))), std::vector<std::string>{"Self.Works"});
    // Built and run again with nothing changed: found in the cache.
    r = run({"selftest"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "cxx.link"), 0u) << printed;
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 0u) << printed;
}

// DSL-008-S51, googletest.run: rule.googletest.run provides report, its
// report files; a later use line reads one through a path param, after the
// googletest.run job.
TEST_F(GoogletestTest, DSL008_S51_GoogletestReportFeedsALaterRuleOfTheSameTask) {
    HelperOnPath();  // host jolttest
    write("build/rules/read.rules", std::string("host jolttest\n\n") + readRules);
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  out = use rule.googletest.run
  use rule.test.copy { file = out.report[0] }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run"), copies = jobs(r, "job");
    ASSERT_EQ(runs.size(), 1u);
    ASSERT_EQ(copies.size(), 1u);
    bool reads = false;
    for (const auto& in : copies[0]->inputs) reads = reads || in.producer == runs[0]->id;
    EXPECT_TRUE(reads);
    auto run1 = ran(r, "googletest.run lib.tests.xml"), copy = ran(r, "job copy");
    ASSERT_EQ(run1.size(), 1u) << printed;
    ASSERT_EQ(copy.size(), 1u) << printed;
    EXPECT_LT(run1[0]->finished, copy[0]->started) << printed;
    const std::string report = readFile(Join(reportDir(r), "lib.tests.xml"));
    ASSERT_FALSE(report.empty());
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/copied/copy")), report);
}

// The test Shell.Runs of lib.tests runs sh, found on its PATH, and checks
// that it ran.
const char* shellTest = R"(
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
TEST(Shell, Runs) {
  char sh[] = "sh", c[] = "-c", cmd[] = "exit 7";
  char* argv[] = {sh, c, cmd, nullptr};
  pid_t pid = 0;
  int err = posix_spawnp(&pid, "sh", nullptr, nullptr, argv, environ);
  ASSERT_EQ(err, 0) << "can't run sh: " << std::strerror(err);
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 7) << status;
}
)";

TEST_F(GoogletestTest, CXX007_S10_AProgramRunsAHostProgramTheTaskGrantsInItsUseBlock) {
    write("build/rules/hosts.rules", "host sh\n");
    write("lib/tests.cpp", testsSource() + shellTest);
    write("tests/jolt.build", R"(task unittests {
  param filter: string = "*"
  requires = [lib, lib.tests]
  use rule.googletest.run {
    use host.sh
    filter = filter
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(runs[0]->hosts, std::vector<std::string>{"sh"}) << "its identity is part of the job's fingerprint (DSL-015)";
    auto cases = testCases(readFile(Join(reportDir(r), "lib.tests.xml")));
    EXPECT_NE(std::find(cases.begin(), cases.end(), "Shell.Runs"), cases.end());

    // Without use host.sh, sh isn't in the sandbox.
    write("tests/jolt.build", unittests7);
    auto without = run({"unittests"});
    ASSERT_EQ(without.exit_code, 1) << printed;
    auto runsWithout = jobs(without, "googletest.run");
    ASSERT_EQ(runsWithout.size(), 1u);
    EXPECT_TRUE(runsWithout[0]->hosts.empty());
    EXPECT_NE(errors(without).find("a test of \"lib.tests\" failed: Shell.Runs"), std::string::npos) << errors(without);
    EXPECT_NE(printed.find("can't run sh"), std::string::npos) << printed;
}

// DSL-015 S10: the task grants sh to the jobs of rule.googletest.run only;
// the compile jobs of its rule.cxx.library don't get it.
TEST_F(GoogletestTest, DSL015_S10_ATaskGrantsAHostProgramToOneRulesJobsInItsUseBlock) {
    write("build/rules/hosts.rules", "host sh\n");
    write("lib/tests.cpp", testsSource() + shellTest);
    write("tests/c.cpp", "int c() { return 3; }\n");
    write("tests/jolt.build", R"(task unittests {
  use rule.cxx.library
  use rule.googletest.run { use host.sh }
  requires    = [lib.tests]
  cxx.sources = ["c.cpp"]
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto runs = jobs(r, "googletest.run");
    ASSERT_EQ(runs.size(), 1u);
    EXPECT_EQ(runs[0]->hosts, std::vector<std::string>{"sh"}) << "its identity is part of the job's fingerprint (DSL-015)";
    auto compiles = jobs(r, "cxx.compile");
    ASSERT_FALSE(compiles.empty());
    for (const auto* j : compiles) EXPECT_TRUE(j->hosts.empty()) << j->id;
    auto cases = testCases(readFile(Join(reportDir(r), "lib.tests.xml")));
    EXPECT_NE(std::find(cases.begin(), cases.end(), "Shell.Runs"), cases.end());
}

TEST_F(GoogletestTest, CXX007_TheTestJobsOfParallelModeGetTheHostPrograms) {
    write("build/rules/hosts.rules", "host sh\n");
    write("lib/tests.cpp", testsSource() + shellTest);
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run {
    use host.sh
    parallel = true
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto* j : jobs(r, "googletest.list")) EXPECT_EQ(j->hosts, std::vector<std::string>{"sh"});
    EXPECT_EQ(ranOfKind(r, "googletest.suite"), 3u) << printed;
}

TEST_F(GoogletestTest, CXX007_AHostThatIsntDefinedIsAnEvaluationError) {
    write("build/rules/hosts.rules", "host sh\n");
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run {
    use host.sh
    use host.nothing
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("tests/jolt.build:5:"), std::string::npos) << e;
    EXPECT_NE(e.find("there is no host program named \"host.nothing\""), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 0u);
}

TEST_F(GoogletestTest, CXX007_AFailedRunIsntStoredInTheCache) {
    write("lib/tests.cpp", testsSource("false"));
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 1) << errors(first) << printed;
    auto again = run({"unittests"});
    ASSERT_EQ(again.exit_code, 1) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.run"), 1u) << "the failed run is run again";
}

TEST_F(GoogletestTest, CXX007_ForceRunsTheProgramsAgain) {
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto again = run({"unittests"}, false, /*force=*/true);
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.run"), 1u);
}

TEST_F(GoogletestTest, CXX007_EachRequiredProgramRunsInAJobOfItsOwn) {
    write("app/jolt.build", R"(task app.tests {
  use rule.cxx.executable
  requires    = [syslib.googletest]
  cxx.sources = ["tests.cpp"]
}
)");
    write("app/tests.cpp", "#include <gtest/gtest.h>\nTEST(App, Works) {}\nint main(int argc, char** argv) {\n  ::testing::InitGoogleTest(&argc, "
                           "argv);\n  return RUN_ALL_TESTS();\n}\n");
    write("tests/jolt.build", R"(task unittests {
  requires = [lib, lib.tests, app.tests]
  use rule.googletest.run
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobs(r, "googletest.run").size(), 2u);
    EXPECT_EQ(files(reportDir(r)), (std::vector<std::string>{"app.tests.xml", "lib.tests.xml"}));
    EXPECT_EQ(testCases(readFile(Join(reportDir(r), "app.tests.xml"))), std::vector<std::string>{"App.Works"});
}

// ---- CXX-008

namespace {

// The suites of a run's googletest.suite jobs, in order.
std::vector<std::string> suites(const std::vector<const jolt::dsl::DeclaredJob*>& js) {
    std::vector<std::string> out;
    for (const auto* j : js) out.push_back(j->fields.at("suite").Plain());
    return out;
}

// The test cases a googletest.suite job runs, as its field tests lists them.
std::vector<std::string> testsOf(const jolt::dsl::DeclaredJob& j) {
    std::vector<std::string> out;
    for (const auto& t : j.fields.at("tests").items) out.push_back(t.Plain());
    return out;
}

}  // namespace

TEST_F(GoogletestTest, CXX008_S01_AListingJobCreatesOneJobPerTestSuite) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto lists = jobs(r, "googletest.list");
    ASSERT_EQ(lists.size(), 1u);
    EXPECT_NE(args(*lists[0]).find("--gtest_list_tests"), std::string::npos) << args(*lists[0]);
    EXPECT_TRUE(jobs(r, "googletest.run").empty());
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(suites(js), (std::vector<std::string>{"Parser", "Lexer"}));
    EXPECT_NE(args(*js[0]).find(" --gtest_filter=Parser.Empty:Parser.Nested "), std::string::npos) << args(*js[0]);
    EXPECT_NE(args(*js[1]).find(" --gtest_filter=Lexer.Numbers "), std::string::npos) << args(*js[1]);
    EXPECT_EQ(args(*js[1]).find("DISABLED_Unicode"), std::string::npos) << args(*js[1]);
    EXPECT_EQ(ranOfKind(r, "googletest.suite"), 2u) << "each suite runs the program once";
    EXPECT_EQ(ran(r, " googletest.suite lib.tests Parser").size(), 1u) << "named by the program's task and the suite";
    std::size_t line = printed.find("@linux-amd64-gcc googletest.suite lib.tests Parser (");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.rfind("succeeded unittests:", line), std::string::npos) << printed;
}

TEST_F(GoogletestTest, CXX008_S02_TheMergedReportLooksAsItDoesForOneJobPerProgram) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(files(reportDir(r)), std::vector<std::string>{"lib.tests.xml"});
    std::string xml = readFile(Join(reportDir(r), "lib.tests.xml"));
    EXPECT_EQ(testCases(xml), (std::vector<std::string>{"Parser.Empty", "Parser.Nested", "Lexer.Numbers"}));
    EXPECT_NE(xml.find("<testsuites tests=\"3\""), std::string::npos) << "the number of listed test cases, not of suite jobs: " << xml;
}

TEST_F(GoogletestTest, CXX008_S03_TheFilterSelectsWhichSuitesGetJobs) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true,filter=Parser*"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(suites(js), std::vector<std::string>{"Parser"});
    EXPECT_EQ(testsOf(*js[0]), (std::vector<std::string>{"Parser.Empty", "Parser.Nested"}));
    EXPECT_NE(args(*js[0]).find(" --gtest_filter=Parser.Empty:Parser.Nested "), std::string::npos) << args(*js[0]);
}

TEST_F(GoogletestTest, CXX008_S04_AFailedTestCaseIsNamedWithItsSuiteJob) {
    write("tests/jolt.build", unittests8);
    write("lib/tests.cpp", testsSource("false"));
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("unittests"), std::string::npos) << e;
    EXPECT_NE(e.find("googletest.suite lib.tests Parser: "), std::string::npos) << e;
    EXPECT_NE(e.find("a test of \"lib.tests\" failed: Parser.Nested"), std::string::npos) << e;
    std::size_t line = printed.find("failed unittests");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find(" googletest.suite lib.tests Parser (", line), std::string::npos) << printed;
    EXPECT_NE(printed.find("[  FAILED  ] Parser.Nested", line), std::string::npos) << printed;
    EXPECT_FALSE(Exists(Join(reportDir(r), "lib.tests.xml"))) << "the report artifact isn't published";
}

TEST_F(GoogletestTest, CXX008_S05_RepeatingTheBuildRunsOnlyTheSuiteOfTheTestCaseThatFailed) {
    write("tests/jolt.build", unittests8);
    write("lib/tests.cpp", testsSource("false"));
    auto first = run({"unittests:parallel=true"}, /*keepGoing=*/true);
    ASSERT_EQ(first.exit_code, 1) << errors(first) << printed;
    ASSERT_EQ(ran(first, " googletest.suite lib.tests Lexer").size(), 1u) << printed;
    ASSERT_EQ(ran(first, " googletest.suite lib.tests Parser").size(), 1u) << printed;
    auto again = run({"unittests:parallel=true"});
    ASSERT_EQ(again.exit_code, 1) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.list"), 0u) << "the listing is found in the cache";
    EXPECT_EQ(ran(again, " googletest.suite lib.tests Lexer").size(), 0u) << "found in the cache";
    EXPECT_EQ(ran(again, " googletest.suite lib.tests Parser").size(), 1u);
    EXPECT_EQ(ranOfKind(again, "googletest.suite"), 1u);
}

TEST_F(GoogletestTest, CXX008_S06_AFilterThatMatchesNoTestCaseCreatesNoSuiteJob) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true,filter=Nothing*"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobs(r, "googletest.suite").empty());
    std::string xml = readFile(Join(reportDir(r), "lib.tests.xml"));
    EXPECT_TRUE(testCases(xml).empty()) << xml;
    EXPECT_NE(xml.find("<testsuites tests=\"0\""), std::string::npos) << xml;
}

TEST_F(GoogletestTest, CXX008_S07_ShufflingWithParallelOnIsAnEvaluationError) {
    write("tests/jolt.build", R"(task unittests {
  param filter: string = "*"
  param parallel: bool = false
  requires = [lib.tests]
  use rule.googletest.run {
    filter   = filter
    parallel = parallel
    shuffle  = true
  }
}
)");
    auto r = run({"unittests:parallel=true"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("tests/jolt.build:8:"), std::string::npos) << e;
    EXPECT_NE(e.find("shuffle (googletest.shuffle) = true"), std::string::npos) << e;
    EXPECT_NE(e.find("googletest.parallel"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "googletest.list"), 0u);
    // Without parallel, it shuffles.
    auto serial = run({"unittests"});
    EXPECT_EQ(serial.exit_code, 0) << errors(serial) << printed;
}

TEST_F(GoogletestTest, CXX008_S08_AListingThatFailsIsReportedWithTheProgramsExitStatus) {
    write("tests/jolt.build", unittests8);
    write("lib/tests.cpp", testsSource("true", "", "for (int k = 1; k < argc; ++k) if (std::strcmp(argv[k], \"--gtest_list_tests\") == 0) return 1;"));
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("googletest.list"), std::string::npos) << e;
    EXPECT_NE(e.find("the program of \"lib.tests\" exited with status 1 when listing its tests"), std::string::npos) << e;
    EXPECT_TRUE(jobs(r, "googletest.suite").empty());
}

TEST_F(GoogletestTest, CXX008_S09_SuiteJobsRunSideBySide) {
    write("tests/jolt.build", unittests8);
    write("lib/tests.cpp", testsSource("true", "std::this_thread::sleep_for(std::chrono::milliseconds(1500));"));
    auto r = run({"unittests:parallel=true"}, false, false, /*cpus=*/4);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto parser = ran(r, " googletest.suite lib.tests Parser");
    auto lexer = ran(r, " googletest.suite lib.tests Lexer");
    ASSERT_EQ(parser.size(), 1u) << printed;
    ASSERT_EQ(lexer.size(), 1u) << printed;
    EXPECT_LT(std::max(parser[0]->started, lexer[0]->started), std::min(parser[0]->finished, lexer[0]->finished))
        << "the suite jobs \"Parser\" and \"Lexer\" were running at the same time";
}

// The filter is quoted inside the request, so its ":" is literal (DSL-004).
TEST_F(GoogletestTest, CXX008_S10_AFilterAcrossSuitesRunsOnlyTheMatchingCasesOfEachSuite) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true,filter='*.Empty:*.Numbers'"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(suites(js), (std::vector<std::string>{"Parser", "Lexer"}));
    EXPECT_NE(args(*js[0]).find(" --gtest_filter=Parser.Empty "), std::string::npos) << args(*js[0]);
    EXPECT_NE(args(*js[1]).find(" --gtest_filter=Lexer.Numbers "), std::string::npos) << args(*js[1]);
    std::string xml = readFile(Join(reportDir(r), "lib.tests.xml"));
    EXPECT_EQ(testCases(xml), (std::vector<std::string>{"Parser.Empty", "Lexer.Numbers"}));
    EXPECT_NE(xml.find("<testsuites tests=\"2\""), std::string::npos) << xml;
}

// A failed suite job lets the program's other suite jobs run, without
// -k, and the report job merges every report into junit after it
// (CXX-008 rule 6, through ENGINE-018's keep_going and after_failure).
TEST_F(GoogletestTest, CXX008_Rule6_AFailedSuiteLetsTheOtherSuitesRunAndTheReportMergesIntoJunit) {
    write("tests/jolt.build", unittests8);
    write("lib/tests.cpp", testsSource("false"));
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    EXPECT_EQ(ran(r, " googletest.suite lib.tests Lexer").size(), 1u) << printed;
    std::size_t line = printed.find(" googletest.report ");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.substr(line, printed.find('\n', line) - line).find("after a failure"), std::string::npos) << printed;
    const std::string junit = Join(Dir(reportDir(r)), "junit");
    std::string xml = readFile(Join(junit, "lib.tests.xml"));
    EXPECT_EQ(testCases(xml), (std::vector<std::string>{"Parser.Empty", "Parser.Nested", "Lexer.Numbers"})) << xml;
    EXPECT_NE(xml.find("<failure"), std::string::npos) << xml;
    EXPECT_FALSE(Exists(Join(reportDir(r), "lib.tests.xml"))) << "the report artifact isn't published";
}

// googletest.fail_fast with parallel = true is allowed: the first failed
// suite job cancels those that haven't started, and the report job still
// merges the reports that exist (CXX-008 rule 7, ENGINE-018 rule 8).
TEST_F(GoogletestTest, CXX008_Rule7_FailFastWithParallelCancelsTheSuitesNotStartedAndStillMerges) {
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run {
    parallel  = true
    fail_fast = true
  }
}
)");
    write("lib/tests.cpp", testsSource("false"));
    auto r = run({"unittests"}, false, false, /*cpus=*/1);
    ASSERT_EQ(r.exit_code, 1) << errors(r) << printed;
    EXPECT_EQ(errors(r).find("googletest.parallel"), std::string::npos) << "not an evaluation error: " << errors(r);
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(suites(js), (std::vector<std::string>{"Parser", "Lexer"}));
    EXPECT_EQ(args(*js[0]).find("--gtest_fail_fast"), std::string::npos) << args(*js[0]);
    ASSERT_EQ(ran(r, " googletest.suite lib.tests Parser").size(), 1u) << printed;
    auto lexer = ran(r, " googletest.suite lib.tests Lexer");
    const bool lexerRan = lexer.size() == 1 && lexer[0]->state == State::succeeded;
    std::string xml = readFile(Join(Join(Dir(reportDir(r)), "junit"), "lib.tests.xml"));
    auto cases = testCases(xml);
    EXPECT_NE(std::find(cases.begin(), cases.end(), "Parser.Nested"), cases.end()) << xml;
    EXPECT_EQ(std::find(cases.begin(), cases.end(), "Lexer.Numbers") != cases.end(), lexerRan) << xml << printed;
}

TEST_F(GoogletestTest, CXX008_ParallelFalseRunsOneJobPerProgram) {
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobs(r, "googletest.run").size(), 1u);
    EXPECT_TRUE(jobs(r, "googletest.list").empty());
    EXPECT_TRUE(jobs(r, "googletest.report").empty());
}

TEST_F(GoogletestTest, CXX008_DisabledTestCasesAreListedWithDisabledTrue) {
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run {
    parallel = true
    disabled = true
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(suites(js), (std::vector<std::string>{"Parser", "Lexer"}));
    EXPECT_EQ(testsOf(*js[1]), (std::vector<std::string>{"Lexer.Numbers", "Lexer.DISABLED_Unicode"}));
    std::string xml = readFile(Join(reportDir(r), "lib.tests.xml"));
    EXPECT_EQ(count(xml, "<testcase "), 4u);
    EXPECT_NE(xml.find("<testsuites tests=\"4\""), std::string::npos) << xml;
}

TEST_F(GoogletestTest, CXX008_ChangingRepeatRunsTheSuiteJobsButFindsTheListingInTheCache) {
    write("tests/jolt.build", R"(task unittests {
  param repeat: int = 1
  requires = [lib.tests]
  use rule.googletest.run {
    parallel = true
    repeat   = repeat
  }
}
)");
    auto first = run({"unittests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(ranOfKind(first, "googletest.suite"), 2u);
    auto again = run({"unittests:repeat=2"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.list"), 0u) << printed;
    EXPECT_EQ(ranOfKind(again, "googletest.suite"), 2u) << printed;
    for (const auto* j : jobs(again, "googletest.suite")) EXPECT_NE(args(*j).find(" --gtest_repeat=2 "), std::string::npos) << args(*j);
    EXPECT_NE(readFile(Join(reportDir(again), "lib.tests.xml")).find("<testsuites tests=\"3\""), std::string::npos);
}

TEST_F(GoogletestTest, CXX008_ATaskChangesTheResourcesOfTheSuiteJobs) {
    write("tests/jolt.build", R"(task unittests {
  requires = [lib.tests]
  use rule.googletest.run { parallel = true }
  resources googletest.suite {
    cpus = 2
  }
}
)");
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto js = jobs(r, "googletest.suite");
    ASSERT_EQ(js.size(), 2u);
    for (const auto* j : js) EXPECT_EQ(j->resources.cpus, 2);
    for (const auto* j : jobs(r, "googletest.list")) EXPECT_EQ(j->resources.cpus, 1);
}

// The test Staging.TheProgramIsALinkToTheCachesFile of lib.tests checks that
// its own executable has more names than one: the local cache's file and
// the staged ones.
const char* stagingTest = R"(
#include <cerrno>
#include <cstdio>
#include <sys/stat.h>
TEST(Staging, TheProgramIsTheCachesFile) {
  struct stat st;
  ASSERT_EQ(::stat("/proc/self/exe", &st), 0) << std::strerror(errno);
  std::printf("program inode=%llu links=%llu\n", (unsigned long long)st.st_ino, (unsigned long long)st.st_nlink);
}
)";

// Each test job stages the program, however large it is, without copying
// it: with a copy per job, the test jobs of a large program wrote more than
// the disk took in time (a 460 MB program, twice per job). The job runs the
// local cache's own file, shown read-only in its sandbox (ADR-0020).
TEST_F(GoogletestTest, CXX008_ATestJobsProgramIsTheLocalCachesFileNotACopy) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inode numbers (docs/windows-port.md)";
#else
    write("lib/tests.cpp", testsSource() + stagingTest);
    write("tests/jolt.build", unittests8);
    auto r = run({"unittests:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r, " googletest.suite lib.tests Staging").size(), 1u) << printed;
    // The inode the program ran from is a file of the local cache, with no
    // link of its own for the job.
    std::string log;
    std::string logs = Join(ws, ".jolt", "log");
    for (const auto& rel : WalkTree(logs)) {
        if (!IsRegular(Join(logs, rel))) continue;
        std::string text = ReadFile(Join(logs, rel));
        if (text.find("program inode=") != std::string::npos) log += text;
    }
    std::smatch m;
    ASSERT_TRUE(std::regex_search(log, m, std::regex("program inode=([0-9]+) links=1\n"))) << log;
    bool inCache = false;
    std::string artifacts = Join(cache, "artifacts");
    for (const auto& rel : WalkTree(artifacts)) {
        auto [fi, err] = gopp::os::Stat(Join(artifacts, rel));
        if (!err && fi->Mode().IsRegular() && std::to_string(static_cast<const gopp::syscall::Stat_t*>(fi->Sys())->Ino) == m[1].str()) inCache = true;
    }
    EXPECT_TRUE(inCache) << log;
#endif
}

// ---- ENGINE-009 rule 16: jolt inspect shows the jobs a job of kind list
// creates

namespace {

// jolt inspect -v <request> as text, with the cache below xdg
// ($XDG_CACHE_HOME/jolt), as the command line runs it.
std::pair<int, std::string> inspectText(const std::string& ws, const std::string& xdg, const std::string& request) {
    auto [old, had] = gopp::os::LookupEnv("XDG_CACHE_HOME");
    gopp::os::Setenv("XDG_CACHE_HOME", xdg);
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Main({"inspect", "-v", request}, ws, out, err);
    if (had) gopp::os::Setenv("XDG_CACHE_HOME", old.view());
    else gopp::os::Unsetenv("XDG_CACHE_HOME");
    return {code, out.String().str() + err.String().str()};
}

// Every file of the local cache and .jolt/out, with its content and
// modification time.
std::map<std::string, std::string> snapshot(const std::vector<std::string>& roots) {
    std::map<std::string, std::string> out;
    for (const auto& root : roots) {
        for (const auto& rel : WalkTree(root)) {
            std::string p = Join(root, rel);
            if (IsRegular(p) && p.find("/toolchains/") == std::string::npos) out[p] = ReadFile(p) + "@" + std::to_string(ModTime(p));
        }
    }
    return out;
}

}  // namespace

// S19: before the googletest.list job has run, inspect shows it followed by
// "(created when <it> runs)" and no googletest.suite job, and runs nothing.
TEST_F(GoogletestTest, ENGINE009_S19_BeforeAListJobHasRunInspectSaysWhenItsJobsAreCreated) {
    write("tests/jolt.build", unittests8);
    cache = Join(base, "xdg", "jolt");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "unittests:parallel=true", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    ASSERT_TRUE(r.inspection);
    std::string list;
    for (const auto& j : r.inspection->jobs) {
        EXPECT_NE(j.kind, "googletest.suite") << j.name;
        EXPECT_FALSE(j.created_by) << j.name;
        if (j.kind == "googletest.list") {
            list = j.name;
            EXPECT_TRUE(j.creates_when_run) << j.name;
        }
    }
    ASSERT_FALSE(list.empty());
    auto [code, text] = inspectText(ws, Join(base, "xdg"), "unittests:parallel=true");
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("  " + list + "\n  (created when " + list + " runs)\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("googletest.suite"), std::string::npos) << text;
    // Nothing ran: no artifact.
    for (const auto& rel : WalkTree(Join(cache, "artifacts"))) EXPECT_FALSE(IsRegular(Join(cache, "artifacts", rel))) << rel;
}

// S18: once the build has run the googletest.list job, inspect shows the
// googletest.suite jobs it created from its cached result, after it and
// marked as created by it; at the debug level with their fingerprints, as
// the build computed them, and the report job's. No job runs, and the
// local cache doesn't change.
TEST_F(GoogletestTest, ENGINE009_S18_TheJobsAListJobCreatedAreShownFromItsCachedResult) {
    write("tests/jolt.build", unittests8);
    cache = Join(base, "xdg", "jolt");
    auto built = run({"unittests:parallel=true"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    std::map<std::string, std::string> fingerprints;  // of the suite and report jobs, by name
    for (const auto& i : built.instances) {
        if (i.task != "unittests") continue;
        for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
            const auto& j = i.jobs[k];
            if (j.kind == "googletest.suite" || j.kind == "googletest.report") fingerprints[j.kind + " " + j.outputs.front()] = i.fingerprints[k];
        }
    }
    const auto before = snapshot({cache, Join(ws, ".jolt")});
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "unittests:parallel=true", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    ASSERT_TRUE(r.inspection);
    const auto& jobs = r.inspection->jobs;
    std::size_t at = jobs.size();
    for (std::size_t k = 0; k < jobs.size(); ++k) {
        if (jobs[k].kind == "googletest.list") at = k;
    }
    ASSERT_LT(at + 2, jobs.size());
    EXPECT_FALSE(jobs[at].creates_when_run);
    for (std::size_t k : {at + 1, at + 2}) {
        EXPECT_EQ(jobs[k].kind, "googletest.suite") << jobs[k].name;
        EXPECT_EQ(jobs[k].created_by, std::optional<std::string>(jobs[at].name)) << jobs[k].name;
    }
    EXPECT_TRUE(jobs[at + 1].name.ends_with(" googletest.suite lib.tests Parser")) << jobs[at + 1].name;
    EXPECT_TRUE(jobs[at + 2].name.ends_with(" googletest.suite lib.tests Lexer")) << jobs[at + 2].name;
    auto [code, text] = inspectText(ws, Join(base, "xdg"), "unittests:parallel=true");
    EXPECT_EQ(code, 0) << text;
    EXPECT_NE(text.find("  " + jobs[at].name + "\n  " + jobs[at + 1].name + "  (created by " + jobs[at].name + ")\n"), std::string::npos) << text;
    EXPECT_EQ(text.find("(created when"), std::string::npos) << text;
    // The debug level: the fingerprints the build computed, in the cache.
    auto d = InspectTask(o, "unittests:parallel=true", InspectLevel::debug);
    ASSERT_EQ(d.exit_code, 0);
    std::size_t seen = 0;
    for (const auto& j : d.inspection->jobs) {
        if (j.kind != "googletest.suite" && j.kind != "googletest.report") continue;
        ++seen;
        ASSERT_TRUE(j.fingerprint) << j.name;
        EXPECT_EQ(*j.fingerprint, fingerprints[j.kind + " " + j.outputs.front()]) << j.name;
        EXPECT_TRUE(j.cached) << j.name;
    }
    EXPECT_EQ(seen, 3u);
    EXPECT_EQ(snapshot({cache, Join(ws, ".jolt")}), before);
}

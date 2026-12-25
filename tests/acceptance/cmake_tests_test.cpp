// End-to-end tests of rule.cmake.test (CMAKE-003): the tests of a small
// CMake project, calc, run with ctest's listing as one job per test, or in
// one job that runs ctest. They need cmake, ctest and ninja on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <algorithm>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

const char* calcBuild = R"(task calc {
  param per_test: bool = true
  param labels: string = ""
  cmake.srcdir = "src"
  cmake.shared = true
  cmake.libs   = ["calc"]
  use rule.cmake
  use rule.cmake.test {
    test_per_test = per_test
    test_labels   = labels
  }
}
)";

// The Background's tests, and what a scenario adds after them.
std::string calcLists(const std::string& more = "") {
    return R"(cmake_minimum_required(VERSION 3.20)
project(calc C)
enable_testing()
add_library(calc SHARED calc.c)
add_executable(test_parse tests/test_parse.c)
target_link_libraries(test_parse calc)
add_executable(test_eval tests/test_eval.c)
target_link_libraries(test_eval calc)
install(TARGETS calc LIBRARY DESTINATION lib)
add_test(NAME parse_empty COMMAND test_parse empty)
add_test(NAME parse_long  COMMAND test_parse long ${CMAKE_CURRENT_SOURCE_DIR}/data/long.txt)
add_test(NAME eval_basic  COMMAND test_eval)
set_tests_properties(parse_empty parse_long PROPERTIES LABELS "parse")
set_tests_properties(eval_basic PROPERTIES LABELS "eval")
)" + more;
}

// test_parse: "empty" prints its directory and CALC_MODE; "long <file>"
// reads the file.
const char* testParse = R"(#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int calc_add(int, int);
int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "empty") == 0) {
        char dir[4096];
        if (getcwd(dir, sizeof dir)) printf("cwd=%s\n", dir);
        const char* mode = getenv("CALC_MODE");
        printf("CALC_MODE=%s\n", mode ? mode : "");
        return calc_add(1, 1) == 2 ? 0 : 1;
    }
    if (argc > 2 && strcmp(argv[1], "long") == 0) {
        FILE* f = fopen(argv[2], "r");
        if (!f) return 2;
        char line[64] = {0};
        if (!fgets(line, sizeof line, f)) return 3;
        fclose(f);
        return strncmp(line, "long", 4) == 0 ? 0 : 4;
    }
    return 5;
}
)";

// test_eval: exits with EVAL_STATUS; "init" writes db.txt, which it needs
// when NEEDS_DB is defined.
std::string testEval(int status = 0, bool needsDb = false) {
    return std::format(R"(#include <stdio.h>
#include <string.h>
int calc_add(int, int);
int main(int argc, char** argv) {{
    if (argc > 1 && strcmp(argv[1], "init") == 0) {{
        FILE* f = fopen("/jolt/build/db.txt", "w");
        if (!f) return 7;
        fputs("db\n", f);
        fclose(f);
        printf("db_init ran\n");
        return 0;
    }}
    if ({}) {{
        FILE* f = fopen("/jolt/build/db.txt", "r");
        if (!f) return 8;
        fclose(f);
    }}
    printf("eval %d\n", calc_add(1, 2));
    return {};
}}
)",
                       needsDb ? 1 : 0, status);
}

const std::string inst = "calc@linux-amd64-gcc";

class CMakeTestsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"cmake", "ctest", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!Exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "cmake-tests-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("calc/jolt.build", calcBuild);
        write("calc/src/CMakeLists.txt", calcLists());
        write("calc/src/calc.c", "int calc_add(int a, int b) { return a + b; }\n");
        write("calc/src/tests/test_parse.c", testParse);
        write("calc/src/tests/test_eval.c", testEval());
        write("calc/src/data/long.txt", "long text\n");
        write("calc/src/README", "calc\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // jolt build --audit (SANDBOX-011): a test that expects a sandbox
    // violation asks for an audit.
    std::optional<bool> audit;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.audit = audit;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool ran(const SessionResult& r, const std::string& name) {
        return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "job" && j.name == name; });
    }
    static const JobInfo* job(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name) return &j;
        }
        return nullptr;
    }
    static std::string test(const std::string& name) { return inst + " cmake.test " + name; }
    static std::vector<std::string> testJobs(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == "cmake.test") out.push_back(j.fields.at("test").Plain());
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static const jolt::dsl::DeclaredJob* declared(const SessionResult& r, const std::string& kind, const std::string& test = "") {
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == kind && (test.empty() || (j.fields.contains("test") && j.fields.at("test").Plain() == test))) return &j;
            }
        }
        return nullptr;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
    std::string report(const std::string& dir = "calc") const { return ReadFile(out(dir + "/report/calc.xml")); }
    std::string junit(const std::string& dir = "calc") const { return ReadFile(out(dir + "/junit/calc.xml")); }
    // The testcase element of a test in a report.
    static std::string testcase(const std::string& xml, const std::string& name) {
        auto at = xml.find("<testcase name=\"" + name + "\"");
        if (at == std::string::npos) return {};
        auto end = xml.find("</testcase>", at);
        return xml.substr(at, end == std::string::npos ? std::string::npos : end - at);
    }
    static std::size_t cases(const std::string& xml) {
        std::size_t n = 0;
        for (auto at = xml.find("<testcase"); at != std::string::npos; at = xml.find("<testcase", at + 1)) ++n;
        return n;
    }
};

}  // namespace

TEST_F(CMakeTestsTest, CMAKE003_S01_AListingJobCreatesOneJobPerTest) {
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.test_list cmake.list")) << printed;
    EXPECT_EQ(testJobs(r), (std::vector<std::string>{"eval_basic", "parse_empty", "parse_long"}));
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_TRUE(ran(r, test(t))) << t << "\n" << printed;
    const std::string xml = report();
    EXPECT_EQ(cases(xml), 3u) << xml;
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_FALSE(testcase(xml, t).empty()) << t << "\n" << xml;
    EXPECT_NE(printed.find("succeeded " + test("parse_empty")), std::string::npos) << printed;
}

TEST_F(CMakeTestsTest, CMAKE003_S02_ATestJobStagesTheProgramAndTheSharedLibraryItLinks) {
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = declared(r, "cmake.test", "eval_basic");
    ASSERT_TRUE(j);
    auto has = [&](const std::string& text) {
        return std::any_of(j->inputs.begin(), j->inputs.end(), [&](const jolt::dsl::Value& v) { return !v.producer.empty() && v.text == text; });
    };
    EXPECT_TRUE(has("build/test_eval"));
    EXPECT_TRUE(has("build/libcalc.so"));
    EXPECT_FALSE(has("build/test_parse"));
}

TEST_F(CMakeTestsTest, CMAKE003_S03_ALabelFilterSelectsTests) {
    auto r = run({"calc:labels='parse'@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(testJobs(r), (std::vector<std::string>{"parse_empty", "parse_long"}));
    const auto* list = declared(r, "cmake.test_list");
    ASSERT_TRUE(list);
    bool l = false;
    for (std::size_t k = 0; k + 1 < list->run.size(); ++k) l = l || (list->run[k].Plain() == "-L" && list->run[k + 1].Plain() == "parse");
    EXPECT_TRUE(l);
}

TEST_F(CMakeTestsTest, CMAKE003_S04_WithoutPerTestJobsOneJobRunsCtest) {
    auto r = run({"calc:per_test=false@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(declared(r, "cmake.test_list"));
    const auto* all = declared(r, "cmake.test_all");
    ASSERT_TRUE(all);
    EXPECT_EQ(all->resources.cpus, 4);
    bool junitArg = std::any_of(all->run.begin(), all->run.end(), [](const jolt::dsl::Value& v) { return v.IsPlainString() && v.Plain() == "--output-junit"; });
    EXPECT_TRUE(junitArg);
    const std::string xml = report("calc+per_test=false");
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_NE(xml.find("\"" + std::string(t) + "\""), std::string::npos) << t << "\n" << xml;
}

TEST_F(CMakeTestsTest, CMAKE003_S05_AFailedTestFailsTheBuildAndIsNamedAndTheOtherTestsStillRun) {
    write("calc/src/tests/test_eval.c", testEval(1));
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* e = job(r, test("eval_basic"));
    ASSERT_TRUE(e) << printed;
    EXPECT_EQ(e->state, State::failed);
    for (const char* t : {"parse_empty", "parse_long"}) {
        const JobInfo* p = job(r, test(t));
        ASSERT_TRUE(p) << t;
        EXPECT_EQ(p->state, State::succeeded) << t;
    }
    const std::string err = errors(r);
    EXPECT_NE(err.find(inst), std::string::npos) << err;
    EXPECT_NE(err.find("eval_basic"), std::string::npos) << err;
    const std::string xml = junit();
    EXPECT_NE(testcase(xml, "eval_basic").find("<failure"), std::string::npos) << xml;
}

TEST_F(CMakeTestsTest, CMAKE003_S06_RepeatingAFailedBuildRunsOnlyTheFailedTestAgain) {
    write("calc/src/tests/test_eval.c", testEval(1));
    ASSERT_EQ(run({inst}).exit_code, 1) << printed;
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_TRUE(ran(r, test("eval_basic"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_empty"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_long"))) << printed;
}

TEST_F(CMakeTestsTest, CMAKE003_S07_ChangingATestProgramsSourceRerunsOnlyTheTestsThatRunIt) {
    write("calc/jolt.build", R"(task calc {
  param per_test: bool = true
  param labels: string = ""
  cmake.srcdir = "src"
  cmake.shared = true
  cmake.libs   = ["calc"]
  use rule.cmake
  use rule.cmake.test {
    test_per_test = per_test
    test_labels   = labels
    test_data     = ["src/data"]
  }
}
)");
    ASSERT_EQ(run({inst}).exit_code, 0) << printed;
    write("calc/src/tests/test_eval.c", testEval(0) + "/* changed */\n");
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, test("eval_basic"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_empty"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_long"))) << printed;
}

TEST_F(CMakeTestsTest, CMAKE003_S08_WillFailInvertsATestsResult) {
    write("calc/src/CMakeLists.txt", calcLists("set_tests_properties(eval_basic PROPERTIES WILL_FAIL TRUE)\n"));
    write("calc/src/tests/test_eval.c", testEval(1));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string c = testcase(report(), "eval_basic");
    EXPECT_FALSE(c.empty());
    EXPECT_EQ(c.find("<failure"), std::string::npos) << c;
    EXPECT_EQ(c.find("<skipped"), std::string::npos) << c;
}

TEST_F(CMakeTestsTest, CMAKE003_S09_TimeoutIsTheTestJobsTimeLimit) {
    write("calc/src/CMakeLists.txt", calcLists("set_tests_properties(parse_long PROPERTIES TIMEOUT 2)\n"));
    std::string slow = testParse;
    slow.replace(slow.find("        FILE* f = fopen(argv[2], \"r\");"), 0, "        sleep(10);\n");
    write("calc/src/tests/test_parse.c", slow);
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* p = job(r, test("parse_long"));
    ASSERT_TRUE(p) << printed;
    EXPECT_EQ(p->state, State::failed);
    EXPECT_NE(errors(r).find("timed out after 2 s"), std::string::npos) << errors(r);
}

TEST_F(CMakeTestsTest, CMAKE003_S10_ADisabledTestGetsNoJobAndIsSkippedInTheReport) {
    write("calc/src/CMakeLists.txt", calcLists("set_tests_properties(parse_long PROPERTIES DISABLED TRUE)\n"));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(testJobs(r), (std::vector<std::string>{"eval_basic", "parse_empty"}));
    const std::string xml = report();
    EXPECT_EQ(cases(xml), 3u) << xml;
    EXPECT_NE(testcase(xml, "parse_long").find("<skipped"), std::string::npos) << xml;
}

TEST_F(CMakeTestsTest, CMAKE003_S11_WorkingDirectoryAndEnvironmentReachTheTest) {
    write("calc/src/CMakeLists.txt",
          calcLists("set_tests_properties(parse_empty PROPERTIES WORKING_DIRECTORY \"${CMAKE_CURRENT_SOURCE_DIR}/data\" ENVIRONMENT \"CALC_MODE=strict\")\n"));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string c = testcase(report(), "parse_empty");
    EXPECT_NE(c.find("cwd=/jolt/src/data"), std::string::npos) << c;
    EXPECT_NE(c.find("CALC_MODE=strict"), std::string::npos) << c;
}

TEST_F(CMakeTestsTest, CMAKE003_S12_ATestThatReadsASourceFileOutsideTestDataFailsWithTheSandboxsError) {
    audit = true;
    write("calc/jolt.build", R"(task calc {
  cmake.srcdir = "src"
  cmake.shared = true
  cmake.libs   = ["calc"]
  use rule.cmake
  use rule.cmake.test {
    test_data = ["src/tests"]
  }
}
)");
    std::string reads = testParse;
    reads.replace(reads.find("        char dir[4096];"), 0, "        FILE* readme = fopen(\"/jolt/src/README\", \"r\");\n        if (readme) fclose(readme);\n");
    write("calc/src/tests/test_parse.c", reads);
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* e = job(r, test("parse_empty"));
    ASSERT_TRUE(e) << printed;
    EXPECT_EQ(e->state, State::failed);
    EXPECT_NE(e->error.find("/jolt/src/README"), std::string::npos) << e->error;
    const JobInfo* l = job(r, test("parse_long"));
    ASSERT_TRUE(l) << printed;
    EXPECT_EQ(l->state, State::succeeded) << l->error;
}

TEST_F(CMakeTestsTest, CMAKE003_S13_AFixturesSetupTestRunsInTheJobOfATestThatRequiresIt) {
    write("calc/src/CMakeLists.txt", calcLists(R"(add_test(NAME db_init COMMAND test_eval init)
set_tests_properties(db_init PROPERTIES FIXTURES_SETUP db)
set_tests_properties(eval_basic PROPERTIES FIXTURES_REQUIRED db)
)"));
    write("calc/src/tests/test_eval.c", testEval(0, /*needsDb=*/true));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, test("eval_basic"))) << printed;
    EXPECT_TRUE(ran(r, test("db_init"))) << printed;
    const auto* j = declared(r, "cmake.test", "eval_basic");
    ASSERT_TRUE(j);
    ASSERT_EQ(j->steps.size(), 2u);
    EXPECT_EQ(j->steps[0].first, "setup db_init");
    EXPECT_EQ(j->steps[1].first, "test eval_basic");
    const auto* d = declared(r, "cmake.test", "db_init");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->steps.size(), 1u);
}

TEST_F(CMakeTestsTest, CMAKE003_S14_ATestThatRunsAHostProgramNotGrantedFailsItsJob) {
    // python3 is on the machine's PATH (the Nix shell's), and the task
    // doesn't grant it.
    if (!jolt::testing::OnPath("python3")) GTEST_SKIP() << "python3 isn't on PATH";
    write("calc/src/CMakeLists.txt", calcLists("add_test(NAME lint_py COMMAND python3 check.py)\n"));
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* l = job(r, test("lint_py"));
    ASSERT_TRUE(l) << printed;
    EXPECT_EQ(l->state, State::failed);
    EXPECT_NE(l->error.find("\"lint_py\""), std::string::npos) << l->error;
    EXPECT_NE(l->error.find("/python3"), std::string::npos) << l->error;
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_TRUE(ran(r, test(t))) << t;
}

TEST_F(CMakeTestsTest, CMAKE003_S15_RuleCmakeTestNeedsRuleCmakesDefaultMode) {
    write("calc/jolt.build", std::string(calcBuild).replace(std::string(calcBuild).find("  use rule.cmake\n"), 0, "  cmake.opaque = true\n"));
    auto r = run({inst});
    EXPECT_NE(r.exit_code, 0);
    const std::string err = errors(r);
    for (const char* s : {"\"calc\"", "rule.cmake.test", "cmake.opaque = false"}) EXPECT_NE(err.find(s), std::string::npos) << s << "\n" << err;
}

TEST_F(CMakeTestsTest, CMAKE003_S16_RuleCmakeTestWithoutRuleCmakeIsAnEvaluationError) {
    write("calc/jolt.build", "task calc {\n  use rule.cmake.test\n}\n");
    auto r = run({inst});
    EXPECT_NE(r.exit_code, 0);
    const std::string err = errors(r);
    for (const char* s : {"\"calc\"", "rule.cmake.test", "jolt.build:2"}) EXPECT_NE(err.find(s), std::string::npos) << s << "\n" << err;
}

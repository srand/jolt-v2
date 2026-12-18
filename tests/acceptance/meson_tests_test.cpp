// End-to-end tests of rule.meson.test (MESON-003): the tests of a small
// Meson project, calc, run with meson introspect --tests's listing as one
// job per test, or in one job that runs meson test. They need meson and
// ninja on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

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

std::string calcBuild(const std::string& more = "") {
    return R"(task calc {
  param per_test: bool = true
  meson.srcdir = "src"
  meson.shared = true
  meson.libs   = ["calc"]
)" + (more.empty() ? std::string() : "\n" + more + "\n") + R"(  use rule.meson
  use rule.meson.test {
    test_per_test = per_test
  }
}
)";
}

// The Background's tests; options replace a test's keyword arguments.
std::string calcMeson(const std::string& parseEmpty = "", const std::string& parseLong = "", const std::string& evalBasic = "") {
    return R"(project('calc', 'c')
calc = library('calc', 'calc.c', install : true)
test_parse = executable('test_parse', 'tests/test_parse.c', link_with : calc)
test_eval = executable('test_eval', 'tests/test_eval.c', link_with : calc)
test('parse_empty', test_parse, args : ['empty'], suite : 'parse')" +
           parseEmpty + R"()
test('parse_long', test_parse, args : ['long', files('data/long.txt')], suite : 'parse')" +
           parseLong + R"()
test('eval_basic', test_eval, suite : 'eval')" +
           evalBasic + R"()
benchmark('eval_speed', test_eval, args : ['--bench'])
)";
}

// test_parse: "empty" prints its directory and CALC_MODE; "long <file>"
// reads the file, or exits with LONG_STATUS, or sleeps, or prints TAP.
std::string testParse(const std::string& longMode = "") {
    return R"(#include <stdio.h>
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
)" + longMode + R"(
        FILE* f = fopen(argv[2], "r");
        if (!f) return 2;
        fclose(f);
        return 0;
    }
    return 5;
}
)";
}

std::string testEval(int status = 0) {
    return std::format(R"(#include <stdio.h>
#include <unistd.h>
int calc_add(int, int);
int main(void) {{
    usleep(300000);
    printf("eval %d\n", calc_add(1, 2));
    return {};
}}
)",
                       status);
}

const std::string inst = "calc@linux-amd64-gcc";

class MesonTestsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"meson", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!Exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "meson-tests-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("calc/jolt.build", calcBuild());
        write("calc/src/meson.build", calcMeson());
        write("calc/src/calc.c", "int calc_add(int a, int b) { return a + b; }\n");
        write("calc/src/tests/test_parse.c", testParse());
        write("calc/src/tests/test_eval.c", testEval());
        write("calc/src/data/long.txt", "long text\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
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
    static std::string test(const std::string& name) { return inst + " meson.test " + name; }
    static std::vector<std::string> testJobs(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == "meson.test") out.push_back(j.fields.at("test").Plain());
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static const jolt::dsl::DeclaredJob* declared(const SessionResult& r, const std::string& kind) {
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == kind) return &j;
            }
        }
        return nullptr;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
    std::string report(const std::string& dir = "calc") const { return ReadFile(out(dir + "/report/calc.xml")); }
    std::string junit(const std::string& dir = "calc") const { return ReadFile(out(dir + "/junit/calc.xml")); }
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

TEST_F(MesonTestsTest, MESON003_S01_AListingJobCreatesOneJobPerTestAndNoneForBenchmarks) {
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " meson.test_list meson.list")) << printed;
    EXPECT_EQ(testJobs(r), (std::vector<std::string>{"eval_basic", "parse_empty", "parse_long"}));
    EXPECT_EQ(printed.find("eval_speed"), std::string::npos) << printed;
    const std::string xml = report();
    EXPECT_EQ(cases(xml), 3u) << xml;
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_FALSE(testcase(xml, t).empty()) << t << "\n" << xml;
}

TEST_F(MesonTestsTest, MESON003_S02_ASuiteFilterSelectsTests) {
    write("calc/jolt.build", calcBuild("  meson.test_suites = [\"eval\"]\n"));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(testJobs(r), (std::vector<std::string>{"eval_basic"}));
}

TEST_F(MesonTestsTest, MESON003_S03_WithoutPerTestJobsOneJobRunsMesonTest) {
    auto r = run({"calc:per_test=false@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(declared(r, "meson.test_list"));
    const auto* all = declared(r, "meson.test_all");
    ASSERT_TRUE(all);
    EXPECT_EQ(all->resources.cpus, 4);
    bool noRebuild = std::any_of(all->run.begin(), all->run.end(), [](const jolt::dsl::Value& v) { return v.IsPlainString() && v.Plain() == "--no-rebuild"; });
    EXPECT_TRUE(noRebuild);
    const std::string xml = report("calc+per_test=false");
    for (const char* t : {"parse_empty", "parse_long", "eval_basic"}) EXPECT_NE(xml.find(t), std::string::npos) << t << "\n" << xml;
}

TEST_F(MesonTestsTest, MESON003_S04_AFailedTestFailsTheBuildAndIsNamedAndTheOtherTestsStillRun) {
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
    EXPECT_NE(testcase(junit(), "eval_basic").find("<failure"), std::string::npos) << junit();
}

TEST_F(MesonTestsTest, MESON003_S05_RepeatingAFailedBuildRunsOnlyTheFailedTestAgain) {
    write("calc/src/tests/test_eval.c", testEval(1));
    ASSERT_EQ(run({inst}).exit_code, 1) << printed;
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_TRUE(ran(r, test("eval_basic"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_empty"))) << printed;
    EXPECT_FALSE(ran(r, test("parse_long"))) << printed;
}

TEST_F(MesonTestsTest, MESON003_S06_ShouldFailInvertsATestsResult) {
    write("calc/src/meson.build", calcMeson("", "", ", should_fail : true"));
    write("calc/src/tests/test_eval.c", testEval(1));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string c = testcase(report(), "eval_basic");
    EXPECT_FALSE(c.empty());
    EXPECT_EQ(c.find("<failure"), std::string::npos) << c;
}

TEST_F(MesonTestsTest, MESON003_S07_ExitStatus77SkipsATest) {
    write("calc/src/tests/test_parse.c", testParse("        return 77;"));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(testcase(report(), "parse_long").find("<skipped"), std::string::npos) << report();
}

TEST_F(MesonTestsTest, MESON003_S08_ATestsTimeoutMultipliedIsItsJobsTimeLimit) {
    write("calc/jolt.build", calcBuild("  meson.test_timeout_multiplier = 3\n"));
    write("calc/src/meson.build", calcMeson("", ", timeout : 2"));
    write("calc/src/tests/test_parse.c", testParse("        sleep(10);"));
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* p = job(r, test("parse_long"));
    ASSERT_TRUE(p) << printed;
    EXPECT_EQ(p->state, State::failed);
    EXPECT_NE(errors(r).find("timed out after 6 s"), std::string::npos) << errors(r);
}

TEST_F(MesonTestsTest, MESON003_S09_EnvAndWorkdirReachTheTest) {
    write("calc/src/meson.build", calcMeson(", env : {'CALC_MODE' : 'strict'}, workdir : meson.current_source_dir() / 'data'"));
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string c = testcase(report(), "parse_empty");
    EXPECT_NE(c.find("cwd=/jolt/src/data"), std::string::npos) << c;
    EXPECT_NE(c.find("CALC_MODE=strict"), std::string::npos) << c;
}

// Each test prints when it started and ended, in microseconds of the
// machine's clock, which the report holds as its output.
TEST_F(MesonTestsTest, MESON003_S10_ATestThatIsntParallelRunsAloneAmongTheTasksTestJobs) {
    write("calc/src/meson.build", calcMeson("", "", ", is_parallel : false"));
    const char* timed = R"(#include <stdio.h>
#include <time.h>
#include <unistd.h>
static long long now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
int main(void) {
    long long start = now();
    usleep(400000);
    printf("start=%lld end=%lld\n", start, now());
    return 0;
}
)";
    write("calc/src/tests/test_parse.c", timed);
    write("calc/src/tests/test_eval.c", timed);
    auto r = run({inst});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report();
    auto span = [&](const std::string& name) {
        const std::string c = testcase(xml, name);
        long long a = 0, b = 0;
        auto s = c.find("start="), e = c.find("end=");
        if (s != std::string::npos) a = std::stoll(c.substr(s + 6));
        if (e != std::string::npos) b = std::stoll(c.substr(e + 4));
        return std::pair{a, b};
    };
    const auto e = span("eval_basic");
    ASSERT_GT(e.first, 0) << xml;
    for (const char* t : {"parse_empty", "parse_long"}) {
        const auto p = span(t);
        ASSERT_GT(p.first, 0) << t << "\n" << xml;
        EXPECT_TRUE(p.second <= e.first || e.second <= p.first) << t << "\n" << xml;
    }
}

TEST_F(MesonTestsTest, MESON003_S11_ATapTestWithANotOkLineFails) {
    write("calc/src/meson.build", calcMeson("", ", protocol : 'tap'"));
    write("calc/src/tests/test_parse.c", testParse("        printf(\"1..2\\nok 1\\nnot ok 2\\n\");\n        return 0;"));
    auto r = run({inst});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const JobInfo* p = job(r, test("parse_long"));
    ASSERT_TRUE(p) << printed;
    EXPECT_EQ(p->state, State::failed);
    EXPECT_NE(errors(r).find("parse_long"), std::string::npos) << errors(r);
}

TEST_F(MesonTestsTest, MESON003_S12_RuleMesonTestNeedsRuleMesonsDefaultMode) {
    write("calc/jolt.build", calcBuild("  meson.opaque = true\n"));
    auto r = run({inst});
    EXPECT_NE(r.exit_code, 0);
    const std::string err = errors(r);
    for (const char* s : {"\"calc\"", "rule.meson.test", "meson.opaque = false"}) EXPECT_NE(err.find(s), std::string::npos) << s << "\n" << err;
}

TEST_F(MesonTestsTest, MESON003_S13_RuleMesonTestWithoutRuleMesonIsAnEvaluationError) {
    write("calc/jolt.build", "task calc {\n  use rule.meson.test\n}\n");
    auto r = run({inst});
    EXPECT_NE(r.exit_code, 0);
    const std::string err = errors(r);
    for (const char* s : {"\"calc\"", "rule.meson.test", "jolt.build:2"}) EXPECT_NE(err.find(s), std::string::npos) << s << "\n" << err;
}

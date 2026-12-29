// Unit tests of what rule.cmake.test (CMAKE-003) and rule.meson.test
// (MESON-003) share: the jobs a listing creates, a test's environment and
// how its result is judged.
#include "cmake/testrun.hpp"

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::cmake::testrun;
using jolt::dsl::DeclaredJob;
using jolt::dsl::Value;

namespace {

DeclaredJob listJob(const std::string& kind = "cmake.test_list") {
    DeclaredJob j;
    j.id = "cmake.test#1";
    j.kind = kind;
    j.hosts = {"cmake", "ctest"};
    j.fields["srcdir"] = Value::Path("calc/src");
    j.fields["configured"] = Value::List({Value::Generated("cfg", "build/")});
    return j;
}

Listing listing(const std::string& tests) {
    Listing l;
    l.tests = tests;
    l.configured = [](const std::string& rel) { return rel == "CTestTestfile.cmake"; };
    l.outputs["test_eval"] = Value::Generated("imp.2", "build/test_eval");
    l.outputs["libcalc.so"] = Value::Generated("imp.0", "build/libcalc.so");
    l.programs = {{"/nix/store/x-cmake/bin/cmake", "host.cmake"}};
    l.source = [](const std::string&) { return true; };
    return l;
}

const char* ctestListing = R"({"kind":"ctestInfo","version":{"major":1,"minor":0},"tests":[
 {"name":"eval_basic","command":["/jolt/build/test_eval"],"properties":[{"name":"FIXTURES_REQUIRED","value":["db"]},{"name":"TIMEOUT","value":2.0},{"name":"PROCESSORS","value":3},{"name":"RUN_SERIAL","value":true},{"name":"RESOURCE_LOCK","value":["r"]},{"name":"WORKING_DIRECTORY","value":"/jolt/build"}]},
 {"name":"db_init","command":["/bin/sh","-c","true"],"properties":[{"name":"FIXTURES_SETUP","value":["db"]}]},
 {"name":"off","command":["/jolt/build/test_eval"],"properties":[{"name":"DISABLED","value":true}]},
 {"name":"lint","command":["/usr/bin/python3","x.py"],"properties":[]},
 {"name":"unbuilt","command":["/jolt/build/test_other"],"properties":[]},
 {"name":"missing","properties":[]}
]})";

const DeclaredJob* find(const std::vector<jolt::cmake::native::CreatedJob>& jobs, const std::string& label) {
    for (const auto& j : jobs) {
        if (j.label == label) return &j.job;
    }
    return nullptr;
}

}  // namespace

TEST(CMAKE003, R3_AListingCreatesAJobPerEnabledTest) {
    auto created = CreatedJobs(listJob(), listing(ctestListing));
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(created);
    EXPECT_EQ(jobs.size(), 5u);
    EXPECT_FALSE(find(jobs, "off"));
    EXPECT_EQ(NotRun("cmake.test_list", ctestListing), std::vector<std::string>{"off"});
}

TEST(CMAKE003, R5_R6_ATestsFixturesAndResources) {
    const auto created = CreatedJobs(listJob(), listing(ctestListing));
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(created);
    const DeclaredJob* e = find(jobs, "eval_basic");
    ASSERT_TRUE(e);
    ASSERT_EQ(e->steps.size(), 2u);
    EXPECT_EQ(e->steps[0].first, "setup db_init");
    EXPECT_EQ(e->steps[1].first, "test eval_basic");
    EXPECT_EQ(e->resources.timeout, 2);
    EXPECT_EQ(e->resources.cpus, 3);
    auto x = ExclusionOf(*e);
    EXPECT_TRUE(x.serial);
    EXPECT_EQ(x.locks, std::vector<std::string>{"r"});
    // Its program and the library it links, by the imported jobs' outputs.
    auto has = [&](const std::string& text) {
        return std::any_of(e->inputs.begin(), e->inputs.end(), [&](const Value& v) { return v.text == text; });
    };
    EXPECT_TRUE(has("build/test_eval"));
    EXPECT_TRUE(has("calc/src"));  // all of srcdir without test_data
    auto spec = SpecOf(*e);
    ASSERT_TRUE(spec);
    EXPECT_TRUE(spec->error.empty());
    ASSERT_EQ(spec->steps.size(), 2u);
    EXPECT_EQ(spec->steps[0].role, "setup");
    EXPECT_EQ(spec->steps[1].cwd, "/jolt/build");
}

TEST(CMAKE003, R4_AProgramOutsideTheBuildOrNotBuiltFailsItsJob) {
    const auto created = CreatedJobs(listJob(), listing(ctestListing));
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(created);
    auto errorOf = [&](const std::string& label) {
        const DeclaredJob* j = find(jobs, label);
        EXPECT_TRUE(j) << label;
        auto s = j ? SpecOf(*j) : std::nullopt;
        return s ? s->error : std::string();
    };
    EXPECT_NE(errorOf("lint").find("/usr/bin/python3"), std::string::npos);
    EXPECT_NE(errorOf("lint").find("\"lint\""), std::string::npos);
    EXPECT_NE(errorOf("unbuilt").find("cmake.targets"), std::string::npos) << errorOf("unbuilt");
    EXPECT_NE(errorOf("unbuilt").find("/jolt/build/test_other"), std::string::npos);
    EXPECT_FALSE(errorOf("missing").empty());
    EXPECT_TRUE(errorOf("db_init").empty());  // /bin/sh
}

// A listing made on Windows names the job's drive, with backslashes too.
TEST(CMAKE003, R15_AListingMadeOnWindows) {
    Listing l = listing(R"({"tests":[
 {"name":"eval","command":["J:/jolt/build/test_eval","--data=J:\\jolt\\src\\a b.txt","C:\\tools\\CMAKE.exe"],"properties":[{"name":"WORKING_DIRECTORY","value":"J:/jolt/build/sub"},{"name":"ENVIRONMENT_MODIFICATION","value":["PATH=path_list_prepend:J:\\jolt\\build"]}]},
 {"name":"shell","command":["C:\\Windows\\System32\\cmd.exe","/c","exit 0"],"properties":[]},
 {"name":"lint","command":["C:/Python/python.exe","x.py"],"properties":[]}
]})");
    l.windows = true;
    l.programs = {{"C:/tools/cmake.exe", "host.cmake"}};
    const auto created = CreatedJobs(listJob(), l);
    ASSERT_TRUE(std::holds_alternative<std::vector<jolt::cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<jolt::cmake::native::CreatedJob>>(created);
    const DeclaredJob* e = find(jobs, "eval");
    ASSERT_TRUE(e);
    ASSERT_EQ(e->run.size(), 3u);
    EXPECT_EQ(e->run[0].Plain(), "/jolt/build/test_eval");
    EXPECT_EQ(e->run[1].Plain(), "--data=/jolt/src/a b.txt");
    ASSERT_EQ(e->run[2].segments.size(), 1u);
    EXPECT_EQ(e->run[2].segments[0].text, "host.cmake");
    auto spec = SpecOf(*e);
    ASSERT_TRUE(spec);
    EXPECT_EQ(spec->error, "");
    ASSERT_EQ(spec->steps.size(), 1u);
    EXPECT_EQ(spec->steps[0].cwd, "/jolt/build/sub");
    EXPECT_EQ(Environment({{"Path", "C:/bin"}}, "cmake", spec->steps[0], true),
              (std::vector<std::pair<std::string, std::string>>{{"Path", "/jolt/build;C:/bin"}}));
    ASSERT_TRUE(find(jobs, "shell"));
    EXPECT_EQ(SpecOf(*find(jobs, "shell"))->error, "");
    ASSERT_TRUE(find(jobs, "lint"));
    EXPECT_NE(SpecOf(*find(jobs, "lint"))->error.find("C:/Python/python.exe, a program that isn't in the build, isn't cmd.exe"), std::string::npos)
        << SpecOf(*find(jobs, "lint"))->error;
}

TEST(CMAKE003, R2_ParamsAreChecked) {
    jolt::cxx::FieldValues f;
    f["srcdir"] = Value::Path("calc/src");
    f["data"] = Value::List({Value::Path("calc/other")});
    auto e = Check("cmake.test_list", f, "calc");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "data");
    f["data"] = Value::List({Value::Path("calc/src/tests")});
    EXPECT_FALSE(Check("cmake.test_list", f, "calc"));
    for (const char* bad : {"/abs", "a/../b", ".."}) {
        f["build_files"] = Value::List({Value::String(bad)});
        auto b = Check("cmake.test_list", f, "calc");
        ASSERT_TRUE(b) << bad;
        EXPECT_EQ(b->field, "build_files");
    }
    f["build_files"] = Value::List({Value::String("sub/x.txt")});
    EXPECT_FALSE(Check("cmake.test_list", f, "calc"));
    jolt::cxx::FieldValues m;
    m["timeout_multiplier"] = Value::Int(0);
    auto t = Check("meson.test_list", m, "calc");
    ASSERT_TRUE(t);
    EXPECT_EQ(t->field, "timeout_multiplier");
}

TEST(CMAKE003, R5_EnvironmentAndItsModifications) {
    Step s;
    s.env = {"A=1", "PATH=/p"};
    s.env_mod = {"PATH=path_list_prepend:/x", "B=set:2", "A=unset:", "C=cmake_list_append:c", "PATH=string_append:!", "B=reset:"};
    auto env = Environment({{"HOME", "/h"}, {"A", "0"}}, "cmake", s);
    auto get = [&](const std::string& k) -> std::optional<std::string> {
        for (const auto& [n, v] : env) {
            if (n == k) return v;
        }
        return std::nullopt;
    };
    EXPECT_EQ(get("HOME"), "/h");
    EXPECT_FALSE(get("A"));
    EXPECT_EQ(get("PATH"), "/x:/p!");
    EXPECT_FALSE(get("B"));  // reset to its value after ENVIRONMENT: none
    EXPECT_EQ(get("C"), "c");
    Step m;
    m.env = {"X=y"};
    auto menv = Environment({}, "meson", m);
    EXPECT_NE(std::find(menv.begin(), menv.end(), std::pair<std::string, std::string>{"MESON_TEST_ITERATION", "1"}), menv.end());
}

TEST(CMAKE003, R5_ResultsAreJudgedAsCtestJudgesThem) {
    Step s;
    EXPECT_EQ(Judge("cmake", s, 0, "", "").result, Result::passed);
    EXPECT_EQ(Judge("cmake", s, 1, "", "").result, Result::failed);
    s.will_fail = true;
    EXPECT_EQ(Judge("cmake", s, 1, "", "").result, Result::passed);
    EXPECT_EQ(Judge("cmake", s, 0, "", "").result, Result::failed);
    Step r;
    r.pass_regex = {"ok$"};
    EXPECT_EQ(Judge("cmake", r, 3, "all ok", "").result, Result::passed);
    EXPECT_EQ(Judge("cmake", r, 0, "nope", "").result, Result::failed);
    r.fail_regex = {"ERROR"};
    EXPECT_EQ(Judge("cmake", r, 0, "ERROR ok", "").result, Result::failed);
    Step k;
    k.skip_code = 4;
    k.skip_regex = {"SKIP"};
    EXPECT_EQ(Judge("cmake", k, 4, "", "").result, Result::skipped);
    EXPECT_EQ(Judge("cmake", k, 0, "SKIP me", "").result, Result::skipped);
}

TEST(MESON003, R5_ResultsAreJudgedByProtocol) {
    Step s;
    s.protocol = "exitcode";
    EXPECT_EQ(Judge("meson", s, 0, "", "").result, Result::passed);
    EXPECT_EQ(Judge("meson", s, 77, "", "").result, Result::skipped);
    EXPECT_EQ(Judge("meson", s, 1, "", "").result, Result::failed);
    s.should_fail = true;
    EXPECT_EQ(Judge("meson", s, 1, "", "").result, Result::passed);
    EXPECT_EQ(Judge("meson", s, 0, "", "").result, Result::failed);
    EXPECT_EQ(Judge("meson", s, 99, "", "").result, Result::failed);
    Step t;
    t.protocol = "tap";
    EXPECT_EQ(Judge("meson", t, 0, "", "1..2\nok 1\nok 2\n").result, Result::passed);
    EXPECT_EQ(Judge("meson", t, 0, "", "1..2\nok 1\nnot ok 2\n").result, Result::failed);
    EXPECT_EQ(Judge("meson", t, 0, "", "1..2\nok 1\nnot ok 2 # TODO later\n").result, Result::passed);
    EXPECT_EQ(Judge("meson", t, 0, "", "1..3\nok 1\n").result, Result::failed);
    EXPECT_EQ(Judge("meson", t, 0, "", "1..0\n").result, Result::skipped);
    EXPECT_EQ(Judge("meson", t, 0, "", "1..1\nBail out! no\n").result, Result::failed);
    EXPECT_EQ(Judge("meson", t, 2, "", "1..1\nok 1\n").result, Result::failed);
}

TEST(MESON003, R3_SuitesSelectTestsAndDuplicateNamesTakeTheirSuite) {
    const char* tests = R"([
 {"name":"a","suite":["calc:parse"],"cmd":["/jolt/build/test_eval"],"env":{"K":"v"},"workdir":null,"timeout":5,"protocol":"exitcode","is_parallel":false,"should_fail":false,"depends":["t1"]},
 {"name":"a","suite":["sub:eval"],"cmd":["/jolt/build/test_eval"],"env":{},"workdir":null,"timeout":0,"protocol":"tap","is_parallel":true,"should_fail":true,"depends":[]},
 {"name":"b","suite":["calc:other"],"cmd":["/jolt/build/test_eval"],"env":{},"workdir":null,"timeout":30,"protocol":"exitcode","is_parallel":true,"should_fail":false,"depends":[]}
])";
    DeclaredJob list = listJob("meson.test_list");
    list.fields["timeout_multiplier"] = Value::Int(3);
    Listing l = listing(tests);
    l.targets = R"([{"id":"t1","filename":["/jolt/build/libcalc.so"]}])";
    auto all = std::get<std::vector<jolt::cmake::native::CreatedJob>>(CreatedJobs(list, l));
    ASSERT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0].label, "calc:parse / a");
    EXPECT_EQ(all[1].label, "sub:eval / a");
    EXPECT_EQ(all[0].job.resources.timeout, 15);
    EXPECT_TRUE(ExclusionOf(all[0].job).serial);
    EXPECT_TRUE(std::any_of(all[0].job.inputs.begin(), all[0].job.inputs.end(), [](const Value& v) { return v.text == "build/libcalc.so"; }));
    list.fields["suites"] = Value::List({Value::String("parse"), Value::String("sub:eval")});
    list.fields["exclude_suites"] = Value::List({Value::String("calc:parse")});
    auto some = std::get<std::vector<jolt::cmake::native::CreatedJob>>(CreatedJobs(list, l));
    ASSERT_EQ(some.size(), 1u);
    EXPECT_EQ(some[0].label, "a");
}

TEST(CMAKE003, R9_FailedTestsAreReadFromReports) {
    std::string a = TestReport("cmake", "x<y", Result::failed, "it exited with status 1", "out", 0.1);
    std::string b = TestReport("cmake", "ok", Result::passed, "", "", 0.1);
    EXPECT_EQ(FailedTests(a), std::vector<std::string>{"x<y"});
    EXPECT_TRUE(FailedTests(b).empty());
    EXPECT_EQ(FailedTests(R"(<testsuite><testcase name="t" classname="t" time="0" status="fail"><failure message="Failed"/></testcase></testsuite>)"),
              std::vector<std::string>{"t"});
}

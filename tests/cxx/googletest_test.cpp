// Unit tests of the primitives of rule.googletest.run (CXX-007, CXX-008):
// the commands they make from their fields, the checks of their fields,
// reading listings and reports, merging reports, the googletest.suite jobs a
// listing creates, and the errors of programs that fail.
#include "cxx/googletest.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace jolt;
using dsl::Value;
namespace gt = jolt::cxx::googletest;

namespace {

const Value program = Value::Generated("lib.tests@linux-amd64-gcc/cxx.executable#1", "lib.tests");

cxx::Context context() {
    cxx::Context c;
    c.toolchain = "gcc";
    c.target_os = "linux";
    c.task_name = "unittests";
    c.config_name = "linux-amd64-gcc";
    c.program_task = [](const Value& p) -> std::optional<std::string> {
        if (p == program) return "lib.tests";
        return std::nullopt;
    };
    return c;
}

std::string text(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) s += seg.kind == dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
    return s;
}

std::string args(const std::vector<Value>& run) {
    std::string s;
    for (const auto& a : run) s += (s.empty() ? "" : " ") + text(a);
    return s;
}

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f) {
    auto r = gt::Translate(kind, f, context());
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

// googletest's listing of a program with plain, disabled, parameterized
// and typed tests, as --gtest_list_tests --gtest_output=xml writes it.
const char* listing = R"(<?xml version="1.0" encoding="UTF-8"?>
<testsuites tests="8" name="AllTests">
  <testsuite name="Parser" tests="2">
    <testcase name="Empty" file="t.cpp" line="2" />
    <testcase name="Nested" file="t.cpp" line="3" />
  </testsuite>
  <testsuite name="Lexer" tests="2">
    <testcase name="Numbers" file="t.cpp" line="4" />
    <testcase name="DISABLED_Unicode" file="t.cpp" line="5" />
  </testsuite>
  <testsuite name="Inst/P" tests="2">
    <testcase name="Name/0" value_param="1" file="t.cpp" line="7" />
    <testcase name="Name/1" value_param="2" file="t.cpp" line="7" />
  </testsuite>
  <testsuite name="Typed/0" tests="1">
    <testcase name="Works" type_param="int" file="t.cpp" line="9" />
  </testsuite>
  <testsuite name="DISABLED_Slow" tests="1">
    <testcase name="Takes" file="t.cpp" line="11" />
  </testsuite>
</testsuites>
)";

std::string report(const std::string& suite, const std::string& name, bool failed) {
    std::string tc = failed ? "    <testcase name=\"" + name + "\" status=\"run\" result=\"completed\" time=\"0.25\" classname=\"" + suite +
                                  "\">\n      <failure message=\"t.cpp:3&#x0A;x\" type=\"\"><![CDATA[t.cpp:3\n</testcase> in the output\n]]></failure>\n    "
                                  "</testcase>\n"
                            : "    <testcase name=\"" + name + "\" status=\"run\" result=\"completed\" time=\"0.25\" classname=\"" + suite + "\" />\n";
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites tests=\"1\" failures=\"" + std::string(failed ? "1" : "0") +
           "\" disabled=\"0\" errors=\"0\" time=\"0.25\" name=\"AllTests\">\n  <testsuite name=\"" + suite + "\" tests=\"1\" failures=\"" +
           (failed ? "1" : "0") + "\" disabled=\"0\" skipped=\"0\" errors=\"0\" time=\"0.25\">\n" + tc + "  </testsuite>\n</testsuites>\n";
}

dsl::DeclaredJob listJob(bool disabled = false) {
    dsl::DeclaredJob j;
    j.id = "unittests@linux-amd64-gcc/googletest.run#0";
    j.kind = "googletest.list";
    j.rule = "googletest.run";
    j.outputs = {"lib.tests.list"};
    j.fields["program"] = program;
    j.fields["filter"] = Value::String("*");
    j.fields["disabled"] = Value::Bool(disabled);
    j.fields["repeat"] = Value::Int(3);
    j.fields["brief"] = Value::Bool(true);
    return j;
}

}  // namespace

// ---- CXX-007: googletest.run

TEST(CXX007, TheRunJobRunsItsProgramWithGoogletestsDefaults) {
    cxx::FieldValues f;
    f["program"] = program;
    auto c = translate("googletest.run", f);
    EXPECT_EQ(args(c.run), "<tool:@program> --gtest_filter=* --gtest_output=xml:<out>/lib.tests.xml");
    EXPECT_EQ(c.outputs, std::vector<std::string>{"lib.tests.xml"});
    EXPECT_TRUE(c.inputs.empty()) << "the program is staged as a tool, with its bin artifact";
}

TEST(CXX007, EachParamBecomesItsGoogletestOption) {
    cxx::FieldValues f;
    f["program"] = program;
    f["filter"] = Value::String("Parser*");
    f["repeat"] = Value::Int(3);
    f["shuffle"] = Value::Bool(true);
    f["seed"] = Value::Int(42);
    f["brief"] = Value::Bool(true);
    f["disabled"] = Value::Bool(true);
    f["fail_fast"] = Value::Bool(true);
    auto c = translate("googletest.run", f);
    EXPECT_EQ(args(c.run),
              "<tool:@program> --gtest_filter=Parser* --gtest_repeat=3 --gtest_shuffle --gtest_random_seed=42 --gtest_brief=1 "
              "--gtest_also_run_disabled_tests --gtest_fail_fast --gtest_output=xml:<out>/lib.tests.xml");
}

TEST(CXX007, HostsAreTheHostProgramsOfTheRunAndListJobs) {
    for (const char* kind : {"googletest.run", "googletest.list"}) {
        cxx::FieldValues f;
        f["program"] = program;
        EXPECT_TRUE(translate(kind, f).hosts.empty()) << kind;
        f["hosts"] = Value::List({Value::String("sh"), Value::String("nix-store"), Value::String("sh")});
        EXPECT_EQ(translate(kind, f).hosts, (std::vector<std::string>{"sh", "nix-store"})) << kind;
    }
}

TEST(CXX007, TheSuiteJobsGetTheHostProgramsOfTheirListJob) {
    auto list = listJob();
    list.hosts = {"sh"};
    auto created = gt::CreatedJobs(list, listing);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    for (const auto& cj : std::get<std::vector<cmake::native::CreatedJob>>(created)) EXPECT_EQ(cj.job.hosts, std::vector<std::string>{"sh"});
}

TEST(CXX007, AProgramOfNoRequiredTaskIsAnError) {
    cxx::FieldValues f;
    f["program"] = Value::Path("tools/run.sh");
    auto r = gt::Translate("googletest.run", f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("unittests"), std::string::npos) << std::get<std::string>(r);
}

TEST(CXX007, RepeatAndSeedStayInGoogletestsRanges) {
    auto check = [](const std::string& field, std::int64_t v) {
        cxx::FieldValues f;
        f["program"] = program;
        f[field] = Value::Int(v);
        return gt::Check("googletest.run", f, [](const std::string& n) { return "googletest." + n; });
    };
    EXPECT_FALSE(check("repeat", 1));
    EXPECT_FALSE(check("repeat", 1000));
    auto e = check("repeat", 0);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "repeat");
    EXPECT_EQ(e->message, "googletest.repeat is 0, outside googletest's range: at least 1");
    EXPECT_TRUE(check("repeat", -1));
    EXPECT_FALSE(check("seed", 0));
    EXPECT_FALSE(check("seed", 99999));
    e = check("seed", 100000);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->message, "googletest.seed is 100000, outside googletest's range: between 0 and 99999");
    EXPECT_TRUE(check("seed", -1));
}

TEST(CXX007, AFailedRunNamesTheFailedTestsFromItsReport) {
    dsl::DeclaredJob j;
    j.kind = "googletest.run";
    j.outputs = {"lib.tests.xml"};
    auto r = report("Parser", "Nested", true);
    EXPECT_EQ(gt::Failure(j, 1, r), "a test of \"lib.tests\" failed: Parser.Nested");
    EXPECT_EQ(gt::Failure(j, 1, report("Parser", "Nested", false)),
              "the program of \"lib.tests\" exited with status 1, and its report names no failed test");
}

TEST(CXX007, ARunWithoutAReportGivesItsExitStatusOrSignal) {
    dsl::DeclaredJob j;
    j.kind = "googletest.run";
    j.outputs = {"lib.tests.xml"};
    EXPECT_EQ(gt::Failure(j, 128 + 11, std::nullopt), "the program of \"lib.tests\" wrote no report: it was killed by SIGSEGV");
    EXPECT_EQ(gt::Failure(j, 128 + 6, std::nullopt), "the program of \"lib.tests\" wrote no report: it was killed by SIGABRT");
    EXPECT_EQ(gt::Failure(j, 3, std::nullopt), "the program of \"lib.tests\" wrote no report: it exited with status 3");
}

TEST(CXX007, ReportsAreReadWithTheirFailures) {
    auto parsed = gt::ParseReport(report("Parser", "Nested", true));
    ASSERT_TRUE(std::holds_alternative<std::vector<gt::Suite>>(parsed)) << std::get<std::string>(parsed);
    const auto& suites = std::get<std::vector<gt::Suite>>(parsed);
    ASSERT_EQ(suites.size(), 1u);
    EXPECT_EQ(suites[0].failures, 1);
    ASSERT_EQ(suites[0].cases.size(), 1u);
    EXPECT_TRUE(suites[0].cases[0].failed);
    EXPECT_EQ(gt::FullName(suites[0].cases[0]), "Parser.Nested");
    EXPECT_TRUE(std::holds_alternative<std::string>(gt::ParseReport("not xml")));
}

// ---- CXX-008: googletest.list, googletest.suite and googletest.report

TEST(CXX008, TheListJobListsTheProgramsTestsWithFilterAndDisabled) {
    cxx::FieldValues f;
    f["program"] = program;
    f["filter"] = Value::String("Parser*");
    f["disabled"] = Value::Bool(true);
    f["repeat"] = Value::Int(3);
    auto c = translate("googletest.list", f);
    EXPECT_EQ(args(c.run), "<tool:@program> --gtest_list_tests --gtest_filter=Parser* --gtest_also_run_disabled_tests "
                           "--gtest_output=xml:<out>/lib.tests.list");
    EXPECT_EQ(c.outputs, std::vector<std::string>{"lib.tests.list"});
}

namespace {

std::vector<cmake::native::CreatedJob> createdJobs(const dsl::DeclaredJob& list, const std::string& text) {
    auto created = gt::CreatedJobs(list, text);
    if (auto* e = std::get_if<std::string>(&created)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<std::vector<cmake::native::CreatedJob>>(created);
}

std::vector<std::string> testsOf(const dsl::DeclaredJob& j) {
    std::vector<std::string> out;
    for (const auto& t : j.fields.at("tests").items) out.push_back(t.Plain());
    return out;
}

// A suite job's report of two test cases, as googletest writes it.
std::string twoCases(const std::string& suite, const std::string& a, const std::string& b, bool aFailed, bool bFailed) {
    std::string one = report(suite, a, aFailed), two = report(suite, b, bFailed);
    std::size_t open = two.find("    <testcase "), close = two.find("  </testsuite>");
    std::string second = two.substr(open, close - open);
    std::size_t at = one.find("  </testsuite>");
    std::string out = one.substr(0, at) + second + one.substr(at);
    // The testsuite's counts, as the program writes them.
    std::size_t suiteAt = out.find("<testsuite name=");
    std::size_t p = out.find("tests=\"1\"", suiteAt);
    out.replace(p, 9, "tests=\"2\"");
    p = out.find("failures=\"", suiteAt) + 10;
    out[p] = static_cast<char>('0' + int(aFailed) + int(bFailed));
    return out;
}

}  // namespace

TEST(CXX008, TheListingCreatesOneSuiteJobPerSuiteButNoneForDisabledOnes) {
    auto jobs = createdJobs(listJob(), listing);
    std::vector<std::string> labels;
    for (const auto& cj : jobs) labels.push_back(cj.label);
    // Typed and parameterized suites by their names as googletest prints
    // them, with the prefix and /<n>; DISABLED_Slow has no listed test case.
    EXPECT_EQ(labels, (std::vector<std::string>{"lib.tests Parser", "lib.tests Lexer", "lib.tests Inst/P", "lib.tests Typed/0"}));
    ASSERT_EQ(jobs.size(), 4u);
    EXPECT_EQ(testsOf(jobs[0].job), (std::vector<std::string>{"Parser.Empty", "Parser.Nested"}));
    EXPECT_EQ(testsOf(jobs[1].job), std::vector<std::string>{"Lexer.Numbers"}) << "without the disabled test case";
    EXPECT_EQ(testsOf(jobs[3].job), std::vector<std::string>{"Typed/0.Works"});
    const auto& j = jobs[2].job;
    EXPECT_EQ(j.kind, "googletest.suite");
    EXPECT_EQ(j.id, "unittests@linux-amd64-gcc/googletest.run#0.2");
    EXPECT_EQ(j.fields.at("suite").Plain(), "Inst/P");
    EXPECT_EQ(testsOf(j), (std::vector<std::string>{"Inst/P.Name/0", "Inst/P.Name/1"}));
    EXPECT_EQ(args(j.run),
              "<tool:@program> --gtest_filter=Inst/P.Name/0:Inst/P.Name/1 --gtest_repeat=3 --gtest_brief=1 --gtest_output=xml:<out>/Inst%2FP.xml");
    EXPECT_EQ(j.outputs, std::vector<std::string>{"Inst%2FP.xml"});
    EXPECT_EQ(gt::ProgramTask(j), "lib.tests");
    EXPECT_TRUE(j.inputs.empty()) << "a suite job reads nothing of the listing";
}

TEST(CXX008, DisabledTestCasesAreListedWithDisabledTrue) {
    auto jobs = createdJobs(listJob(true), listing);
    ASSERT_EQ(jobs.size(), 5u);
    EXPECT_EQ(jobs[1].label, "lib.tests Lexer");
    EXPECT_EQ(testsOf(jobs[1].job), (std::vector<std::string>{"Lexer.Numbers", "Lexer.DISABLED_Unicode"}));
    EXPECT_NE(args(jobs[1].job.run).find(" --gtest_filter=Lexer.Numbers:Lexer.DISABLED_Unicode "), std::string::npos);
    EXPECT_NE(args(jobs[1].job.run).find("--gtest_also_run_disabled_tests"), std::string::npos);
    EXPECT_EQ(jobs[4].label, "lib.tests DISABLED_Slow");
}

TEST(CXX008, AListingOfNoTestCaseCreatesNoJob) {
    EXPECT_TRUE(createdJobs(listJob(), "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites tests=\"0\" name=\"AllTests\">\n</testsuites>\n").empty());
}

// A listing with a filter across suites, as *.Empty:*.Numbers gives (S10).
TEST(CXX008, AFilterAcrossSuitesGivesEachSuiteJobOnlyItsListedTestCases) {
    auto jobs = createdJobs(listJob(), R"(<?xml version="1.0" encoding="UTF-8"?>
<testsuites tests="2" name="AllTests">
  <testsuite name="Parser" tests="1">
    <testcase name="Empty" file="t.cpp" line="2" />
  </testsuite>
  <testsuite name="Lexer" tests="1">
    <testcase name="Numbers" file="t.cpp" line="4" />
  </testsuite>
</testsuites>
)");
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_NE(args(jobs[0].job.run).find(" --gtest_filter=Parser.Empty "), std::string::npos) << args(jobs[0].job.run);
    EXPECT_NE(args(jobs[1].job.run).find(" --gtest_filter=Lexer.Numbers "), std::string::npos) << args(jobs[1].job.run);
}

TEST(CXX008, TheSuiteJobsCommandHoldsItsTestCasesAndOptions) {
    cxx::FieldValues f;
    f["program"] = program;
    f["task"] = Value::String("lib.tests");
    f["suite"] = Value::String("Parser");
    f["tests"] = Value::List({Value::String("Parser.Empty")});
    auto one = translate("googletest.suite", f);
    EXPECT_EQ(args(one.run), "<tool:@program> --gtest_filter=Parser.Empty --gtest_output=xml:<out>/Parser.xml");
    f["tests"] = Value::List({Value::String("Parser.Empty"), Value::String("Parser.Nested")});
    f["disabled"] = Value::Bool(true);
    auto two = translate("googletest.suite", f);
    EXPECT_EQ(args(two.run),
              "<tool:@program> --gtest_filter=Parser.Empty:Parser.Nested --gtest_also_run_disabled_tests --gtest_output=xml:<out>/Parser.xml");
    f["tests"] = Value::List({});
    EXPECT_TRUE(std::holds_alternative<std::string>(gt::Translate("googletest.suite", f, context()))) << "a suite job runs at least one test case";
}

TEST(CXX008, TheReportJobReadsItsProgramsListing) {
    cxx::FieldValues f;
    f["program"] = program;
    f["listings"] = Value::List({Value::Generated("x", "other.tests.list"), Value::Generated("y", "lib.tests.list")});
    auto c = translate("googletest.report", f);
    ASSERT_EQ(c.inputs.size(), 1u);
    EXPECT_EQ(c.inputs[0], Value::Generated("y", "lib.tests.list"));
    EXPECT_EQ(c.outputs, std::vector<std::string>{"lib.tests.xml"});
    EXPECT_TRUE(c.run.empty()) << "Jolt merges the reports itself";
}

TEST(CXX008, MergedReportsHoldEveryTestCaseWithATestCountOfTheTestCases) {
    std::string merged;
    // One report per suite job, the first with two test cases.
    auto e = gt::MergeReports({twoCases("Parser", "Empty", "Nested", false, true), report("Lexer", "Numbers", false)}, merged);
    ASSERT_FALSE(e) << *e;
    EXPECT_NE(merged.find("<testsuites tests=\"3\" failures=\"1\""), std::string::npos) << merged;
    EXPECT_NE(merged.find("<testsuite name=\"Parser\" tests=\"2\" failures=\"1\""), std::string::npos) << merged;
    EXPECT_NE(merged.find("<testsuite name=\"Lexer\" tests=\"1\" failures=\"0\""), std::string::npos) << merged;
    auto parsed = gt::ParseReport(merged);
    ASSERT_TRUE(std::holds_alternative<std::vector<gt::Suite>>(parsed)) << std::get<std::string>(parsed);
    std::vector<std::string> names;
    for (const auto& s : std::get<std::vector<gt::Suite>>(parsed)) {
        for (const auto& c : s.cases) names.push_back(gt::FullName(c) + (c.failed ? " failed" : ""));
    }
    EXPECT_EQ(names, (std::vector<std::string>{"Parser.Empty", "Parser.Nested failed", "Lexer.Numbers"}));
}

TEST(CXX008, NoReportsMergeIntoAReportOfNoTestCase) {
    std::string merged;
    ASSERT_FALSE(gt::MergeReports({}, merged));
    EXPECT_NE(merged.find("<testsuites tests=\"0\""), std::string::npos) << merged;
    auto parsed = gt::ParseReport(merged);
    ASSERT_TRUE(std::holds_alternative<std::vector<gt::Suite>>(parsed));
    EXPECT_TRUE(std::get<std::vector<gt::Suite>>(parsed).empty());
}

TEST(CXX008, ShuffleSeedAndFailFastAreErrorsWithParallel) {
    auto check = [](const std::string& field, Value v) {
        cxx::FieldValues f;
        f["program"] = program;
        f[field] = std::move(v);
        return gt::Check("googletest.list", f, [](const std::string& n) { return "googletest." + n; });
    };
    for (auto [field, v] : {std::pair{"shuffle", Value::Bool(true)}, std::pair{"seed", Value::Int(42)}, std::pair{"fail_fast", Value::Bool(true)}}) {
        auto e = check(field, v);
        ASSERT_TRUE(e) << field;
        EXPECT_EQ(e->field, field);
        EXPECT_NE(e->message.find("googletest." + std::string(field)), std::string::npos) << e->message;
        EXPECT_NE(e->message.find("googletest.parallel"), std::string::npos) << e->message;
    }
    EXPECT_FALSE(check("shuffle", Value::Bool(false)));
    EXPECT_FALSE(check("seed", Value::Int(0)));
    EXPECT_FALSE(check("fail_fast", Value::Bool(false)));
}

TEST(CXX008, AFailedSuiteJobNamesEachFailedTestCase) {
    auto jobs = createdJobs(listJob(), listing);
    ASSERT_FALSE(jobs.empty());
    const auto& j = jobs[0].job;
    EXPECT_EQ(jobs[0].label, "lib.tests Parser") << "the job's name names the suite";
    EXPECT_EQ(gt::Failure(j, 1, twoCases("Parser", "Empty", "Nested", false, true)), "a test of \"lib.tests\" failed: Parser.Nested");
    EXPECT_EQ(gt::Failure(j, 1, twoCases("Parser", "Empty", "Nested", true, true)), "2 tests of \"lib.tests\" failed: Parser.Empty, Parser.Nested");
    EXPECT_EQ(gt::Failure(j, 128 + 11, std::nullopt), "the program of \"lib.tests\" wrote no report: it was killed by SIGSEGV");
}

TEST(CXX008, AFailedListingNamesTheProgramsTaskAndExitStatus) {
    EXPECT_EQ(gt::Failure(listJob(), 1, std::nullopt), "the program of \"lib.tests\" exited with status 1 when listing its tests");
}

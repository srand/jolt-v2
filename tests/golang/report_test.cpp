// Unit tests of the reports of rule.go.test (GO-002): go test -json's
// events converted into a JUnit XML report, and the reports of go.test
// jobs merged as the go.report job merges them.
#include "golang/report.hpp"

#include "cxx/googletest.hpp"

#include <gtest/gtest.h>

using namespace jolt::golang;
namespace googletest = jolt::cxx::googletest;

namespace {

// go test -json of two packages: parse with a passing test, a failed
// subtest and a skipped test; store with a passing test.
const char* events = R"({"Time":"2026-12-01T10:00:00Z","Action":"start","Package":"example.com/svc/parse"}
{"Action":"run","Package":"example.com/svc/parse","Test":"TestSplit"}
{"Action":"output","Package":"example.com/svc/parse","Test":"TestSplit","Output":"=== RUN   TestSplit\n"}
{"Action":"pass","Package":"example.com/svc/parse","Test":"TestSplit","Elapsed":0.01}
{"Action":"run","Package":"example.com/svc/parse","Test":"TestEscape"}
{"Action":"run","Package":"example.com/svc/parse","Test":"TestEscape/quotes"}
{"Action":"output","Package":"example.com/svc/parse","Test":"TestEscape/quotes","Output":"    parse_test.go:12: got \"a<b\", want \"a&lt;b\"\n"}
{"Action":"fail","Package":"example.com/svc/parse","Test":"TestEscape/quotes","Elapsed":0}
{"Action":"fail","Package":"example.com/svc/parse","Test":"TestEscape","Elapsed":0.02}
{"Action":"run","Package":"example.com/svc/parse","Test":"TestSlow"}
{"Action":"output","Package":"example.com/svc/parse","Test":"TestSlow","Output":"    parse_test.go:20: skipped in -short mode\n"}
{"Action":"skip","Package":"example.com/svc/parse","Test":"TestSlow","Elapsed":0}
{"Action":"output","Package":"example.com/svc/parse","Output":"FAIL\n"}
{"Action":"fail","Package":"example.com/svc/parse","Elapsed":0.5}
{"Action":"start","Package":"example.com/svc/store"}
{"Action":"run","Package":"example.com/svc/store","Test":"TestPut"}
{"Action":"pass","Package":"example.com/svc/store","Test":"TestPut","Elapsed":0.003}
{"Action":"pass","Package":"example.com/svc/store","Elapsed":0.2}
)";

std::vector<PackageResult> parsed(std::string_view text) {
    auto r = ParseTestEvents(text);
    EXPECT_TRUE((std::holds_alternative<std::vector<PackageResult>>(r))) << (r.index() ? std::get<1>(r) : "");
    return r.index() ? std::vector<PackageResult>{} : std::get<0>(r);
}

}  // namespace

TEST(GO002, TestEventsGiveEachPackagesTestsAndHowTheyEnded) {
    auto p = parsed(events);
    ASSERT_EQ(p.size(), 2u);
    EXPECT_EQ(p[0].name, "example.com/svc/parse");
    EXPECT_EQ(p[0].action, "fail");
    EXPECT_DOUBLE_EQ(p[0].elapsed, 0.5);
    ASSERT_EQ(p[0].tests.size(), 4u);
    EXPECT_EQ(p[0].tests[0].name, "TestSplit");
    EXPECT_EQ(p[0].tests[0].action, "pass");
    EXPECT_EQ(p[0].tests[2].name, "TestEscape/quotes");
    EXPECT_NE(p[0].tests[2].output.find("parse_test.go:12"), std::string::npos);
    EXPECT_EQ(p[0].tests[3].action, "skip");
    EXPECT_EQ(p[1].action, "pass");
}

TEST(GO002, LinesThatArentEventsAreSkipped) {
    auto p = parsed("# example.com/svc/parse\nparse.go:3:1: syntax error\n{\"Action\":\"fail\",\"Package\":\"example.com/svc/parse\",\"Elapsed\":0}\n");
    ASSERT_EQ(p.size(), 1u);
    EXPECT_EQ(p[0].action, "fail");
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseTestEvents("{\"Package\":\"p\"}\n")));
}

TEST(GO002, BuildOutputOfGo124IsThePackagesOutput) {
    auto p = parsed(R"({"ImportPath":"example.com/svc/parse [example.com/svc/parse.test]","Action":"build-output","Output":"parse.go:3:1: syntax error\n"}
{"ImportPath":"example.com/svc/parse [example.com/svc/parse.test]","Action":"build-fail"}
{"Action":"start","Package":"example.com/svc/parse"}
{"Action":"output","Package":"example.com/svc/parse","Output":"FAIL\texample.com/svc/parse [build failed]\n"}
{"Action":"fail","Package":"example.com/svc/parse","Elapsed":0,"FailedBuild":"example.com/svc/parse [example.com/svc/parse.test]"}
)");
    ASSERT_EQ(p.size(), 1u);
    EXPECT_NE(p[0].output.find("syntax error"), std::string::npos) << p[0].output;
    EXPECT_EQ(p[0].action, "fail");
}

TEST(GO002, TheJUnitReportHasASuitePerPackageAndACasePerTest) {
    std::string xml = JUnit(parsed(events));
    auto suites = googletest::ParseReport(xml);
    ASSERT_TRUE((std::holds_alternative<std::vector<googletest::Suite>>(suites))) << xml;
    const auto& s = std::get<std::vector<googletest::Suite>>(suites);
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].name, "example.com/svc/parse");
    EXPECT_EQ(s[0].failures, 2);
    EXPECT_EQ(s[0].skipped, 1);
    ASSERT_EQ(s[0].cases.size(), 4u);
    EXPECT_FALSE(s[0].cases[0].failed);
    EXPECT_TRUE(s[0].cases[1].failed);
    EXPECT_TRUE(s[0].cases[2].failed);
    EXPECT_FALSE(s[0].cases[3].failed);
    EXPECT_EQ(s[1].cases.size(), 1u);
    EXPECT_NE(xml.find("<testsuites tests=\"5\" failures=\"2\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("classname=\"example.com/svc/parse\""), std::string::npos) << xml;
    // The output is escaped.
    EXPECT_NE(xml.find("got &quot;a&lt;b&quot;, want &quot;a&amp;lt;b&quot;"), std::string::npos) << xml;
    EXPECT_NE(xml.find("<skipped message="), std::string::npos) << xml;
}

TEST(GO002, APackageThatFailsWithoutAFailedTestGetsAFailedCase) {
    auto p = parsed("{\"Action\":\"output\",\"Package\":\"p\",\"Output\":\"panic: boom\\n\"}\n{\"Action\":\"fail\",\"Package\":\"p\",\"Elapsed\":0.1}\n");
    std::string xml = JUnit(p);
    auto s = std::get<std::vector<googletest::Suite>>(googletest::ParseReport(xml));
    ASSERT_EQ(s.size(), 1u);
    ASSERT_EQ(s[0].cases.size(), 1u);
    EXPECT_EQ(s[0].cases[0].name, "p");
    EXPECT_TRUE(s[0].cases[0].failed);
    EXPECT_NE(xml.find("panic: boom"), std::string::npos);
    EXPECT_EQ(FailedTests(p), (std::vector<std::pair<std::string, std::string>>{{"p", ""}}));
}

TEST(GO002, FailedTestsNamesTheInnermostFailedTestsOfEachPackage) {
    EXPECT_EQ(FailedTests(parsed(events)), (std::vector<std::pair<std::string, std::string>>{{"example.com/svc/parse", "TestEscape/quotes"}}));
    // A test that never ended, as when the package's binary crashed.
    auto p = parsed("{\"Action\":\"run\",\"Package\":\"p\",\"Test\":\"TestHang\"}\n{\"Action\":\"fail\",\"Package\":\"p\",\"Elapsed\":1}\n");
    EXPECT_EQ(FailedTests(p), (std::vector<std::pair<std::string, std::string>>{{"p", "TestHang"}}));
}

TEST(GO002, MergedReportsHoldEveryTestOfEachJob) {
    auto p = parsed(events);
    std::string a = JUnit({p[0]}), b = JUnit({p[1]}), merged;
    ASSERT_EQ(MergeReports({a, b}, merged), std::nullopt);
    auto s = std::get<std::vector<googletest::Suite>>(googletest::ParseReport(merged));
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].cases.size() + s[1].cases.size(), 5u);
    EXPECT_NE(merged.find("<testsuites tests=\"5\" failures=\"2\""), std::string::npos) << merged;
    auto e = MergeReports({a, "not xml"}, merged);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("go.test job 2"), std::string::npos) << *e;
}

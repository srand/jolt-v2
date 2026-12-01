// The reports of rule.go.test (GO-002): the JSON events go test -json
// writes, converted into a JUnit XML report in the format of
// rule.googletest.run's (CXX-007), and the reports of go.test jobs merged
// into the one report of the task, as the go.report job does.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::golang {

// A test of a package, as go test -json reports it: its name (Test,
// Test/sub for a subtest), how it ended, its time and its output.
struct TestResult {
    std::string name;
    std::string action;  // pass, fail or skip; "" if it never ended
    double elapsed = 0;
    std::string output;
};

// A package and its tests, in the order go test started them.
struct PackageResult {
    std::string name;    // its import path
    std::string action;  // pass, fail or skip (no test files); "" if it never ended
    double elapsed = 0;
    std::string output;  // the package's own output, not its tests'
    std::vector<TestResult> tests;
};

// The packages of go test -json's output, in their order. Lines that
// aren't JSON objects, such as a build error go writes as plain text, are
// skipped; an object that isn't an event, without a string Action, is an
// error naming its line.
std::variant<std::vector<PackageResult>, std::string> ParseTestEvents(std::string_view json_lines);

// The JUnit XML report of the packages: a testsuite per package, named by
// its import path, with a testcase per test, whose classname is the
// package; a failed test has a failure element holding its output, a
// skipped one a skipped element. A package that failed without a failed
// test, as when it doesn't build, gets a failed testcase named after the
// package, holding the package's output. In the format of
// rule.googletest.run's reports (CXX-007), so they merge alike.
std::string JUnit(const std::vector<PackageResult>& packages);

// One report from the reports of a task's go.test jobs, in their order,
// as the go.report job merges them (GO-002); or why one can't be read.
std::optional<std::string> MergeReports(const std::vector<std::string>& reports, std::string& merged);

// The failed tests of the packages, as package and test name ("" for a
// package that failed without a failed test), for the build's error
// (GO-002). A subtest that failed is named with its parent, which fails too;
// only the innermost failed tests are listed.
std::vector<std::pair<std::string, std::string>> FailedTests(const std::vector<PackageResult>& packages);

}  // namespace jolt::golang

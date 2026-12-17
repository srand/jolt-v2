// The primitives of rule.googletest.run (CXX-007, CXX-008): googletest.run,
// which runs a googletest program once and writes its JUnit XML report;
// googletest.list, which lists the program's test cases and creates one
// googletest.suite job per test suite (ADR-0004); googletest.suite, which
// runs the listed test cases of one suite; and googletest.report, which Jolt
// runs itself, merging the reports of a program's googletest.suite jobs
// into one.
//
// The program is the program of the bin artifact of a task the task
// requires (CXX-003), staged with its whole bin artifact as the tool
// ProgramTool, so that the shared libraries beside it are found.
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::cxx::googletest {

// The name of the tool under which a job's program and the rest of its bin
// artifact are staged; not a name a rule's tool can have.
inline constexpr const char* ProgramTool = "@program";

// googletest.run, googletest.list, googletest.suite or googletest.report.
bool IsPrimitive(const std::string& kind);

// Whether a job of this kind runs its program: all but googletest.report.
bool RunsProgram(const std::string& kind);

const std::vector<FieldDecl>& Fields(const std::string& kind);

// A field's value that can't be used, and why.
struct FieldError {
    std::string field;
    std::string message;
};

// A job's fields checked where the task sets them: googletest.repeat at
// least 1 and googletest.seed between 0 and 99999 (CXX-007); for
// googletest.list, no googletest.shuffle, googletest.seed or
// googletest.fail_fast, which googletest.parallel = true rules out
// (CXX-008). names gives the name messages call a field by: the rule param
// that sets it, as googletest.repeat; by default the field's own.
std::optional<FieldError> Check(const std::string& kind, const FieldValues& fields,
                                const std::function<std::string(const std::string&)>& names = {});

// The command of a job; ctx.program_task names the task whose program it
// runs, except for googletest.suite, which has the field task.
std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx);

// The task whose program a job runs, as its outputs and fields name it.
std::string ProgramTask(const dsl::DeclaredJob& job);

// A test case of a JUnit XML report, or of the listing googletest writes
// for --gtest_list_tests.
struct TestCase {
    std::string suite;  // as googletest names it: Suite, Prefix/Suite, Suite/0
    std::string name;   // Name, or Name/0
    bool failed = false;
    std::string xml;    // the testcase element as written
};

struct Suite {
    std::string name;
    std::int64_t failures = 0, disabled = 0, skipped = 0, errors = 0;
    double time = 0;
    std::vector<TestCase> cases;
};

// The suites of a report or listing, in their order, or why it can't be read.
std::variant<std::vector<Suite>, std::string> ParseReport(const std::string& xml);

// The file in which Jolt's coverage helper says why a job of a coverage
// configuration failed once its tests passed (COVERAGE-001 rule 4).
std::string CoverageErrorFile(const dsl::DeclaredJob& job);

// Suite.Name, as googletest prints it.
std::string FullName(const TestCase& c);

// Whether googletest runs the test case only with
// --gtest_also_run_disabled_tests: its suite's or its own name starts with
// DISABLED_, also after a prefix and "/".
bool Disabled(const TestCase& c);

// One report from the reports of a program's googletest.suite jobs, in
// their order: every test case of each, by suite, with a test count equal
// to the number of test cases, which is the number of listed test cases
// (CXX-008); or why one can't be read.
// job names the kind of job whose report can't be read in an error, as
// "suite job".
std::optional<std::string> MergeReports(const std::vector<std::string>& reports, std::string& merged, const std::string& job = "suite job");

// The googletest.suite jobs a googletest.list job creates from its listing:
// one for each test suite with at least one listed test case, which runs
// exactly those test cases; a disabled test case is listed only when the
// field disabled is true (CXX-008). Their ids follow the list job's.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const std::string& listing);

// Why a job whose program exited with exit_code (128 + the signal if a
// signal ended it) failed: the failed tests its report names, or, without a
// report, that there is none, with the exit status or signal.
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report);

// The environment a googletest.run, googletest.list or googletest.suite
// job runs its program with when the program was built with sanitizers
// (CXX-011 rule 5): ASAN_OPTIONS, UBSAN_OPTIONS and TSAN_OPTIONS for those
// of its sanitizers they are for, so that a report ends the program with a
// non-zero status; detect_leaks=0 when os is macos.
std::vector<std::pair<std::string, std::string>> SanitizerEnvironment(const std::vector<std::string>& sanitizers, const std::string& os);

// The sanitizers its job's field sanitizers names (CXX-011 rule 5).
std::vector<std::string> SanitizersOf(const dsl::DeclaredJob& job);

}  // namespace jolt::cxx::googletest

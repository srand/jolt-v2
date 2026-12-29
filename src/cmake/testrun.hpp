// The primitives of rule.cmake.test (CMAKE-003) and rule.meson.test
// (MESON-003), which run the tests a CMake or Meson project declares
// against the build of the task's earlier use rule.cmake or use rule.meson
// line, in its default mode (CMAKE-002, MESON-002):
//
//   <tool>.test_list    lists the tests, with ctest --show-only=json-v1 or
//                       meson introspect --tests, and creates one
//                       <tool>.test job per test (ADR-0004);
//   <tool>.test         runs one test's command, with the setup and cleanup
//                       tests of its fixtures, and judges it as ctest or
//                       meson test would; Jolt writes its JUnit report;
//   <tool>.test_all     runs ctest or meson test for every test in one job;
//   <tool>.test_report  merges the reports into <task>.xml (Jolt runs it).
//
// The two rules share everything but how a listing is read and how a
// test's result is judged.
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cmake::testrun {

bool IsPrimitive(const std::string& kind);
bool IsList(const std::string& kind);    // cmake.test_list, meson.test_list
bool IsTest(const std::string& kind);    // cmake.test, meson.test
bool IsAll(const std::string& kind);     // cmake.test_all, meson.test_all
bool IsReport(const std::string& kind);  // cmake.test_report, meson.test_report
// cmake or meson.
std::string ToolOf(const std::string& kind);

const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The params' values checked where the task sets them (CMAKE-003 rule 2,
// MESON-003 rule 2): a test_data entry outside srcdir, a test_build_files
// entry that is absolute or has a '..' segment, a test_timeout_multiplier
// less than 1.
std::optional<native::FieldError> Check(const std::string& kind, const cxx::FieldValues& fields, const std::string& task,
                                        const std::function<std::string(const std::string&)>& names = {});

std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The list job's outputs: the listing, which stands for the reports of the
// jobs it creates where another job reads it (ADR-0004), and the same
// listing kept under another name, which the report job reads to find the
// tests that got no job (CMAKE-003 rule 9); and meson's targets.
std::string ListingFile(const std::string& kind);
std::string KeptListingFile(const std::string& kind);
inline constexpr const char* KeptListingExt = ".listed";
inline constexpr const char* MesonTargetsFile = "meson.targets";
// The test_all job's report.
std::string AllReportFile(const std::string& kind);
// Where meson test writes its JUnit report, below the job's ${out}.
inline constexpr const char* MesonJunit = "build/meson-logs/testlog.junit.xml";
// The file of a test job's ${tmp} that describes its commands (Spec), which
// its fingerprint covers.
inline constexpr const char* SpecFile = "jolt-test.json";

// What CreatedJobs needs to know besides the listing.
struct Listing {
    std::string tests;    // the listing
    std::string targets;  // meson introspect --targets, for meson
    // Whether a file below the build directory, by its path relative to it,
    // is in the configure job's artifact.
    std::function<bool(const std::string& rel)> configured;
    // The outputs of the imported jobs, by their paths relative to the
    // build directory.
    std::map<std::string, dsl::Value> outputs;
    // Host programs a command may run, by their absolute paths, with the
    // placeholders that stand for them.
    std::vector<std::pair<std::string, std::string>> programs;
    // Whether a file or directory below srcdir, by its path relative to it,
    // exists.
    std::function<bool(const std::string& rel)> source;
    // For a test whose listing has no command, as ctest leaves it out when
    // it can't find the program in the job's sandbox: the program its
    // add_test names, as the machine's PATH finds it ("" if unknown).
    std::function<std::string(const std::string& test)> program;
    // The listing was made on Windows: its paths are those of the job's
    // drive (native::Seen), with / or \ between their parts.
    bool windows = false;
};

std::variant<std::vector<native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& list, const Listing& l);

// One command a test job runs: a setup test, the test or a cleanup test.
struct Step {
    std::string name;  // the test's
    std::string role;  // setup, test or cleanup
    std::string cwd;
    std::vector<std::string> env;      // NAME=VALUE, added
    std::vector<std::string> env_mod;  // ctest's ENVIRONMENT_MODIFICATION
    // ctest's judgement (CMAKE-003 rule 5).
    bool will_fail = false;
    std::vector<std::string> pass_regex, fail_regex, skip_regex;
    std::optional<int> skip_code;
    // meson's (MESON-003 rule 5).
    std::string protocol;
    bool should_fail = false;
};

struct Spec {
    std::string tool;
    std::string test;   // its name in reports
    std::string error;  // why the job fails without running
    std::vector<Step> steps;
};

std::string EncodeSpec(const Spec& s);
std::variant<Spec, std::string> DecodeSpec(const std::string& text);
// A test job's spec, from its files.
std::optional<Spec> SpecOf(const dsl::DeclaredJob& job);

// The job's environment with a step's ENVIRONMENT, ENVIRONMENT_MODIFICATION
// or meson env applied. On Windows ; stands between the paths of a list and
// a variable's name matches in any case.
std::vector<std::pair<std::string, std::string>> Environment(std::vector<std::pair<std::string, std::string>> base, const std::string& tool, const Step& s,
                                                             bool windows = false);

enum class Result { passed, failed, skipped };
struct Judged {
    Result result = Result::passed;
    std::string why;  // for a failure
};
// output is stdout and stderr together, out stdout alone (meson's TAP).
Judged Judge(const std::string& tool, const Step& s, int exit_code, const std::string& output, const std::string& out);

// A report of one test case.
std::string TestReport(const std::string& tool, const std::string& test, Result r, const std::string& message, const std::string& output, double seconds);
// The tests of a listing that get no job, which the report holds as
// skipped: ctest's DISABLED ones.
std::vector<std::string> NotRun(const std::string& kind, const std::string& listing);
std::string SkippedReport(const std::string& tool, const std::vector<std::string>& tests);
// The names of the failed test cases of a JUnit report.
std::vector<std::string> FailedTests(const std::string& report);

// The keys under which tests of a task instance wait for each other
// (CMAKE-003 rule 5, MESON-003 rule 5): whether the test runs alone among
// them, and the resource locks it holds.
struct Exclusion {
    bool serial = false;
    std::vector<std::string> locks;
};
Exclusion ExclusionOf(const dsl::DeclaredJob& job);

// Fields of a created test job that the session reads: the test's
// TIMEOUT or timeout, its PROCESSORS, or -1.
inline constexpr const char* TimeoutField = "test_timeout";
inline constexpr const char* CpusField = "test_cpus";

}  // namespace jolt::cmake::testrun

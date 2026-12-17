// The primitives of rule.pytest (PYTHON-002): pytest.test, which runs
// pytest on the task's paths, or on one test file, and writes a JUnit XML
// report; pytest.list, which collects the tests and creates one pytest.test
// job per test file (ADR-0004); and pytest.report, which Jolt runs itself,
// merging the reports of the pytest.test jobs into the task's report, as
// googletest.report does (CXX-008).
//
// pytest runs with the interpreter and environment of the configuration's
// python toolchain (PYTHON-001 rule 9), through RunnerScript, which runs it
// as python -m pytest does, with the recipe directory first on sys.path.
#pragma once

#include "cmake/native.hpp"
#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::python {

// pytest.list, pytest.test or pytest.report.
bool IsPytest(const std::string& kind);

// Whether a job of the kind runs pytest: pytest.list and pytest.test.
bool RunsPytest(const std::string& kind);

const std::vector<cxx::FieldDecl>& PytestFields(const std::string& kind);

// The command of a job: for pytest.test, of the field file if it is set,
// else of the field paths, relative to ctx.task_dir.
std::variant<cxx::Command, std::string> TranslatePytest(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The script in a job's ${tmp} that runs pytest:
//   jolt-pytest.py <listing or -> <pytest's arguments>...
// With a listing, the node ids of the collected tests are written to it.
// pytest's exit status 5, no tests collected, is 0 (PYTHON-002 rule 6).
inline constexpr const char* RunnerFile = "jolt-pytest.py";
std::string_view RunnerScript();

// The pytest.test jobs a pytest.list job creates from its listing (one node
// id per line): one per test file with at least one collected test, named
// by the file's path relative to the recipe directory. Their ids follow
// the list job's.
std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedPytestJobs(const dsl::DeclaredJob& list, const std::string& listing);

// The node ids of the failed and erroring tests of a JUnit XML report
// that pytest wrote with junit_family=xunit1: tests/test_parse.py::test_empty.
std::vector<std::string> FailedNodeIds(const std::string& report);

// Why a pytest job that exited with exit_code failed: for pytest.test, the
// failed tests its report names; for pytest.list, its exit status and
// output.
std::string PytestFailure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output);

}  // namespace jolt::python

// Jolt's coverage helper (COVERAGE-001 rule 4), which runs a test program
// in a test job's sandbox and converts the coverage data it writes into
// Jolt's (coverage.hpp), and the names the test jobs' commands and the
// instrumented compiles share.
#pragma once

#include <optional>
#include <string>

namespace jolt::coverage {

// Where the helper is in a job's sandbox: this executable, which answers
// under that name (ProgramMain).
inline constexpr const char* HelperPath = "/jolt/coverage/bin/jolt-coverage";
// The placeholders of the helper and of the toolchain's coverage tools in a
// test job's command.
inline constexpr const char* HelperPlaceholder = "coverage.helper";
inline constexpr const char* GcovPlaceholder = "toolchain.gcov";
inline constexpr const char* ProfdataPlaceholder = "toolchain.llvm_profdata";
inline constexpr const char* LlvmCovPlaceholder = "toolchain.llvm_cov";

// The fixed directory below which gcc's instrumented objects name their
// data files: <DataDir>/<TaskKey(task)>/<object without .o>.gcda. The test
// job's program writes them below its own output directory instead
// (GCOV_PREFIX), where the task and object tell them apart.
inline constexpr const char* DataDir = "/jolt/coverage";
// The number of its elements in the path a program's objects have: on macOS
// /private/tmp/jolt-job-<zeros>/coverage (SANDBOX-001 rule 18).
#if defined(__APPLE__)
inline constexpr const char* DataDirElements = "4";
#else
inline constexpr const char* DataDirElements = "2";
#endif

// A task's name as one part of a path: characters other than letters,
// digits, '.', '-' and '_' percent-encoded.
std::string TaskKey(const std::string& task);

// The helper's main, when this executable is started as jolt-coverage;
// nothing otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::coverage

// The primitives of the Zig rules rule.zig.executable, rule.zig.library
// (ZIG-001) and rule.zig.test (ZIG-002): zig.build and zig.test.
//
// Both run the configuration's zig toolchain in the job's sandbox through
// Jolt's Zig helper: this executable, at HelperPath, which answers under
// that name (ProgramMain). The helper points zig's caches at the job's
// temp directory (ZIG_LOCAL_CACHE_DIR, ZIG_GLOBAL_CACHE_DIR), runs zig and,
// for a zig.test job, writes the JUnit XML report of the tests the test
// binary ran.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::zig {

// zig.build or zig.test.
bool IsPrimitive(const std::string& kind);

// The fields of a kind of IsPrimitive.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The target a job builds for (ZIG-001 rule 5): the toolchain definition's
// target, if it sets one; otherwise <arch>-<os> of the configuration's,
// freestanding for the os none. An error for an arch Zig has no target
// for without a definition's target, naming the task, the configuration
// and its arch. The abi isn't part of it: with cc = true in a
// configuration that names a C/C++ toolchain, the executor appends that
// toolchain's environment (AbiPlaceholder).
std::variant<std::string, std::string> Target(const cxx::Context& ctx);

// The command of a job of the kind: zig build-exe, zig build-lib or zig
// test on its root, with its outputs and declared inputs (ZIG-001 rules 4
// to 8, ZIG-002 rules 2 and 3); an error for a zig.test job that doesn't
// run on its execution platform (ZIG-002 rule 5).
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// Where the helper is in a job's sandbox, and the placeholders of the zig
// executable and of the helper in its command.
inline constexpr const char* HelperPath = "/jolt/zig/bin/jolt-zig";
inline constexpr const char* ZigPlaceholder = "zig";
inline constexpr const char* HelperPlaceholder = "zig.helper";
// The placeholder after the target's <arch>-<os> in a job with cc = true in
// a configuration that names a C/C++ toolchain: "-" and the environment of
// that toolchain's target (gnu, musl, msvc ...), which the executor puts
// in its place before the job's fingerprint is computed (ZIG-001 rule 5).
inline constexpr const char* AbiPlaceholder = "zig.abi";

// Why a zig.build or zig.test job whose zig exited with exit_code failed:
// zig's output for a build; for a test, the failed tests its report names,
// or zig's output if the tests didn't run (ZIG-001 rule 9, ZIG-002 rule 4).
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output);

// The helper's main, when this executable is started as jolt-zig; nothing
// otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

// ---- the helper's parts, for tests

// One test that zig test's test binary ran, as it printed it: its name as
// zig names it (main.test.parse empty input), and whether it passed,
// failed (with zig's error name and what followed, its stack trace) or was
// skipped (error.SkipZigTest).
struct TestResult {
    std::string name;
    enum class Status { passed, failed, skipped } status = Status::passed;
    std::string error;   // a failed test's error name, as TestUnexpectedResult
    std::string output;  // what followed: a failed test's stack trace
};

// The tests that zig test's output names, in the order they ran: the
// lines "<n>/<total> <name>..." of its test binary, each followed by OK,
// SKIP or FAIL (<error>), possibly after what the test printed. A test
// with none of them, as one that crashed, failed.
std::vector<TestResult> ParseTestOutput(const std::string& output);

// The JUnit XML report of the tests, in one suite named suite.
std::string JUnit(const std::string& suite, const std::vector<TestResult>& tests);

}  // namespace jolt::zig

// The test program's main: also the sandbox's PID 1 when the sandbox tests
// start it again (ADR-0008), the command the tests run in sandboxes, and
// Jolt's pkg-config in the jobs they run (PKGCONFIG-001).
#include "coverage/helper.hpp"
#include "engine/execute.hpp"
#include "lint/lint.hpp"
#include "cxx/splitdebug.hpp"
#include "golang/primitives.hpp"
#include "rust/primitives.hpp"
#include "zig/primitives.hpp"
#include "dotnet/primitives.hpp"
#include "java/primitives.hpp"
#include "node/primitives.hpp"
#include "engine/launcher.hpp"
#include "pkgconfig/pkgconfig.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <string>

namespace {

// Says of a failed test that an audit in it asked to build again, as macOS
// didn't log every denial: scripts/windows_tests.py then runs it again. The
// tests themselves don't all show what a build failed with.
class SaysWhenToRunAgain : public testing::EmptyTestEventListener {
    int before_ = 0;
    void OnTestStart(const testing::TestInfo&) override { before_ = jolt::sandbox::UnreadAudits(); }
    void OnTestEnd(const testing::TestInfo& info) override {
        if (info.result()->Failed() && jolt::sandbox::UnreadAudits() > before_) ADD_FAILURE() << "macOS didn't log every denial made while it ran; build it again";
    }
};

int run(int argc, char** argv) {
    if (auto code = jolt::pkgconfig::ProgramMain(argc, argv)) return *code;
    if (auto code = jolt::engine::LauncherMain(argc, argv)) return *code;
    // Started as jolt-go, Jolt's Go helper, in a Go job's sandbox (GO-001).
    if (auto code = jolt::golang::ProgramMain(argc, argv)) return *code;
    // Started as jolt-rust, Jolt's Rust helper, in a Rust job's sandbox (RUST-001).
    if (auto code = jolt::rust::ProgramMain(argc, argv)) return *code;
    // Started as jolt-zig, Jolt's Zig helper, in a Zig job's sandbox (ZIG-001).
    if (auto code = jolt::zig::ProgramMain(argc, argv)) return *code;
    // Started as jolt-dotnet, Jolt's .NET helper, in a .NET job's sandbox
    // (DOTNET-003).
    if (auto code = jolt::dotnet::ProgramMain(argc, argv)) return *code;
    // Started as jolt-java, Jolt's Java helper, in a Java job's sandbox (JAVA-003).
    if (auto code = jolt::java::ProgramMain(argc, argv)) return *code;
    if (auto code = jolt::node::ProgramMain(argc, argv)) return *code;
    // Started as jolt-coverage, Jolt's coverage helper, in a test job's sandbox (COVERAGE-001).
    if (auto code = jolt::coverage::ProgramMain(argc, argv)) return *code;
    // Started as jolt-lint, Jolt's lint helper, in a lint.run job's sandbox (LINT-001).
    if (auto code = jolt::lint::ProgramMain(argc, argv)) return *code;
    // Started as jolt-split-debug, Jolt's helper that splits debug information, in a link job's sandbox (CXX-015).
    if (auto code = jolt::cxx::SplitDebugMain(argc, argv)) return *code;
    if (auto code = jolt::sandbox::InitMain(argc, argv)) return *code;
    // The tests' own command, which their sandboxes and jobs run.
    if (auto code = jolt::testing::HelperMain(argc, argv)) return *code;
    // The user's own files in $XDG_CONFIG_HOME/jolt, such as client.conf
    // (DSL-026), machine.conf and the token file, are never read: the
    // tests' is a directory that doesn't exist. Tests give their own.
    std::string xdg = jolt::testing::Join(jolt::testing::TempDir(), "jolt-tests-no-config-" + std::to_string(gopp::os::Getpid()));
    gopp::os::Setenv("XDG_CONFIG_HOME", xdg);
    // The tests' builds audit unless they say (SANDBOX-011): every job the
    // suite runs, those of the builtin rules among them, is checked for
    // sandbox violations, so that a rule whose job reaches for what it
    // didn't declare fails its tests. JOLT_TEST_AUDIT=0 runs them as jolt
    // does, without; the tests that expect a violation ask for an audit
    // themselves.
    jolt::engine::SetAuditByDefault(gopp::os::Getenv("JOLT_TEST_AUDIT").view() != "0");
    ::testing::InitGoogleTest(&argc, argv);
    testing::UnitTest::GetInstance()->listeners().Append(new SaysWhenToRunAgain);
    int code = RUN_ALL_TESTS();
    jolt::testing::RemoveHelperOnPath();
    return code;
}

}  // namespace

// Ends the process as a Go program's return from main does: with os::Exit,
// which flushes C stdio (googletest's output) and doesn't destroy static
// objects under fibers that still run (ENGINE-003).
int main(int argc, char** argv) { gopp::os::Exit(run(argc, argv)); }

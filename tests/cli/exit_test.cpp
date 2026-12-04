// The exit of a program that returns from main while fibers still run, as
// the jolt client's connection fibers may after a build: it exits with the
// code main returned (ENGINE-003: 0 for a build that succeeded), and
// doesn't crash. Returning from C++'s main would run the destructors of
// static objects under fibers that still run on other threads; the jolt
// client's main and the test program's end with os::Exit, as a Go program
// ends when main returns, so none run.
#include "sandbox/helper.hpp"

#include <gopp/os/exec.hpp>

#include <gtest/gtest.h>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Runs the helper command runs times; the first failure, with its output.
std::string runReturnsZero(std::vector<std::string> command, int runs) {
    for (int k = 0; k < runs; ++k) {
        auto argv = jolt::testing::Helper(command);
        std::vector<gopp::string> args(argv.begin() + 1, argv.end());
        auto cmd = gopp::os::exec::Command(argv[0], std::span<const gopp::string>(args));
        auto [out, err] = cmd->CombinedOutput();
        if (err) {
            return "run " + std::to_string(k) + ": " + err.Error().str() + "\n" +
                   std::string(std::string_view(reinterpret_cast<const char*>(out.data()), out.size()));
        }
    }
    return "";
}

}  // namespace

// go++'s package-level errors outlive the exit: fibers that get
// net::ErrClosed while the process exits don't find it freed (a use after
// free in a closed connection's destructor at the exit of the test program,
// after ContractDIST005's and DownloadTest's tests). Without the fix every
// run crashed.
TEST(ProcessExit, ENGINE003_FibersUsingGoppsErrorsAtExitDontCrashIt) {
    std::string failure = runReturnsZero({"errors-exit", "2"}, 10);
    EXPECT_EQ(failure, "");
}

// A fiber that throws when it finds a static object destroyed, as one that
// touches destroyed state while the process exits may: the program's main
// ends the process as a Go program's does when main returns, without
// destroying static objects under fibers that still run, and exits with
// main's code. Without the fix every run aborted: the fiber's exception
// escaped it once the static object's destructor had run.
TEST(ProcessExit, ENGINE003_FiberThrowingWhileMainReturnsDoesntAbortTheProcess) {
    std::string failure = runReturnsZero({"throws-exit", "2"}, 5);
    EXPECT_EQ(failure, "");
}

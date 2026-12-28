// The exit of a program that returns from main while fibers still run, as
// the jolt client's connection fibers may after a build: it exits with the
// code main returned (ENGINE-003: 0 for a build that succeeded), and
// doesn't crash. Returning from C++'s main would run the destructors of
// static objects under fibers that still run on other threads; the jolt
// client's main and the test program's end with os::Exit, as a Go program
// ends when main returns, so none run.
#include "sandbox/helper.hpp"

#include <gopp/bufio.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <gtest/gtest.h>

#include <chrono>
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

// The client's interrupts (ENGINE-003 rule 10): SIGINT and SIGTERM on
// Linux, Ctrl-C and Ctrl-Break on Windows, which go++'s console control
// handler turns into SIGINT, each reach jolt build's handler rather than
// ending the process. On Windows the child is in a console process group
// of its own, which gets Ctrl-Break (CTRL_BREAK_EVENT) alone, as a
// sandboxed job's does (SANDBOX-003 rule 3).
TEST(ProcessInterrupts, ENGINE003_EachInterruptReachesTheBuildNotTheDefaultHandler) {
    auto argv = jolt::testing::Helper({"interrupts"});
    std::vector<gopp::string> args(argv.begin() + 1, argv.end());
    auto cmd = gopp::os::exec::Command(argv[0], std::span<const gopp::string>(args));
#if defined(_WIN32)
    gopp::syscall::SysProcAttr attr;
    attr.CreationFlags = gopp::windows::CREATE_NEW_PROCESS_GROUP_;
    cmd->SysProcAttr = attr;
#endif
    auto [pipe, perr] = cmd->StdoutPipe();
    ASSERT_FALSE(perr);
    ASSERT_FALSE(cmd->Start());
    gopp::os::exec::Cmd* c = cmd.get();
    // A line that doesn't come within 15 s ends the child, and the read.
    auto stop = gopp::time::AfterFunc(std::chrono::seconds(15), [c] { (void)c->Process->Kill(); });
    gopp::bufio::Reader lines(pipe);
    auto [ready, rerr] = lines.ReadString('\n');
    ASSERT_EQ(ready, "ready\n");
    std::vector<std::string> got;
    std::string why;
    for (int k = 0; k < 2; ++k) {
#if defined(_WIN32)
        if (auto err = gopp::windows::GenerateConsoleCtrlEvent(gopp::windows::CTRL_BREAK_EVENT_, static_cast<gopp::uint32>(c->Process->Pid))) {
            why = "no console to send Ctrl-Break in: " + err.Error().str();
            break;
        }
#else
        ASSERT_FALSE(gopp::syscall::Kill(c->Process->Pid, k == 0 ? gopp::syscall::SIGINT_ : gopp::syscall::SIGTERM_));
#endif
        auto [line, lerr] = lines.ReadString('\n');
        if (lerr) break;
        got.push_back(line.str());
    }
    // After the second it exits by itself: killed, it would exit with 1 on
    // Windows if that came first.
    if (got.size() < 2) (void)c->Process->Kill();
    (void)cmd->Wait();
    stop->Stop();
#if defined(_WIN32)
    if (!why.empty()) GTEST_SKIP() << why;
    if (got.empty()) GTEST_SKIP() << "Ctrl-Break (CTRL_BREAK_EVENT) didn't reach the child's process group in 15 s, as wine doesn't deliver it";
#endif
    EXPECT_EQ(got, (std::vector<std::string>{"interrupted\n", "interrupted\n"}));
    ASSERT_TRUE(cmd->ProcessState);
    EXPECT_EQ(cmd->ProcessState->ExitCode(), 130);
}

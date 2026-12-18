// The client's terminal on a Windows console (docs/windows-port.md,
// milestone 3): virtual terminal processing for the status line and the
// colours of jobs' output (ENGINE-006 rules 14 and 28), restored when jolt
// ends, and reading a token without echo (SEC-001 rule 13, S09). The
// console's handles are opened as CONOUT$ and CONIN$, so that the tests
// don't depend on what the test program's stdout and stdin are; without a
// console they skip. On Linux a terminal needs neither, and a file isn't
// one.
#include "cli/console.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows.hpp>
#endif

#include <gtest/gtest.h>

#include <string>

using jolt::cli::NoEcho;
using jolt::cli::Terminal;

namespace {

#if defined(_WIN32)
std::uint32_t modeOf(gopp::os::File& f) {
    gopp::uint32 m = 0;
    EXPECT_FALSE(gopp::windows::GetConsoleMode(gopp::windows::Handle(f.Fd()), &m));
    return m;
}
#endif

}  // namespace

TEST(Console, ENGINE006_OnAWindowsConsoleEscapeCodesAreTurnedOnAndTheModeRestored) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: a Linux terminal interprets escape codes as it is";
#else
    auto [out, err] = gopp::os::OpenFile("CONOUT$", gopp::os::O_RDWR_, 0);
    if (err) GTEST_SKIP() << "no console: CONOUT$ can't be opened: " << err.Error().view();
    const std::uint32_t before = modeOf(*out);
    // Turned off first, so that turning it on is seen.
    if (gopp::windows::SetConsoleMode(gopp::windows::Handle(out->Fd()), before & ~gopp::windows::ENABLE_VIRTUAL_TERMINAL_PROCESSING_)) {
        GTEST_SKIP() << "the console's mode can't be changed";
    }
    const std::uint32_t off = modeOf(*out);
    bool on = false;
    {
        Terminal t(*out, true, *out, true);
        on = t.Out();
        EXPECT_EQ(t.Err(), on);
        if (on) {
            EXPECT_TRUE(modeOf(*out) & gopp::windows::ENABLE_VIRTUAL_TERMINAL_PROCESSING_);
        }
    }
    EXPECT_EQ(modeOf(*out), off) << "restored when it ends";
    (void)gopp::windows::SetConsoleMode(gopp::windows::Handle(out->Fd()), before);
    out->Close();
    if (!on) GTEST_SKIP() << "the console refuses virtual terminal processing: jolt prints to it as to a file";
#endif
}

TEST(Console, ENGINE006_WhatIsntATerminalStaysOne) {
    const std::string dir = jolt::testing::Join(gopp::os::TempDir().str(), "jolt-console-" + std::to_string(gopp::os::Getpid()));
    jolt::testing::MkdirAll(dir);
    auto [f, err] = gopp::os::Create(jolt::testing::Join(dir, "out"));
    ASSERT_FALSE(err);
    {
        Terminal t(*f, false, *f, false);
        EXPECT_FALSE(t.Out());
        EXPECT_FALSE(t.Err());
    }
    {
        NoEcho quiet(*f, true);
        EXPECT_FALSE(quiet.Active()) << "a file has no echo to turn off";
    }
    f->Close();
    jolt::testing::RemoveAll(dir);
}

TEST(Console, SEC001_S09_OnAWindowsConsoleATokenIsReadWithoutEchoAndWithLineInput) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux's echo is a termios flag (tested by hand: jolt login)";
#else
    auto [in, err] = gopp::os::OpenFile("CONIN$", gopp::os::O_RDWR_, 0);
    if (err) GTEST_SKIP() << "no console: CONIN$ can't be opened: " << err.Error().view();
    const std::uint32_t before = modeOf(*in);
    if (!(before & gopp::windows::ENABLE_ECHO_INPUT_)) GTEST_SKIP() << "the console's input has no echo to turn off";
    {
        NoEcho quiet(*in, true);
        EXPECT_TRUE(quiet.Active());
        const std::uint32_t now = modeOf(*in);
        EXPECT_FALSE(now & gopp::windows::ENABLE_ECHO_INPUT_) << now;
        EXPECT_EQ(now & gopp::windows::ENABLE_LINE_INPUT_, before & gopp::windows::ENABLE_LINE_INPUT_) << "line input stays";
    }
    EXPECT_EQ(modeOf(*in), before) << "echo comes back";
    {
        NoEcho off(*in, false);
        EXPECT_FALSE(off.Active());
        EXPECT_EQ(modeOf(*in), before);
    }
    in->Close();
#endif
}

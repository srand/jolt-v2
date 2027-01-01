// The logon session of a job on Windows (SANDBOX-002 rule 15,
// windows_session.hpp), with real commands.
#if defined(_WIN32)
#include "sandbox/sandbox.hpp"

#include "sandbox/helper.hpp"
#include "util/clock.hpp"

#include <gopp/os.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

using namespace jolt::sandbox;
using jolt::testing::Join;
namespace os = gopp::os;

namespace {

class WindowsSessionTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        if (auto why = Unavailable()) GTEST_SKIP() << *why;
        dir = Join(jolt::testing::TempDir(), "jolt-session-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        jolt::testing::RemoveAll(dir);
    }
    void TearDown() override {
        if (!dir.empty()) jolt::testing::RemoveAll(dir);
    }
    // A job of the name whose J: is its own stage, which holds a file of
    // that name.
    Spec spec(const std::string& name, std::vector<std::string> command) {
        const std::string stage = Join(dir, name);
        for (const char* d : {"tmp", "home"}) jolt::testing::MkdirAll(Join(stage, d));
        jolt::testing::WriteFile(Join(stage, "is-" + name), "");
        Spec s;
        s.argv = jolt::testing::Helper(std::move(command));
        s.env = {{"PATH", "C:\\nonexistent"}, {"SystemRoot", os::Getenv("SystemRoot").str()}};
        s.mounts = jolt::testing::HelperMounts();
        s.mounts.push_back(Mount{stage, true});
        s.tmp = Join(stage, "tmp");
        s.home = Join(stage, "home");
        s.cwd = stage;
        s.drive = stage;
        return s;
    }
};

}  // namespace

// NUL, a named pipe and J: work in the job and in what it starts.
TEST_F(WindowsSessionTest, SANDBOX002_S11_AJobAndWhatItStartsUseNulNamedPipesAndTheJobsDrive) {
    Result r = jolt::sandbox::Run(spec("one", {"session", "2", "J:\\seen"}));
    ASSERT_FALSE(r.error) << *r.error;
    ASSERT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(jolt::testing::ReadFile(Join(dir, "one/seen")), "2: home is-one tmp\n");
    EXPECT_EQ(jolt::testing::ReadFile(Join(dir, "one/seen-child")), "1: home is-one seen tmp\n");
    EXPECT_EQ(jolt::testing::ReadFile(Join(dir, "one/seen-child-child")), "0: home is-one seen seen-child tmp\n");
}

// Jobs that run at once, and one after another in a session that was used,
// each see their own J:; the machine has none of these names.
TEST_F(WindowsSessionTest, SANDBOX002_S12_EachJobHasItsOwnNamesAndTheMachineNone) {
    const bool before = !os::Stat("J:\\").second;
    std::vector<std::string> seen(12);
    for (std::size_t from = 0; from < seen.size(); from += 6) {
        gopp::sync::WaitGroup wg;
        for (std::size_t k = from; k < from + 6; ++k) {
            const std::string name = "n" + std::to_string(k);
            Spec s = spec(name, {"session", "1", "J:\\seen"});
            wg.Go([s, name, &out = seen[k], this] {
                Result r = jolt::sandbox::Run(s);
                out = r.error ? *r.error : r.exit_code ? r.output : jolt::testing::ReadFile(Join(dir, name, "seen-child"));
            });
        }
        wg.Wait();
    }
    for (std::size_t k = 0; k < seen.size(); ++k) EXPECT_EQ(seen[k], "0: home is-n" + std::to_string(k) + " seen tmp\n");
    EXPECT_EQ(!os::Stat("J:\\").second, before);
}

// A command past its time limit gets CTRL_BREAK_EVENT through its session.
TEST_F(WindowsSessionTest, SANDBOX003_S02_ACommandPastItsLimitIsStopped) {
    Spec s = spec("late", {"sleep", "60"});
    s.timeout = std::chrono::milliseconds(300);
    const auto start = jolt::util::SteadyClock::now();
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_TRUE(r.timed_out);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::seconds(5));
}

// cmd.exe starts a program that its command names by a path without quotes,
// though the job may not see the root of the drive.
TEST_F(WindowsSessionTest, SANDBOX001_CmdStartsAProgramByItsPath) {
    std::string system = os::Getenv("SystemRoot").str() + "\\System32\\";
    Spec s = spec("cmd", {"exit", "0"});
    s.argv = {system + "cmd.exe"};
    s.command_line = system + "cmd.exe /C \"cd . && " + system + "where.exe /? && cd .\"";
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    s.command_line.clear();
    s.argv = {system + "cmd.exe", "/c", system + "where.exe /?"};
    r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
}

#endif

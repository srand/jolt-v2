// jolt worker as a Windows service (DIST-002 rule 11): a service stop
// reaches the program as SIGTERM, which the worker takes as a request to
// stop, and the service control manager sees it stopped once the program
// reports it (go++'s svc, <gopp/sys/windows/svc.hpp>). The test program's
// helper command "service" runs as a service that sc.exe creates, starts,
// stops and deletes; creating one needs an administrator, so without one
// the test skips. On Linux it skips: a worker stops on SIGTERM there
// (DIST002_S07).
#include "files/paths.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <span>
#include <string>
#include <vector>

namespace {

#if defined(_WIN32)
// sc.exe's output and whether it exited with 0.
std::pair<std::string, bool> sc(std::vector<std::string> args) {
    std::vector<gopp::string> a(args.begin(), args.end());
    auto cmd = gopp::os::exec::Command("sc", std::span<const gopp::string>(a));
    auto [out, err] = cmd->CombinedOutput();
    return {std::string(std::string_view(reinterpret_cast<const char*>(out.data()), out.size())), !err};
}

// The line of a file once it is written, within seconds; "" if it isn't.
// The file exists before its line does.
std::string within(const std::string& path, int seconds) {
    for (int k = 0; k < seconds * 10; ++k) {
        if (jolt::testing::Exists(path)) {
            auto [data, err] = gopp::os::ReadFile(path);
            std::string text(reinterpret_cast<const char*>(data.data()), data.size());
            if (text.ends_with('\n')) return text;
        }
        gopp::time::Sleep(std::chrono::milliseconds(100));
    }
    return "";
}
#endif

}  // namespace

TEST(WindowsService, DIST002_AServiceStopReachesTheProgramAsSIGTERMAndTheServiceStops) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux and macOS stop a worker with SIGTERM (DIST002_S07)";
#else
    const std::string dir = jolt::testing::Join(gopp::os::TempDir().str(), "jolt-service-" + std::to_string(gopp::os::Getpid()));
    jolt::testing::MkdirAll(dir);
    const std::string name = "jolt-test-" + std::to_string(gopp::os::Getpid());
    const std::string bin = "\"" + jolt::paths::ToOS(jolt::testing::HelperProgram()).str() + "\" " + jolt::testing::helperArg + " service \"" +
                            jolt::paths::ToOS(dir).str() + "\"";
    auto [created, ok] = sc({"create", name, "binPath=", bin});
    if (!ok) {
        jolt::testing::RemoveAll(dir);
        GTEST_SKIP() << "sc create failed (creating a service needs an administrator): " << created;
    }
    auto [started, sok] = sc({"start", name});
    const std::string is = within(dir + "/is", 30);
    const std::string running = within(dir + "/running", 30);
    auto [stopping, tok] = sc({"stop", name});
    const std::string stopped = within(dir + "/stopped", 30);
    // The SCM has it stopped.
    std::string state;
    for (int k = 0; k < 100 && state.find("STOPPED") == std::string::npos; ++k) {
        state = sc({"query", name}).first;
        if (state.find("STOPPED") == std::string::npos) gopp::time::Sleep(std::chrono::milliseconds(100));
    }
    auto [deleted, dok] = sc({"delete", name});
    jolt::testing::RemoveAll(dir);
    EXPECT_TRUE(dok) << deleted;
    ASSERT_EQ(is, "service\n") << started;
    EXPECT_EQ(running, "running\n") << started;
    EXPECT_TRUE(sok) << started;
    EXPECT_TRUE(tok) << stopping;
    EXPECT_EQ(stopped, "SIGTERM\n");
    EXPECT_NE(state.find("STOPPED"), std::string::npos) << state;
#endif
}

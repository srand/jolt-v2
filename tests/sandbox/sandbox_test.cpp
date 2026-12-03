// Tests of the Linux sandbox (SANDBOX-001, ADR-0008), with real commands.
#include "sandbox/sandbox.hpp"

#include "sandbox/helper.hpp"
#include "sandbox/netserver.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <string_view>

using namespace jolt::sandbox;
using jolt::testing::Exists;
using jolt::testing::IsDir;
using jolt::testing::IsRegular;
using jolt::testing::IsSymlink;
using jolt::testing::Join;
using jolt::testing::ReadFile;
using jolt::testing::WriteFile;
namespace os = gopp::os;
namespace gtime = gopp::time;

namespace {

class SandboxTest : public ::testing::Test {
protected:
    std::string dir;

    void SetUp() override {
        if (auto why = Unavailable()) GTEST_SKIP() << *why;
        // Not under /tmp: the sandbox mounts the private temp directory there,
        // and mount points below it would land in that writable directory.
        std::string home = os::Getenv("HOME").str();
        dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                   "sandbox-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        jolt::testing::RemoveAll(dir);
        for (const char* d : {"ws/gen", "out", "tmp", "home", "scratch"}) jolt::testing::MkdirAll(Join(dir, d));
        WriteFile(Join(dir, "ws/gen/in.txt"), "input\n");
        WriteFile(Join(dir, "ws/gen/secret.txt"), "secret\n");
    }
    void TearDown() override { jolt::testing::RemoveAll(dir); }

    // A spec that runs a helper command of the test program (see
    // sandbox/helper.hpp), reads ws/gen/in.txt and writes out/.
    Spec spec(std::vector<std::string> command) {
        Spec s;
        s.argv = jolt::testing::Helper(std::move(command));
        s.env = {{"PATH", "/nonexistent"}, {"HOME", Join(dir, "home")}, {"TMPDIR", Join(dir, "tmp")}, {"LANG", "C.UTF-8"}, {"TZ", "UTC"}};
        s.cwd = Join(dir, "out");
        s.mounts = jolt::testing::HelperMounts();
        s.mounts.push_back(Mount{Join(dir, "ws/gen/in.txt"), false});
        s.mounts.push_back(Mount{Join(dir, "out"), true});
        s.tmp = Join(dir, "tmp");
        s.home = Join(dir, "home");
        s.scratch = Join(dir, "scratch");
        return s;
    }

    Result run(std::vector<std::string> command) {
        Result r = jolt::sandbox::Run(spec(std::move(command)));
        if (r.error) ADD_FAILURE() << *r.error;
        return r;
    }
};

}  // namespace

TEST_F(SandboxTest, S01_JobThatStaysInsideItsSandboxSucceeds) {
    auto r = run({"copy", Join(dir, "ws/gen/in.txt"), Join(dir, "out/out.txt")});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "out/out.txt")), "input\n");
}

TEST_F(SandboxTest, S03_UndeclaredPathsLookAsIfTheyDontExist) {
    auto r = run({"exists", Join(dir, "ws/gen/secret.txt")});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.output, "missing\n");
}

TEST_F(SandboxTest, S05_WritesOutsideTheWritableDirectoriesNeverReachTheHost) {
    auto r = run({"write", Join(dir, "ws/gen/generated.h"), "x"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_FALSE(Exists(Join(dir, "ws/gen/generated.h")));
    // Nor does writing a declared input.
    r = run({"write", "--append", Join(dir, "ws/gen/in.txt"), "x"});
    EXPECT_NE(r.exit_code, 0);
}

TEST_F(SandboxTest, S07_PrivateLoopbackIsUp) {
    // Connecting to a closed port on loopback is refused, not unreachable: lo is up.
    auto r = run({"connect", "127.0.0.1", "9"});
    EXPECT_NE(r.output.find("refused"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S08_OnlyLoopbackIsReachable) {
    auto r = run({"connect", "93.184.216.34", "443"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(r.output.find("unreachable"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S09_EnvironmentIsExactlyTheGivenOne) {
    os::Setenv("SECRET_TOKEN", "x");
    auto r = run({"env"});
    os::Unsetenv("SECRET_TOKEN");
    EXPECT_EQ(r.output.find("SECRET_TOKEN"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("LANG=C.UTF-8"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("TZ=UTC"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S10_ProcessesLeftBehindAreKilled) {
    auto marker = std::to_string(3000 + os::Getpid() % 500);
    auto r = run({"spawn-sleep", marker});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.output, "started\n");
    // No process with the command line "... sleep <marker>" is left.
    std::string tail = std::string(jolt::testing::helperArg) + '\0' + "sleep" + '\0' + marker + '\0';
    for (const auto& name : jolt::testing::ReadDirNames("/proc")) {
        std::string path = Join("/proc", name);
        EXPECT_FALSE(ReadFile(Join(path, "cmdline")).ends_with(tail)) << path;
    }
}

TEST_F(SandboxTest, ExitCodeAndOutputAreReported) {
    auto r = run({"exit", "out", "err", "3"});
    EXPECT_EQ(r.exit_code, 3);
    EXPECT_EQ(r.output, "out\nerr\n");
}

TEST_F(SandboxTest, TmpIsThePrivateTempDirectory) {
    auto r = run({"write", "/tmp/scratch", "x"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(Exists(Join(dir, "tmp/scratch")));
    auto [host, herr] = os::Stat("/tmp/scratch");
    auto [mine, merr] = os::Stat(Join(dir, "tmp/scratch"));
    EXPECT_FALSE(!herr && !merr && os::SameFile(host, mine));
}

TEST_F(SandboxTest, ProcShowsOnlyTheJobsProcesses) {
    auto r = run({"procs"});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_LE(std::stoi(r.output), 4) << r.output;
}

TEST_F(SandboxTest, RunsAsUid1000) {
    auto r = run({"ids"});
    EXPECT_EQ(r.output, "1000\n1000\n");
}

TEST_F(SandboxTest, MissingProgramIsAnError) {
    Spec s = spec({});
    s.argv = {"no-such-program"};
    auto r = jolt::sandbox::Run(s);
    ASSERT_TRUE(r.error);
    EXPECT_NE(r.error->find("no-such-program"), std::string::npos);
}

TEST_F(SandboxTest, SANDBOX001_AnAllowedSymbolicLinkIsALinkToTheFileItResolvesTo) {
    jolt::testing::MkdirAll(Join(dir, "ws/real"));
    WriteFile(Join(dir, "ws/real/file.txt"), "real\n");
    jolt::testing::Symlink("../real/file.txt", Join(dir, "ws/gen/link.txt"));
    Spec s = spec({"link", Join(dir, "ws/gen/link.txt")});
    s.mounts.push_back(Mount{Join(dir, "ws/gen/link.txt"), false});
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "link\n" + Join(dir, "ws/real/file.txt") + "\nreal\n");
}

TEST_F(SandboxTest, CMAKE002_AMountAppearsAtItsFixedPath) {
    // A directory and a file at fixed paths, the directory writable; the
    // real paths don't appear (CMAKE-002).
    jolt::testing::MkdirAll(Join(dir, "ws/build"));
    Spec s = spec({"copy", "/jolt/src/in.txt", "/jolt/build/copy.txt"});
    s.mounts.push_back(Mount{Join(dir, "ws/gen/in.txt"), false, "/jolt/src/in.txt"});
    s.mounts.push_back(Mount{Join(dir, "ws/build"), true, "/jolt/build"});
    s.cwd = "/jolt/build";
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "ws/build/copy.txt")), "input\n");
    s.argv = jolt::testing::Helper({"exists", Join(dir, "ws/build")});
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "missing\n");
}

TEST_F(SandboxTest, SANDBOX002_S01_TheStandardDevicesWork) {
    // Opened with O_CREAT, as a shell's > does, which a sticky,
    // world-writable /dev would refuse for a device the job doesn't own.
    auto r = run({"devices"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "16\n");
}

TEST_F(SandboxTest, SANDBOX003_S01_ACommandWithinItsLimitIsntStopped) {
    Spec s = spec({"sleep", "0.2"});
    s.timeout = std::chrono::seconds(5);
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_FALSE(r.timed_out);
}

TEST_F(SandboxTest, SANDBOX003_S02_ACommandPastItsLimitIsStopped) {
    Spec s = spec({"sleep", "60"});
    s.timeout = std::chrono::milliseconds(300);
    auto start = gtime::Now();
    Result r = jolt::sandbox::Run(s);
    auto took = gtime::Since(start);
    EXPECT_TRUE(r.timed_out);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_LT(took, gtime::Duration(std::chrono::seconds(5)));
}

TEST_F(SandboxTest, SANDBOX003_S04_ProcessesThatIgnoreTheRequestAreKilledAfterTheGracePeriod) {
    Spec s = spec({"ignore-term", "60"});
    s.timeout = std::chrono::milliseconds(300);
    s.grace = std::chrono::seconds(1);
    auto start = gtime::Now();
    Result r = jolt::sandbox::Run(s);
    auto took = gtime::Since(start);
    EXPECT_TRUE(r.timed_out);
    EXPECT_GE(took, gtime::Duration(std::chrono::milliseconds(1250))) << "the grace period";
    EXPECT_LT(took, gtime::Duration(std::chrono::seconds(6)));
}

TEST_F(SandboxTest, SANDBOX003_S04_ACommandThatExitsWithinTheGracePeriodIsntKilled) {
    Spec s = spec({"on-term", "60"});
    s.timeout = std::chrono::milliseconds(300);
    s.grace = std::chrono::seconds(5);
    auto start = gtime::Now();
    Result r = jolt::sandbox::Run(s);
    auto took = gtime::Since(start);
    EXPECT_TRUE(r.timed_out);
    EXPECT_EQ(r.output, "started\nterminating\n");
    EXPECT_LT(took, gtime::Duration(std::chrono::seconds(4))) << "it exited on the request, before being killed";
}

TEST(SANDBOX003, TheGracePeriodIs10Seconds) {
    EXPECT_EQ(Spec().grace, std::chrono::seconds(10));
    EXPECT_FALSE(Spec().timeout);
}

// ---- the machine's network for a job whose rule grants caps.network
// (SANDBOX-004), with a server on a non-loopback address of the machine.

TEST(SANDBOX004, ASpecHasNoNetworkByDefault) { EXPECT_FALSE(Spec().network); }

TEST_F(SandboxTest, SANDBOX004_WithNetworkTheJobReachesTheMachinesNetwork) {
    auto ip = jolt::testing::NonLoopbackAddress();
    if (!ip) GTEST_SKIP() << "the machine has no non-loopback address";
    jolt::testing::TcpServer server(*ip, "hello\n");
    ASSERT_TRUE(server.Ok());
    Spec s = spec({"fetch", *ip, std::to_string(server.Port()), Join(dir, "out/got.txt")});
    s.network = true;
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "out/got.txt")), "hello\n");
    EXPECT_EQ(server.Connections(), 1);
}

TEST_F(SandboxTest, SANDBOX004_WithoutNetworkTheSameServerIsUnreachable) {
    auto ip = jolt::testing::NonLoopbackAddress();
    if (!ip) GTEST_SKIP() << "the machine has no non-loopback address";
    jolt::testing::TcpServer server(*ip, "hello\n");
    ASSERT_TRUE(server.Ok());
    auto r = run({"connect", *ip, std::to_string(server.Port())});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(r.output.find("unreachable"), std::string::npos) << r.output;
    EXPECT_EQ(server.Connections(), 0);
}

TEST_F(SandboxTest, SANDBOX004_WithNetworkTheNameResolutionAndTrustFilesAreReadable) {
    for (const auto& f : NetworkFiles()) {
        EXPECT_TRUE(f == "/etc/resolv.conf" || f == "/etc/hosts" || f == "/etc/nsswitch.conf" || f == "/etc/ssl/certs" || !IsSymlink(f))
            << f << ": only the listed files and the files their links name";
    }
    for (const char* f : {"/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf"}) {
        if (!IsRegular(f)) continue;
        Spec s = spec({"read", f});
        s.network = true;
        Result r = jolt::sandbox::Run(s);
        ASSERT_FALSE(r.error) << *r.error;
        EXPECT_EQ(r.exit_code, 0) << f << ": " << r.output;
        EXPECT_EQ(r.output, ReadFile(f)) << f;
    }
    // A certificate of the CA bundle, through the link that names it.
    if (IsDir("/etc/ssl/certs")) {
        for (const auto& name : jolt::testing::ReadDirNames("/etc/ssl/certs")) {
            std::string path = Join("/etc/ssl/certs", name);
            if (!IsSymlink(path) || !IsRegular(path)) continue;
            Spec s = spec({"exists", path});
            s.network = true;
            Result r = jolt::sandbox::Run(s);
            ASSERT_FALSE(r.error) << *r.error;
            EXPECT_EQ(r.output, "visible\n") << path;
            break;
        }
    }
}

TEST_F(SandboxTest, SANDBOX004_WithNetworkEverythingElseStaysConfined) {
    // Undeclared paths still don't exist, and writes outside the writable
    // directories still never reach the host (SANDBOX-001).
    Spec s = spec({"exists", Join(dir, "ws/gen/secret.txt")});
    s.network = true;
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output, "missing\n");
    s = spec({"write", Join(dir, "ws/gen/generated.h"), "x"});
    s.network = true;
    r = jolt::sandbox::Run(s);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_FALSE(Exists(Join(dir, "ws/gen/generated.h")));
    // Without network, /etc/hosts holds only localhost (SANDBOX-002).
    r = run({"read", "/etc/hosts"});
    EXPECT_EQ(r.output, "127.0.0.1 localhost\n::1 localhost\n");
}

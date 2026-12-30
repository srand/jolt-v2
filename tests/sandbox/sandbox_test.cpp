// Tests of the Linux sandbox (SANDBOX-001, ADR-0008), with real commands.
#include "sandbox/sandbox.hpp"

#include "sandbox/helper.hpp"
#if defined(__linux__)
#include "sandbox/seccomp.hpp"
#endif
#include "sandbox/netserver.hpp"

#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <tuple>
#include <vector>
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

// macOS differs where the requirements say so (SANDBOX-001 rules 14 and 18,
// SANDBOX-002 rule 13).
#if defined(__APPLE__)
constexpr bool mac = true;
#else
constexpr bool mac = false;
#endif

// A time limit after which the helper has started: the test program takes
// 0.2 s to start on macOS, and starts more than once there.
constexpr std::chrono::milliseconds limit(mac ? 2000 : 300);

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
        // Its workspace, where reading what it can't is a violation
        // (SANDBOX-001 rule 6).
        s.watched = {Join(dir, "ws")};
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

#if !defined(_WIN32)
// On a worker, whose workspace holds the job's declared inputs only
// (DIST-001 rule 8), the recipe's directory may not be there.
TEST_F(SandboxTest, SANDBOX001_AJobRunsInAWorkingDirectoryThatNoneOfItsInputsIsIn) {
    Spec s = spec({"copy", Join(dir, "ws/gen/in.txt"), Join(dir, "out/out.txt")});
    s.cwd = Join(dir, "ws/app/deep");
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "out/out.txt")), "input\n");
}
#endif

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
    EXPECT_NE(r.output.find(mac ? "not permitted" : "unreachable"), std::string::npos) << r.output;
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
    // stdout and stderr are read apart, so written at once they may be read
    // in either order (ENGINE-006 rule 8); each part is on its stream.
    using jolt::sandbox::OutputPart;
    const std::vector<OutputPart> outFirst{{"out\n", false}, {"err\n", true}}, errFirst{{"err\n", true}, {"out\n", false}};
    EXPECT_TRUE(r.parts == outFirst || r.parts == errFirst) << r.output;
    EXPECT_EQ(r.output, jolt::sandbox::JoinOutput(r.parts));
}

TEST_F(SandboxTest, ENGINE006_S38_StdoutAndStderrAreKeptApartInTheOrderRead) {
    auto r = run({"say", "out:one", "err:two", "out:three"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.parts, (std::vector<jolt::sandbox::OutputPart>{{"one\n", false}, {"two\n", true}, {"three\n", false}}));
    EXPECT_EQ(r.output, "one\ntwo\nthree\n");
}

TEST_F(SandboxTest, ENGINE006_ACommandsOutputIsHandedOverAsItIsWritten) {
    // drip 1000 one err:two three: three parts, 1000 ms apart.
    std::vector<std::tuple<std::string, bool, std::chrono::steady_clock::time_point>> parts;
    gopp::sync::Mutex mu;
    Spec s = spec({"drip", "1000", "one", "err:two", "three"});
    s.on_output = [&](std::string_view d, bool err) {
        std::lock_guard g(mu);
        parts.emplace_back(std::string(d), err, std::chrono::steady_clock::now());
    };
    Result r = jolt::sandbox::Run(s);
    auto end = std::chrono::steady_clock::now();
    ASSERT_FALSE(r.error) << *r.error;
    ASSERT_EQ(r.exit_code, 0);
    std::string joined;
    for (auto& [d, e, t] : parts) joined += d;
    EXPECT_EQ(joined, "one\ntwo\nthree\n");
    EXPECT_EQ(r.output, "one\ntwo\nthree\n");
    // "one" arrived before the command ended, on stdout; "two" on stderr.
    ASSERT_FALSE(parts.empty());
    EXPECT_LT(std::get<2>(parts.front()), end - std::chrono::milliseconds(1500));
    EXPECT_FALSE(std::get<1>(parts.front()));
    EXPECT_TRUE(std::ranges::any_of(parts, [](auto& p) { return std::get<0>(p) == "two\n" && std::get<1>(p); }));
}

TEST(SandboxOutput, ENGINE006_PartsFromTheSameStreamAreJoined) {
    std::vector<jolt::sandbox::OutputPart> parts;
    jolt::sandbox::AppendOutput(parts, "a", false);
    jolt::sandbox::AppendOutput(parts, "b\n", false);
    jolt::sandbox::AppendOutput(parts, "", true);
    jolt::sandbox::AppendOutput(parts, "c\n", true);
    jolt::sandbox::AppendOutput(parts, "d\n", false);
    EXPECT_EQ(parts, (std::vector<jolt::sandbox::OutputPart>{{"ab\n", false}, {"c\n", true}, {"d\n", false}}));
    EXPECT_EQ(jolt::sandbox::JoinOutput(parts), "ab\nc\nd\n");
}

TEST_F(SandboxTest, TmpIsThePrivateTempDirectory) {
    if (mac) GTEST_SKIP() << "writing /tmp is a violation on macOS (SANDBOX-002 rule 13)";
    auto r = run({"write", "/tmp/scratch", "x"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(Exists(Join(dir, "tmp/scratch")));
    auto [host, herr] = os::Stat("/tmp/scratch");
    auto [mine, merr] = os::Stat(Join(dir, "tmp/scratch"));
    EXPECT_FALSE(!herr && !merr && os::SameFile(host, mine));
}

TEST_F(SandboxTest, ProcShowsOnlyTheJobsProcesses) {
    if (mac) GTEST_SKIP() << "macOS has no /proc";
    auto r = run({"procs"});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_LE(std::stoi(r.output), 4) << r.output;
}

TEST_F(SandboxTest, RunsAsUid1000) {
    auto r = run({"ids"});
    // The user who runs the test on macOS (SANDBOX-002 rule 13).
    EXPECT_EQ(r.output, mac ? std::format("{}\n{}\n", os::Getuid(), os::Getgid()) : "1000\n1000\n");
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

#if defined(__APPLE__)
TEST_F(SandboxTest, SANDBOX002_S13_AJobReadsTheSettingsFileOfApplesOpenSsl) {
    auto r = run({"try-read", "/etc/ssl/openssl.cnf"});
    EXPECT_EQ(r.output, "read\n");
    EXPECT_TRUE(r.violations.empty());
    // Nothing else of its directory.
    EXPECT_TRUE(run({"try-read", "/etc/ssl/cert.pem"}).output.starts_with("error: "));
}
#endif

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
    s.timeout = limit;
    s.grace = std::chrono::seconds(1);
    auto start = gtime::Now();
    Result r = jolt::sandbox::Run(s);
    auto took = gtime::Since(start);
    EXPECT_TRUE(r.timed_out);
    EXPECT_GE(took, gtime::Duration(limit + std::chrono::milliseconds(950))) << "the grace period";
    EXPECT_LT(took, gtime::Duration(std::chrono::seconds(6)));
}

TEST_F(SandboxTest, SANDBOX003_S04_ACommandThatExitsWithinTheGracePeriodIsntKilled) {
    Spec s = spec({"on-term", "60"});
    s.timeout = limit;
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
    if (mac) GTEST_SKIP() << "the machine's own addresses are loopback on macOS (SANDBOX-001 rule 14, S35)";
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
    // Without network, the job reads the machine's /etc/hosts on macOS
    // (SANDBOX-002 rule 13).
    if (mac) return;
    // Without network, /etc/hosts holds only localhost and the job's host
    // name (SANDBOX-002 rule 9).
    r = run({"read", "/etc/hosts"});
    EXPECT_TRUE(r.output.starts_with("127.0.0.1 localhost\n::1 localhost\n")) << r.output;
}


// ---- violations (SANDBOX-001 rules 6 to 8, ADR-0008)

namespace {

bool has(const Result& r, const std::string& access, const std::string& target) {
    for (const auto& v : r.violations) {
        if (v.access == access && v.target == target) return true;
    }
    return false;
}

std::string listed(const Result& r) {
    std::string s;
    for (const auto& v : r.violations) s += v.access + " " + v.target + "\n";
    return s;
}

}  // namespace

TEST_F(SandboxTest, SANDBOX001_S01_AJobThatStaysInsideItsSandboxBreaksNoRule) {
    auto r = run({"copy", Join(dir, "ws/gen/in.txt"), Join(dir, "out/out.txt")});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // Nor do its temp and home directories, /tmp and the devices.
    for (std::vector<std::string> cmd : {std::vector<std::string>{"write", Join(dir, "tmp/t"), "x"},
                                         std::vector<std::string>{"write", Join(dir, "home/h"), "x"},
                                         std::vector<std::string>{"write", "/tmp/t2", "x"}, std::vector<std::string>{"devices"}}) {
        r = run(cmd);
        if (mac && cmd[1 % cmd.size()] == "/tmp/t2") {  // SANDBOX-002 rule 13
            EXPECT_NE(r.exit_code, 0);
            EXPECT_TRUE(has(r, "write", "/private/tmp/t2")) << listed(r);
            continue;
        }
        EXPECT_EQ(r.exit_code, 0) << r.output;
        EXPECT_TRUE(r.violations.empty()) << cmd[0] << ": " << listed(r);
    }
}

TEST_F(SandboxTest, SANDBOX001_S02_ReadingAnExistingUndeclaredFileIsAViolation) {
    auto r = run({"try-read", Join(dir, "ws/gen/secret.txt")});
    // The command ignored the error and exited with 0.
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
    EXPECT_TRUE(has(r, "read", Join(dir, "ws/gen/secret.txt"))) << listed(r);
    // Relative to its working directory, as it named it.
    Spec s = spec({"try-read", "../ws/gen/secret.txt"});
    r = jolt::sandbox::Run(s);
    EXPECT_TRUE(has(r, "read", Join(dir, "ws/gen/secret.txt"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S03_CheckingWhetherAnUndeclaredFileExistsIsAViolation) {
    auto r = run({"exists", Join(dir, "ws/gen/secret.txt")});
    EXPECT_EQ(r.output, "missing\n");
    EXPECT_TRUE(has(r, "read", Join(dir, "ws/gen/secret.txt"))) << listed(r);
}

// ---- SANDBOX-001 rule 14: what macOS' sandbox doesn't report.

TEST_F(SandboxTest, SANDBOX001_S32_OnMacOSAnExistenceCheckAloneIsntReported) {
    if (!mac) GTEST_SKIP() << "macOS only (SANDBOX-001 rule 14)";
    auto r = run({"access", Join(dir, "ws/gen/secret.txt")});
    EXPECT_EQ(r.output, "there\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    r = run({"access", Join(dir, "ws/gen/no-such-file")});
    EXPECT_EQ(r.output, "missing\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S33_OnMacOSAJobCanListItsWorkingDirectory) {
    if (!mac) GTEST_SKIP() << "macOS only (SANDBOX-001 rule 14)";
    Spec s = spec({"try-list", Join(dir, "ws")});
    s.cwd = Join(dir, "ws");
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output, "1 entries\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // Not to read what it lists.
    s = spec({"try-read", "gen/secret.txt"});
    s.cwd = Join(dir, "ws");
    r = jolt::sandbox::Run(s);
    EXPECT_TRUE(has(r, "read", Join(dir, "ws/gen/secret.txt"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S36_OnMacOSAJobCanListADirectoryThatHoldsAFileItCanRead) {
    if (!mac) GTEST_SKIP() << "macOS only (SANDBOX-001 rule 14)";
    // ws/gen holds in.txt, which it reads, and secret.txt; ws holds neither.
    auto r = run({"try-list", Join(dir, "ws/gen")});
    EXPECT_EQ(r.output, "2 entries\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    r = run({"try-list", Join(dir, "ws")});
    EXPECT_TRUE(has(r, "list", Join(dir, "ws"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S34_OnMacOSTheFrameworksTextEncodingSettingsArentReported) {
    if (!mac) GTEST_SKIP() << "macOS only (SANDBOX-001 rule 14)";
    jolt::testing::MkdirAll(Join(dir, "user"));
    for (const char* f : {".CFUserTextEncoding", ".profile"}) WriteFile(Join(dir, "user", f), "0x0:0x0\n");
    Spec s = spec({"try-read", Join(dir, "user/.CFUserTextEncoding")});
    s.watched.push_back(Join(dir, "user"));
    Result r = jolt::sandbox::Run(s);
    EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    s = spec({"try-read", Join(dir, "user/.profile")});
    s.watched.push_back(Join(dir, "user"));
    r = jolt::sandbox::Run(s);
    EXPECT_TRUE(has(r, "read", Join(dir, "user/.profile"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S35_OnMacOSTheMachinesOwnAddressesAreLoopback) {
    if (!mac) GTEST_SKIP() << "macOS only (SANDBOX-001 rule 14)";
    auto ip = jolt::testing::NonLoopbackAddress();
    if (!ip) GTEST_SKIP() << "the machine has no non-loopback address";
    jolt::testing::TcpServer server(*ip, "hello\n");
    ASSERT_TRUE(server.Ok());
    auto r = run({"fetch", *ip, std::to_string(server.Port()), Join(dir, "out/got.txt")});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(ReadFile(Join(dir, "out/got.txt")), "hello\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S04_ProbingAPathThatDoesntExistIsntAViolation) {
    if (Exists("/opt/nothing-here")) GTEST_SKIP() << "/opt/nothing-here exists on this machine";
    auto r = run({"try-read", "/opt/nothing-here/config"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // Nor in a directory of the workspace that the job doesn't see.
    r = run({"exists", Join(dir, "ws/gen/no-such-file")});
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S05_WritingOutsideTheOutputDirectoryIsAViolation) {
    auto r = run({"write", Join(dir, "ws/gen/generated.h"), "x"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_TRUE(has(r, "write", Join(dir, "ws/gen/generated.h"))) << listed(r);
    // A declared input too, which it may read.
    r = run({"write", "--append", Join(dir, "ws/gen/in.txt"), "x"});
    EXPECT_TRUE(has(r, "write", Join(dir, "ws/gen/in.txt"))) << listed(r);
    // And where nothing exists at all; on macOS, in a directory that does,
    // as writing in one that doesn't only fails there.
    if (mac) {
        r = run({"write", "/opt/nothing-here", "x"});
        EXPECT_TRUE(has(r, "write", "/opt/nothing-here")) << listed(r);
        return;
    }
    r = run({"write", "/opt/nothing-here/x", "x"});
    EXPECT_TRUE(has(r, "write", "/opt/nothing-here/x")) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_ListingAnExistingUndeclaredDirectoryIsAViolation) {
    jolt::testing::MkdirAll(Join(dir, "ws/hidden"));
    auto r = run({"try-list", Join(dir, "ws/hidden")});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(has(r, "list", Join(dir, "ws/hidden"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S06_RunningAnUndeclaredHostProgramIsAViolation) {
    auto sh = jolt::testing::OnPath("sh");
    if (!sh) GTEST_SKIP() << "no sh on PATH";
    // Named, as the job's command, and not on the job's PATH.
    Spec s = spec({});
    s.argv = {"sh", "-c", "echo hi"};
    Result r = jolt::sandbox::Run(s);
    EXPECT_TRUE(r.error);
    EXPECT_TRUE(has(r, "execute", *sh)) << listed(r);
    // By its path, from inside the sandbox.
    r = run({"try-exec", *sh, "-c", "true"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(has(r, "execute", *sh)) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S24_LookingForHiddenSystemFilesIsntAViolation) {
    // Outside the workspace, the local cache and the user's home, a path the
    // job can't see that exists only looks missing (SANDBOX-001 rule 7).
    for (const char* p : {"/etc/ssl", "/sys/kernel/mm/transparent_hugepage/enabled", "/usr/share/zoneinfo/UTC", "/etc/os-release"}) {
        if (!Exists(p)) continue;
        // macOS' own files, which every job reads there (SANDBOX-001 rule 14).
        if (mac && std::string_view(p).starts_with("/usr/share")) continue;
        auto r = run({"exists", p});
        EXPECT_EQ(r.output, "missing\n") << p;
        EXPECT_TRUE(r.violations.empty()) << p << ": " << listed(r);
        r = run({"try-read", p});
        EXPECT_TRUE(r.violations.empty()) << p << ": " << listed(r);
    }
    // Opening /dev/tty for reading and writing, as bash does: nothing can
    // be written to what isn't there.
    if (Exists("/dev/tty")) {
        auto r = run({"open", "/dev/tty", Join(dir, "out/tty.txt")});
        EXPECT_EQ(ReadFile(Join(dir, "out/tty.txt")).rfind("error: ", 0), 0u) << ReadFile(Join(dir, "out/tty.txt"));
        EXPECT_TRUE(r.violations.empty()) << listed(r);
    }
    // A PATH search that checks each directory for git.
    if (auto git = jolt::testing::OnPath("git")) {
        auto r = run({"exists", *git});
        EXPECT_EQ(r.output, "missing\n");
        EXPECT_TRUE(r.violations.empty()) << listed(r);
    }
}

TEST_F(SandboxTest, SANDBOX001_S28_APathSearchThatRunsAProgramItCanIsNoViolation) {
    auto sh = jolt::testing::OnPath("sh");
    if (!sh) GTEST_SKIP() << "no sh on PATH";
    // A program named sh that the job can run: the helper, through a
    // symbolic link in its output directory.
    jolt::testing::MkdirAll(Join(dir, "out/bin"));
    ASSERT_TRUE(jolt::testing::Symlink(jolt::testing::HelperProgram(), Join(dir, "out/bin/sh")));
    std::vector<std::string> rest = {"--", jolt::testing::helperArg, "exists", "/"};
    std::vector<std::string> cmd = {"exec-each", *sh, Join(dir, "out/bin/sh")};
    cmd.insert(cmd.end(), rest.begin(), rest.end());
    Spec s = spec(cmd);
    // The search is of its PATH, which is what macOS tells: not what the
    // process ran in the end.
    for (auto& [k, v] : s.env) {
        if (k == "PATH") v = jolt::testing::Base(*sh) == "sh" ? sh->substr(0, sh->rfind('/')) + ":" + Join(dir, "out/bin") : v;
    }
    auto r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "visible\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S29_APathSearchThatRunsNothingReportsWhatExistsOnTheMachine) {
    auto sh = jolt::testing::OnPath("sh");
    if (!sh) GTEST_SKIP() << "no sh on PATH";
    auto r = run({"exec-each", *sh, Join(dir, "out/bin/sh"), "--", "-c", "true"});
    EXPECT_EQ(r.output, "error: none ran\n");
    EXPECT_TRUE(has(r, "execute", *sh)) << listed(r);
    EXPECT_FALSE(has(r, "execute", Join(dir, "out/bin/sh"))) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S25_RunningAHiddenProgramIsAViolationWhereverItIs) {
    auto sh = jolt::testing::OnPath("sh");
    if (!sh) GTEST_SKIP() << "no sh on PATH";
    // Outside the workspace, the local cache and the user's home.
    auto r = run({"try-exec", *sh, "-c", "true"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
    EXPECT_TRUE(has(r, "execute", *sh)) << listed(r);
    // Checking whether it is there isn't one.
    r = run({"exists", *sh});
    EXPECT_FALSE(has(r, "read", *sh)) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S26_TheTempAndHomeDirectoriesAreAtFixedPaths) {
    if (mac) GTEST_SKIP() << "they are at their real paths on macOS (SANDBOX-001 rule 18)";
    Spec s = spec({"write", "/jolt/tmp/t", "x"});
    s.tmp_at = "/jolt/tmp";
    s.home_at = "/jolt/home";
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    EXPECT_EQ(ReadFile(Join(dir, "tmp/t")), "x\n");
    s = spec({"write", "/jolt/home/h", "x"});
    s.tmp_at = "/jolt/tmp";
    s.home_at = "/jolt/home";
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    EXPECT_EQ(ReadFile(Join(dir, "home/h")), "x\n");
    // Neither is at its real path, and /etc/passwd names the fixed home.
    s = spec({"exists", Join(dir, "tmp")});
    s.tmp_at = "/jolt/tmp";
    s.home_at = "/jolt/home";
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "missing\n");
    s = spec({"read", "/etc/passwd"});
    s.tmp_at = "/jolt/tmp";
    s.home_at = "/jolt/home";
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "jolt:x:1000:1000:jolt:/jolt/home:/bin/sh\n");
}

TEST_F(SandboxTest, SANDBOX001_S07_ThePrivateLoopbackIsntAViolation) {
    auto r = run({"connect", "127.0.0.1", "9"});
    EXPECT_NE(r.output.find("refused"), std::string::npos) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    r = run({"connect", "::1", "9"});
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S08_ConnectingBeyondLoopbackIsAViolation) {
    auto r = run({"connect", "93.184.216.34", "443"});
    EXPECT_NE(r.exit_code, 0);
    // By its port and the program on macOS (SANDBOX-001 rule 14, S31).
    const std::string program = jolt::testing::Base(jolt::testing::HelperProgram());
    EXPECT_TRUE(has(r, "connect", mac ? std::format("port 443 ({})", program) : "93.184.216.34:443")) << listed(r);
    r = run({"connect", "2001:db8::1", "443"});
    EXPECT_TRUE(has(r, "connect", mac ? std::format("port 443 ({})", program) : "[2001:db8::1]:443")) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_S08_LookingUpAHostNameIsAViolation) {
    auto r = run({"lookup", "example.com"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
    const std::string program = jolt::testing::Base(jolt::testing::HelperProgram());
    EXPECT_TRUE(has(r, "lookup", mac ? std::format("a host name ({})", program) : "example.com")) << listed(r);
}

TEST_F(SandboxTest, SANDBOX004_WithNetworkConnectionsArentViolations) {
    Spec s = spec({"connect", "192.0.2.1", "9"});
    s.network = true;
    s.timeout = std::chrono::seconds(30);
    Result r = jolt::sandbox::Run(s);
    EXPECT_FALSE(has(r, "connect", "192.0.2.1:9")) << listed(r);
}

TEST_F(SandboxTest, SANDBOX001_IoUringIsRefused) {
    // Its calls would get past the seccomp filter (ADR-0008); go++'s
    // runtime does without it.
    if (mac) GTEST_SKIP() << "io_uring is Linux's";
    auto r = run({"uring-setup"});
    EXPECT_EQ(r.output, "ENOSYS\n");
}

// ---- caps.sandbox (SANDBOX-009): no listener, the namespaces as before.

TEST_F(SandboxTest, SANDBOX009_S02_WithoutDetectionHiddenPathsStayHiddenWithoutAViolation) {
    const std::string secret = Join(dir, "ws/gen/secret.txt");
    Spec s = spec({"try-read", secret});
    s.detect = false;
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // Nor a write outside its directories, a hidden program, a connection
    // or a lookup: each fails, unreported.
    for (std::vector<std::string> cmd : {std::vector<std::string>{"write", Join(dir, "ws/gen/new.txt"), "x"},
                                         std::vector<std::string>{"connect", "192.0.2.1", "9"},
                                         std::vector<std::string>{"lookup", "example.com"}}) {
        s = spec(cmd);
        s.detect = false;
        s.timeout = std::chrono::seconds(30);
        r = jolt::sandbox::Run(s);
        ASSERT_FALSE(r.error) << *r.error;
        EXPECT_TRUE(r.violations.empty()) << cmd[0] << ": " << listed(r);
        EXPECT_FALSE(Exists(Join(dir, "ws/gen/new.txt")));
    }
    if (auto sh = jolt::testing::OnPath("sh")) {
        s = spec({"try-exec", *sh, "-c", "true"});
        s.detect = false;
        r = jolt::sandbox::Run(s);
        EXPECT_TRUE(r.output.starts_with("error: ")) << r.output;
        EXPECT_TRUE(r.violations.empty()) << listed(r);
    }
    if (mac) return;
    // io_uring stays refused.
    s = spec({"uring-setup"});
    s.detect = false;
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "ENOSYS\n");
}

// A Jolt build inside a sandbox without detection: the sandbox of its job
// installs its own listener and reports the job's read of a file of its
// workspace that the job doesn't declare.
TEST_F(SandboxTest, SANDBOX009_S01_ASandboxTheJobStartsDetectsItsOwnViolations) {
    const std::string bin = jolt::testing::HelperOnPath();
    const std::string inner = Join(dir, "inner"), cache = Join(dir, "inner-cache");
    // The configuration's toolchain, which the job doesn't use: a fake
    // clang of the test's.
    const std::string fake = Join(dir, "fakeclang");
    const std::string fakeBin = jolt::testing::FakeClangToolchain(fake);
    WriteFile(Join(inner, "jolt.workspace"), "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n"
                                             "config linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"fake\"\n}\n");
    WriteFile(Join(inner, "rules/toolchains.rules"), "toolchain fake : clang {\n  cxx = \"" + fakeBin + "/fake-clang++\"\n  cc  = \"" + fakeBin +
                                                         "/fake-clang\"\n}\n");
    WriteFile(Join(inner, "secret.txt"), "secret\n");
    WriteFile(Join(inner, "rules/peek.rules"), "host jolttest\n\nrule peek {\n  use host.jolttest\n  job {\n    outputs = [\"seen.txt\"]\n"
                                               "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"copy\", \"" +
                                                   Join(inner, "secret.txt") + "\", \"${out}/seen.txt\"]\n  }\n  export seen { files = outputs(\".txt\") }\n}\n");
    WriteFile(Join(inner, "peek/jolt.build"), "task peek {\n  use rule.peek\n}\n");
    jolt::testing::MkdirAll(cache);
    auto build = [&](bool detect) {
        Spec s;
        s.argv = jolt::testing::Helper({"session", inner, cache, "peek"});
        s.env = {{"PATH", bin + ":" + fakeBin}, {"HOME", Join(dir, "home")}, {"TMPDIR", Join(dir, "tmp")}, {"LANG", "C.UTF-8"}, {"TZ", "UTC"}};
        s.cwd = inner;
        s.mounts = jolt::testing::HelperMounts();
        s.mounts.push_back(Mount{bin, false});
        s.mounts.push_back(Mount{fake, false});
        s.mounts.push_back(Mount{inner, true});
        s.mounts.push_back(Mount{cache, true});
        s.tmp = Join(dir, "tmp");
        s.home = Join(dir, "home");
        s.scratch = Join(dir, "scratch");
        s.watched = {dir};
        s.detect = detect;
        if (mac) s.timeout = std::chrono::seconds(60);
        return jolt::sandbox::Run(s);
    };
    Result r = build(false);
    if (mac) {
        // caps.sandbox changes nothing there (SANDBOX-009 rule 7): the jolt
        // in the job can't count its CPUs in /tmp (ENGINE-005 rule 6), nor
        // confine a job of its own. It says so, and doesn't hang.
        EXPECT_FALSE(r.timed_out) << r.output;
        EXPECT_NE(r.exit_code, 0) << r.output;
        EXPECT_NE(r.output.find("/tmp/jolt-cpu-slots"), std::string::npos) << r.output;
        return;
    }
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_NE(r.exit_code, 0) << r.output;
    EXPECT_NE(r.output.find("read " + Join(inner, "secret.txt")), std::string::npos) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST(SANDBOX001, ViolationsAreNamedWithTheirAccess) {
    EXPECT_EQ(ViolationsText({{"read", "/ws/gen/secret.txt"},
                              {"write", "/ws/gen/generated.h"},
                              {"execute", "/usr/bin/sh"},
                              {"list", "/ws/hidden"},
                              {"connect", "93.184.216.34:443"},
                              {"lookup", "example.com"}}),
              "the sandbox forbids what it tried: read /ws/gen/secret.txt, write /ws/gen/generated.h, execute /usr/bin/sh, "
              "list /ws/hidden, connect to 93.184.216.34:443, look up example.com");
}

TEST(SANDBOX001, TheReportKeepsEachPathAsItIs) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: the seccomp listener's report (docs/windows-port.md)";
#else
    std::vector<Violation> v = {{"read", "/a\tb\nc\\d"}, {"lookup", "example.com"}};
    std::string report;
    for (const auto& x : v) report += jolt::sandbox::seccomp::Encode(x);
    EXPECT_EQ(jolt::sandbox::seccomp::Decode(report), v);
#endif
}

// SANDBOX-002 rule 9: without network, the host name the job sees resolves
// to the loopback from /etc/hosts, without a lookup, as the JUnit console
// launcher's (JAVA-004) and Python's socket.getfqdn do.
TEST_F(SandboxTest, SANDBOX002_TheJobsHostNameResolvesToTheLoopback) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: /etc/hosts (SANDBOX-002 rule 9)";
#endif
    auto [name, herr] = gopp::os::Hostname();
    ASSERT_FALSE(herr);
    auto r = run({"read", "/etc/hosts"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    if (name.str() == "localhost") {
        EXPECT_EQ(r.output, "127.0.0.1 localhost\n::1 localhost\n");
    } else {
        EXPECT_EQ(r.output, std::format("127.0.0.1 localhost\n::1 localhost\n127.0.0.1 {0}\n::1 {0}\n", name.str()));
    }
    r = run({"lookup-self"});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output.find("error"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find(" 127.0.0.1"), std::string::npos) << r.output;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

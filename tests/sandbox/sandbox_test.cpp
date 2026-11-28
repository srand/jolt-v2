// Tests of the Linux sandbox (SANDBOX-001, ADR-0008), with real commands.
#include "sandbox/sandbox.hpp"

#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace jolt::sandbox;
namespace fs = std::filesystem;

namespace {

class SandboxTest : public ::testing::Test {
protected:
    fs::path dir;

    void SetUp() override {
        if (auto why = Unavailable()) GTEST_SKIP() << *why;
        // Not under /tmp: the sandbox mounts the private temp directory there,
        // and mount points below it would land in that writable directory.
        const char* home = std::getenv("HOME");
        dir = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
              ("sandbox-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        for (const char* d : {"ws/gen", "out", "tmp", "home", "scratch"}) fs::create_directories(dir / d);
        std::ofstream(dir / "ws/gen/in.txt") << "input\n";
        std::ofstream(dir / "ws/gen/secret.txt") << "secret\n";
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // A spec that runs a helper command of the test program (see
    // sandbox/helper.hpp), reads ws/gen/in.txt and writes out/.
    Spec spec(std::vector<std::string> command) {
        Spec s;
        s.argv = jolt::testing::Helper(std::move(command));
        s.env = {{"PATH", "/nonexistent"}, {"HOME", (dir / "home").string()}, {"TMPDIR", (dir / "tmp").string()},
                 {"LANG", "C.UTF-8"}, {"TZ", "UTC"}};
        s.cwd = dir / "out";
        s.mounts = jolt::testing::HelperMounts();
        s.mounts.push_back(Mount{dir / "ws/gen/in.txt", false});
        s.mounts.push_back(Mount{dir / "out", true});
        s.tmp = dir / "tmp";
        s.home = dir / "home";
        s.scratch = dir / "scratch";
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
    auto r = run({"copy", (dir / "ws/gen/in.txt").string(), (dir / "out/out.txt").string()});
    EXPECT_EQ(r.exit_code, 0) << r.output;
    std::ifstream f(dir / "out/out.txt");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "input\n");
}

TEST_F(SandboxTest, S03_UndeclaredPathsLookAsIfTheyDontExist) {
    auto r = run({"exists", (dir / "ws/gen/secret.txt").string()});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.output, "missing\n");
}

TEST_F(SandboxTest, S05_WritesOutsideTheWritableDirectoriesNeverReachTheHost) {
    auto r = run({"write", (dir / "ws/gen/generated.h").string(), "x"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_FALSE(fs::exists(dir / "ws/gen/generated.h"));
    // Nor does writing a declared input.
    r = run({"write", "--append", (dir / "ws/gen/in.txt").string(), "x"});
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
    ::setenv("SECRET_TOKEN", "x", 1);
    auto r = run({"env"});
    ::unsetenv("SECRET_TOKEN");
    EXPECT_EQ(r.output.find("SECRET_TOKEN"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("LANG=C.UTF-8"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("TZ=UTC"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S10_ProcessesLeftBehindAreKilled) {
    auto marker = std::to_string(3000 + ::getpid() % 500);
    auto r = run({"spawn-sleep", marker});
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.output, "started\n");
    // No process with the command line "... sleep <marker>" is left.
    std::string tail = std::string(jolt::testing::helperArg) + '\0' + "sleep" + '\0' + marker + '\0';
    for (const auto& e : fs::directory_iterator("/proc")) {
        std::ifstream f(e.path() / "cmdline", std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        EXPECT_FALSE(ss.str().ends_with(tail)) << e.path();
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
    EXPECT_TRUE(fs::exists(dir / "tmp/scratch"));
    EXPECT_FALSE(fs::exists("/tmp/scratch") && fs::exists(dir / "tmp/scratch") && fs::equivalent("/tmp/scratch", dir / "tmp/scratch"));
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
    fs::create_directories(dir / "ws/real");
    std::ofstream(dir / "ws/real/file.txt") << "real\n";
    fs::create_symlink("../real/file.txt", dir / "ws/gen/link.txt");
    Spec s = spec({"link", (dir / "ws/gen/link.txt").string()});
    s.mounts.push_back(Mount{dir / "ws/gen/link.txt", false});
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "link\n" + (dir / "ws/real/file.txt").string() + "\nreal\n");
}

TEST_F(SandboxTest, CMAKE002_AMountAppearsAtItsFixedPath) {
    // A directory and a file at fixed paths, the directory writable; the
    // real paths don't appear (CMAKE-002).
    fs::create_directories(dir / "ws/build");
    Spec s = spec({"copy", "/jolt/src/in.txt", "/jolt/build/copy.txt"});
    s.mounts.push_back(Mount{dir / "ws/gen/in.txt", false, "/jolt/src/in.txt"});
    s.mounts.push_back(Mount{dir / "ws/build", true, "/jolt/build"});
    s.cwd = "/jolt/build";
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    std::ifstream f(dir / "ws/build/copy.txt");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "input\n");
    s.argv = jolt::testing::Helper({"exists", (dir / "ws/build").string()});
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
    auto start = std::chrono::steady_clock::now();
    Result r = jolt::sandbox::Run(s);
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(r.timed_out);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_LT(took, std::chrono::seconds(5));
}

TEST_F(SandboxTest, SANDBOX003_S04_ProcessesThatIgnoreTheRequestAreKilledAfterTheGracePeriod) {
    Spec s = spec({"ignore-term", "60"});
    s.timeout = std::chrono::milliseconds(300);
    s.grace = std::chrono::seconds(1);
    auto start = std::chrono::steady_clock::now();
    Result r = jolt::sandbox::Run(s);
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(r.timed_out);
    EXPECT_GE(took, std::chrono::milliseconds(1250)) << "the grace period";
    EXPECT_LT(took, std::chrono::seconds(6));
}

TEST_F(SandboxTest, SANDBOX003_S04_ACommandThatExitsWithinTheGracePeriodIsntKilled) {
    Spec s = spec({"on-term", "60"});
    s.timeout = std::chrono::milliseconds(300);
    s.grace = std::chrono::seconds(5);
    auto start = std::chrono::steady_clock::now();
    Result r = jolt::sandbox::Run(s);
    auto took = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(r.timed_out);
    EXPECT_EQ(r.output, "started\nterminating\n");
    EXPECT_LT(took, std::chrono::seconds(4)) << "it exited on the request, before being killed";
}

TEST(SANDBOX003, TheGracePeriodIs10Seconds) {
    EXPECT_EQ(Spec().grace, std::chrono::seconds(10));
    EXPECT_FALSE(Spec().timeout);
}

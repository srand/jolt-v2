// Tests of the Linux sandbox (SANDBOX-001, ADR-0008), with real commands.
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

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

    // A spec that can run /bin/sh and coreutils, reads ws/gen/in.txt and
    // writes out/.
    Spec spec(std::vector<std::string> argv) {
        Spec s;
        s.argv = std::move(argv);
        s.env = {{"PATH", "/usr/bin:/bin"}, {"HOME", (dir / "home").string()}, {"TMPDIR", (dir / "tmp").string()},
                 {"LANG", "C.UTF-8"}, {"TZ", "UTC"}};
        s.cwd = dir / "out";
        for (const char* sys : {"/usr", "/bin", "/lib", "/lib64"}) {
            if (fs::exists(sys)) s.mounts.push_back(Mount{sys, false});
        }
        s.mounts.push_back(Mount{dir / "ws/gen/in.txt", false});
        s.mounts.push_back(Mount{dir / "out", true});
        s.tmp = dir / "tmp";
        s.home = dir / "home";
        s.scratch = dir / "scratch";
        return s;
    }

    Result sh(const std::string& script) {
        Result r = jolt::sandbox::Run(spec({"sh", "-c", script}));
        if (r.error) ADD_FAILURE() << *r.error;
        return r;
    }
};

}  // namespace

TEST_F(SandboxTest, S01_JobThatStaysInsideItsSandboxSucceeds) {
    auto r = sh("cp " + (dir / "ws/gen/in.txt").string() + " " + (dir / "out/out.txt").string());
    EXPECT_EQ(r.exit_code, 0) << r.output;
    std::ifstream f(dir / "out/out.txt");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "input\n");
}

TEST_F(SandboxTest, S03_UndeclaredPathsLookAsIfTheyDontExist) {
    auto r = sh("if [ -e " + (dir / "ws/gen/secret.txt").string() + " ]; then echo visible; else echo missing; fi");
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.output, "missing\n");
}

TEST_F(SandboxTest, S05_WritesOutsideTheWritableDirectoriesNeverReachTheHost) {
    auto r = sh("echo x > " + (dir / "ws/gen/generated.h").string());
    EXPECT_NE(r.exit_code, 0);
    EXPECT_FALSE(fs::exists(dir / "ws/gen/generated.h"));
    // Nor does writing a declared input.
    r = sh("echo x >> " + (dir / "ws/gen/in.txt").string());
    EXPECT_NE(r.exit_code, 0);
}

TEST_F(SandboxTest, S07_PrivateLoopbackIsUp) {
    if (!fs::exists("/bin/bash") && !fs::exists("/usr/bin/bash")) GTEST_SKIP() << "no bash";
    // Connecting to a closed port on loopback is refused, not unreachable: lo is up.
    auto r = jolt::sandbox::Run(spec({"bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/9 2>&1 || true"}));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_NE(r.output.find("refused"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S08_OnlyLoopbackIsReachable) {
    if (!fs::exists("/bin/bash") && !fs::exists("/usr/bin/bash")) GTEST_SKIP() << "no bash";
    auto r = jolt::sandbox::Run(spec({"bash", "-c", "exec 3<>/dev/tcp/93.184.216.34/443"}));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(r.output.find("unreachable"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S09_EnvironmentIsExactlyTheGivenOne) {
    ::setenv("SECRET_TOKEN", "x", 1);
    auto r = jolt::sandbox::Run(spec({"env"}));
    ::unsetenv("SECRET_TOKEN");
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output.find("SECRET_TOKEN"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("LANG=C.UTF-8"), std::string::npos) << r.output;
    EXPECT_NE(r.output.find("TZ=UTC"), std::string::npos) << r.output;
}

TEST_F(SandboxTest, S10_ProcessesLeftBehindAreKilled) {
    auto marker = std::to_string(3000 + ::getpid() % 500);
    auto r = sh("sleep " + marker + " & echo started");
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(std::system(("pgrep -f '^sleep " + marker + "$' >/dev/null").c_str()) == 0, false);
}

TEST_F(SandboxTest, ExitCodeAndOutputAreReported) {
    auto r = sh("echo out; echo err >&2; exit 3");
    EXPECT_EQ(r.exit_code, 3);
    EXPECT_EQ(r.output, "out\nerr\n");
}

TEST_F(SandboxTest, TmpIsThePrivateTempDirectory) {
    auto r = sh("echo x > /tmp/scratch && cat /tmp/scratch");
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_TRUE(fs::exists(dir / "tmp/scratch"));
    EXPECT_FALSE(fs::exists("/tmp/scratch") && fs::exists(dir / "tmp/scratch") && fs::equivalent("/tmp/scratch", dir / "tmp/scratch"));
}

TEST_F(SandboxTest, ProcShowsOnlyTheJobsProcesses) {
    auto r = sh("ls /proc | grep -c '^[0-9]'");
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_LE(std::stoi(r.output), 4) << r.output;
}

TEST_F(SandboxTest, RunsAsUid1000) {
    auto r = sh("id -u; id -g");
    EXPECT_EQ(r.output, "1000\n1000\n");
}

TEST_F(SandboxTest, MissingProgramIsAnError) {
    auto r = jolt::sandbox::Run(spec({"no-such-program"}));
    ASSERT_TRUE(r.error);
    EXPECT_NE(r.error->find("no-such-program"), std::string::npos);
}

TEST_F(SandboxTest, SANDBOX001_AnAllowedSymbolicLinkIsALinkToTheFileItResolvesTo) {
    fs::create_directories(dir / "ws/real");
    std::ofstream(dir / "ws/real/file.txt") << "real\n";
    fs::create_symlink("../real/file.txt", dir / "ws/gen/link.txt");
    Spec s = spec({"sh", "-c", "[ -L \"$0\" ] && echo link; readlink -f \"$0\"; cat \"$0\"", (dir / "ws/gen/link.txt").string()});
    s.mounts.push_back(Mount{dir / "ws/gen/link.txt", false});
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "link\n" + (dir / "ws/real/file.txt").string() + "\nreal\n");
}

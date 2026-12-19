// jolt monitor (ENGINE-017): real jolt monitor processes, the test program
// through a link called jolt (tests/sandbox/helper.hpp), on workspaces whose
// files the tests change, with the gcc toolchain and the sandbox. Each test
// waits for the lines jolt monitor prints, with generous deadlines, rather
// than for fixed times.
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/chan.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <format>
#include <optional>
#include <regex>
#include <string>
#include <vector>

using namespace jolt::testing;

namespace {

using Clock = std::chrono::steady_clock;

// The Background's recipe.
const char* recipe = R"(task lib {
  use rule.cxx.library
  cxx.sources = ["lib.cpp"]
}
task app {
  requires = [lib]
  use rule.cxx.executable
  cxx.sources = glob("src/*.cpp")
}
)";

// What a process writes to stdout and stderr, in the order it writes it.
struct Output : gopp::io::Writer {
    gopp::sync::Mutex mu;
    std::string data;
    std::pair<gopp::isize, gopp::error> Write(std::span<const gopp::byte> p) override {
        std::lock_guard g(mu);
        data.append(reinterpret_cast<const char*>(p.data()), p.size());
        return {static_cast<gopp::isize>(p.size()), nullptr};
    }
    std::string str() {
        std::lock_guard g(mu);
        return data;
    }
};

// The number of times needle is in text.
std::size_t count(const std::string& text, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) ++n;
    return n;
}

// The last line of text that isn't empty.
std::string lastLine(const std::string& text) {
    std::size_t end = text.size();
    while (end > 0 && text[end - 1] == '\n') --end;
    std::size_t begin = text.rfind('\n', end == 0 ? 0 : end - 1);
    begin = begin == std::string::npos ? 0 : begin + 1;
    return text.substr(begin, end - begin);
}

class MonitorTest : public ::testing::Test {
protected:
    std::string base, ws, bin, config;
    // The local cache, shared by the tests of a run so that the gcc
    // toolchain is discovered once.
    static std::string cacheHome() {
        std::string home(gopp::os::Getenv("HOME").view());
        return Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "monitor-cache-" + std::to_string(gopp::os::Getpid()));
    }
    static void TearDownTestSuite() { RemoveAll(cacheHome()); }

    gopp::ptr<gopp::os::exec::Cmd> cmd;
    gopp::ptr<Output> output = gopp::make_ptr<Output>();
    gopp::chan<int> exited = gopp::make_chan<int>(1);
    std::optional<int> code;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ on PATH";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "monitor-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        bin = Join(base, "bin");
        config = Join(base, "config");
        MkdirAll(bin);
        ASSERT_TRUE(Symlink(HelperProgram(), Join(bin, "jolt")));
        // A running line for a job silent for a second (ENGINE-006 rule 30).
        WriteFile(Join(config, "jolt", "client.conf"), "running_interval = 1 s\n");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("app/jolt.build", recipe);
        write("app/src/main.cpp", "int lib();\nint main() { return lib(); }\n");
        write("app/lib.cpp", "int lib() { return 0; }\n");
    }
    void TearDown() override {
        stop();
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    // Starts jolt with args in the workspace; through the helper's
    // inotify-limit in a user namespace of its own if limit is given.
    void start(std::vector<std::string> args, std::optional<int> limit = std::nullopt) {
        std::vector<gopp::string> argv;
        if (limit) {
            for (auto& a : Helper({"inotify-limit", std::to_string(*limit), Join(bin, "jolt")})) argv.emplace_back(a);
        } else {
            argv.emplace_back(Join(bin, "jolt"));
        }
        for (auto& a : args) argv.emplace_back(a);
        cmd = gopp::os::exec::Command(argv[0].view(), std::span<const gopp::string>(argv).subspan(1));
        cmd->Dir = ws;
        cmd->Env = gopp::append(gopp::os::Environ(), gopp::string("XDG_CACHE_HOME=" + cacheHome()), gopp::string("XDG_CONFIG_HOME=" + config),
                                gopp::string("NO_COLOR=1"));
        cmd->Stdout = output;
        cmd->Stderr = output;
        if (limit) {
            gopp::syscall::SysProcAttr attr;
            attr.Cloneflags = gopp::syscall::CLONE_NEWUSER_;
            attr.UidMappings = {{0, static_cast<int>(gopp::os::Getuid()), 1}};
            attr.GidMappings = {{0, static_cast<int>(gopp::os::Getgid()), 1}};
            cmd->SysProcAttr = attr;
        }
        auto err = cmd->Start();
        ASSERT_FALSE(err) << err.Error().str();
        auto c = cmd;
        auto ch = exited;
        gopp::go([c, ch] {
            auto werr = c->Wait();
            (void)werr;
            ch.send(c->ProcessState->ExitCode());
        });
    }
    // Waits until it exits; its exit code, or nothing after the deadline.
    std::optional<int> exitCode(std::chrono::seconds deadline = std::chrono::seconds(120)) {
        if (code) return code;
        gopp::select(gopp::recv(exited, [&](int c) { code = c; }), gopp::recv(gopp::time::After(gopp::time::Duration(deadline)), [](gopp::time::Time) {}));
        return code;
    }
    // Kills it if it still runs.
    void stop() {
        if (!cmd || code) return;
        if (cmd->Process) (void)cmd->Process->Kill();
        exitCode(std::chrono::seconds(30));
    }
    bool running() {
        if (code) return false;
        gopp::select(gopp::recv(exited, [&](int c) { code = c; }), gopp::recv(gopp::time::After(gopp::time::Millisecond), [](gopp::time::Time) {}));
        return !code;
    }
    std::string out() { return output->str(); }

    // Waits until the output has needle n times; false after the
    // deadline, or if jolt exits first.
    bool waitFor(const std::string& needle, std::size_t n = 1, std::chrono::seconds deadline = std::chrono::seconds(180)) {
        const auto end = Clock::now() + deadline;
        while (Clock::now() < end) {
            if (count(out(), needle) >= n) return true;
            if (!running()) return count(out(), needle) >= n;
            gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
        return false;
    }
    // Waits for the nth "watching N files" line, then checks that it is
    // the last line.
    void watching(std::size_t n) {
        ASSERT_TRUE(waitFor("; Ctrl-C to stop", n)) << out();
        // Nothing comes after it while no file changes.
        gopp::time::Sleep(gopp::time::Millisecond * 300);
        EXPECT_TRUE(std::regex_match(lastLine(out()), std::regex("watching [0-9]+ files; Ctrl-C to stop"))) << out();
    }
    // The N of the last "watching N files" line.
    std::size_t watched() {
        std::string text = out();
        std::size_t n = 0;
        const std::regex line("watching ([0-9]+) files");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), line); it != std::sregex_iterator(); ++it) {
            n = std::stoul((*it)[1].str());
        }
        return n;
    }
    // The output after the nth occurrence of needle.
    std::string after(const std::string& needle, std::size_t n = 1) {
        std::string text = out();
        std::size_t at = 0;
        for (std::size_t k = 0; k < n; ++k) {
            at = text.find(needle, k == 0 ? 0 : at + needle.size());
            if (at == std::string::npos) return {};
        }
        return text.substr(at);
    }
    std::string program() { return Join(ws, ".jolt", "out", "linux-amd64-gcc", "app", "bin", "app"); }
};

TEST_F(MonitorTest, ENGINE017_S01_MonitorBuildsTheRequestThenWaits) {
    start({"monitor", "app"});
    watching(1);
    // app is built, as jolt build app builds it: its program is in .jolt/out.
    EXPECT_TRUE(Exists(program())) << out();
    EXPECT_NE(out().find("succeeded"), std::string::npos) << out();
    // N counts app's inputs: main.cpp, lib.cpp, the recipe, jolt.workspace
    // and the directory src that glob lists, at least.
    EXPECT_GE(watched(), 5u) << out();
    gopp::time::Sleep(gopp::time::Second);
    EXPECT_TRUE(running()) << out();
}

TEST_F(MonitorTest, ENGINE017_S02_SavingASourceRebuildsOnlyWhatDependsOnIt) {
    start({"monitor", "app"});
    watching(1);
    const auto saved = Clock::now();
    write("app/src/main.cpp", "int lib();\nint main() { return lib() + 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 1, std::chrono::seconds(30))) << out();
    EXPECT_LE(Clock::now() - saved, std::chrono::seconds(1)) << out();
    watching(2);
    const std::string second = after("changed: app/src/main.cpp\n");
    // The compile of main.cpp and the link of app run; the compile of
    // lib.cpp hits the cache, so it isn't executed again.
    EXPECT_NE(second.find("succeeded app@linux-amd64-gcc cxx.compile src/main.cpp.o ("), std::string::npos) << second;
    EXPECT_NE(second.find("succeeded app@linux-amd64-gcc cxx.link "), std::string::npos) << second;
    EXPECT_EQ(second.find("succeeded lib@linux-amd64-gcc"), std::string::npos) << second;
    EXPECT_EQ(second.find("lib.cpp.o ("), std::string::npos) << second;
}

TEST_F(MonitorTest, ENGINE017_S03_ABurstOfSavesStartsOneBuild) {
    start({"monitor", "app"});
    watching(1);
    write("app/src/main.cpp", "int lib();\nint main() { return lib() + 1 - 1; }\n");
    write("app/lib.cpp", "int lib() { return 1 - 1; }\n");
    ASSERT_TRUE(waitFor("changed: app/lib.cpp and app/src/main.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    gopp::time::Sleep(gopp::time::Second);
    EXPECT_EQ(count(out(), "changed: "), 1u) << out();
    EXPECT_EQ(count(out(), "; Ctrl-C to stop"), 2u) << out();
}

TEST_F(MonitorTest, ENGINE017_S04_AFileCreatedInAGlobbedDirectoryStartsABuildThatIncludesIt) {
    start({"monitor", "app"});
    watching(1);
    write("app/src/util.cpp", "int util() { return 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/src/util.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    const std::string second = after("changed: app/src/util.cpp\n");
    // util.cpp is compiled, and app linked again with it.
    EXPECT_NE(second.find("succeeded app@linux-amd64-gcc cxx.compile src/util.cpp.o ("), std::string::npos) << second;
    EXPECT_NE(second.find("succeeded app@linux-amd64-gcc cxx.link "), std::string::npos) << second;
    EXPECT_EQ(second.find("failed"), std::string::npos) << second;
}

TEST_F(MonitorTest, ENGINE017_S05_AChangeWhileABuildRunsCancelsItAndStartsANewOne) {
    start({"monitor", "app"});
    watching(1);
    // A compile that takes minutes: a constant evaluated at compile time.
    write("app/src/main.cpp", R"(int lib();
constexpr long spin() {
  long x = 0;
  for (long i = 0; i < 100000; ++i)
    for (long j = 0; j < 100000; ++j) x += i ^ j;
  return x;
}
constexpr long slow = spin();
int main() { return lib() + (slow == 0); }
)");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 1, std::chrono::seconds(30))) << out();
    // Its compile runs, silent for a second (ENGINE-006 rule 30).
    ASSERT_TRUE(waitFor("running app@linux-amd64-gcc", 1, std::chrono::seconds(180))) << out();
    const auto saved = Clock::now();
    write("app/src/main.cpp", "int lib();\nint main() { return lib() + 7; }\n");
    ASSERT_TRUE(waitFor("the build was cancelled because files changed\n", 1, std::chrono::seconds(60))) << out();
    // Cancelled at once, not after the compile.
    EXPECT_LE(Clock::now() - saved, std::chrono::seconds(30)) << out();
    // A new build of the latest main.cpp.
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 2, std::chrono::seconds(30))) << out();
    ASSERT_TRUE(waitFor("; Ctrl-C to stop", 3)) << out();
    const std::string last = after("changed: app/src/main.cpp\n", 2);
    EXPECT_NE(last.find("succeeded app@linux-amd64-gcc"), std::string::npos) << last;
    auto run = gopp::os::exec::Command(program(), std::span<const gopp::string>{});
    auto err = run->Run();
    auto* exit = gopp::errors::As<gopp::os::exec::ExitError>(err);
    ASSERT_NE(exit, nullptr) << out();
    EXPECT_EQ(exit->ExitCode(), 7);
    // The cancelled compile published nothing: its job wasn't a success.
    const std::string cancelled = after("changed: app/src/main.cpp\n", 1);
    const std::string untilCancel = cancelled.substr(0, cancelled.find("the build was cancelled"));
    EXPECT_EQ(untilCancel.find("succeeded app@linux-amd64-gcc cxx.compile src/main.cpp.o"), std::string::npos) << untilCancel;
}

TEST_F(MonitorTest, ENGINE017_S06_AFailingBuildKeepsMonitorWatching) {
    start({"monitor", "app"});
    watching(1);
    write("app/src/main.cpp", "int lib();\nint main() { return lib() }\n");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    const std::string failed = after("changed: app/src/main.cpp\n");
    // The compiler's error, and the build's.
    EXPECT_NE(failed.find("main.cpp:2:26: error: expected"), std::string::npos) << failed;
    EXPECT_NE(failed.find("build failed"), std::string::npos) << failed;
    EXPECT_TRUE(running());
    write("app/src/main.cpp", "int lib();\nint main() { return lib(); }\n");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 2, std::chrono::seconds(30))) << out();
    watching(3);
    // The fixed file is the first build's: its jobs hit the cache.
    const std::string fixed = after("changed: app/src/main.cpp\n", 2);
    EXPECT_NE(fixed.find("build succeeded"), std::string::npos) << fixed;
    EXPECT_EQ(fixed.find("failed"), std::string::npos) << fixed;
}

TEST_F(MonitorTest, ENGINE017_S07_ARecipeErrorKeepsMonitorWatchingTheRecipe) {
    start({"monitor", "app"});
    watching(1);
    std::string broken = recipe;
    broken.replace(broken.find("cxx.sources = [\"lib.cpp\"]"), std::string("cxx.sources = [").size(), "cxx.sources = = [");
    write("app/jolt.build", broken);
    ASSERT_TRUE(waitFor("changed: app/jolt.build\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    const std::string failed = after("changed: app/jolt.build\n");
    EXPECT_NE(failed.find("app/jolt.build:3:"), std::string::npos) << failed;
    write("app/jolt.build", recipe);
    ASSERT_TRUE(waitFor("changed: app/jolt.build\n", 2, std::chrono::seconds(30))) << out();
    watching(3);
    const std::string fixed = after("changed: app/jolt.build\n", 2);
    EXPECT_EQ(fixed.find("app/jolt.build:3:"), std::string::npos) << fixed;
    EXPECT_NE(fixed.find("succeeded"), std::string::npos) << fixed;
    EXPECT_EQ(fixed.find("failed"), std::string::npos) << fixed;
}

TEST_F(MonitorTest, ENGINE017_S08_AFileThatIsntAnInputStartsNothing) {
    start({"monitor", "app"});
    watching(1);
    write("README.md", "# readme\n");
    write(".jolt/notes.txt", "notes\n");
    write("app/notes.txt", "notes\n");
    gopp::time::Sleep(gopp::time::Millisecond * 1500);
    EXPECT_EQ(count(out(), "changed: "), 0u) << out();
    // Still watching: an input's change does start a build, naming it alone.
    write("app/src/main.cpp", "int lib();\nint main() { return lib() * 1; }\n");
    ASSERT_TRUE(waitFor("changed: ", 1, std::chrono::seconds(30))) << out();
    watching(2);
    EXPECT_EQ(count(out(), "changed: app/src/main.cpp\n"), 1u) << out();
}

TEST_F(MonitorTest, ENGINE017_S09_CtrlCEndsMonitor) {
    start({"monitor", "app"});
    watching(1);
    ASSERT_FALSE(cmd->Process->Signal(gopp::os::Interrupt));
    EXPECT_EQ(exitCode(std::chrono::seconds(60)), 130) << out();
}

TEST_F(MonitorTest, ENGINE017_S10_MonitorSendsNoEmail) {
    start({"monitor", "--email-when=always", "app"});
    EXPECT_EQ(exitCode(std::chrono::seconds(60)), 2) << out();
    EXPECT_NE(out().find("--email-when"), std::string::npos) << out();
    EXPECT_NE(out().find("jolt monitor sends no email report"), std::string::npos) << out();
    // So does --no-email.
    code.reset();
    output = gopp::make_ptr<Output>();
    exited = gopp::make_chan<int>(1);
    start({"monitor", "--no-email", "app"});
    EXPECT_EQ(exitCode(std::chrono::seconds(60)), 2) << out();
    EXPECT_NE(out().find("--no-email: jolt monitor sends no email report"), std::string::npos) << out();
}

TEST_F(MonitorTest, ENGINE017_S11_RunningOutOfInotifyWatchesIsAnError) {
    // A user namespace of jolt monitor's own, whose limit of inotify
    // watches, 2, is lower than the number of app's inputs.
    start({"monitor", "app"}, 2);
    auto c = exitCode(std::chrono::seconds(240));
    if (c == 1 && out().find("inotify-limit:") != std::string::npos) GTEST_SKIP() << "no user namespace here: " << out();
    EXPECT_EQ(c, 1) << out();
    std::smatch m;
    std::string text = out();
    ASSERT_TRUE(std::regex_search(text, m, std::regex("jolt monitor: can't watch ([^:]+): ([^\n]*)"))) << text;
    // The input it couldn't watch, the system's reason, the limit's value
    // and the sysctl.
    EXPECT_TRUE(m[1].str() == "." || Exists(Join(ws, m[1].str()))) << text;
    EXPECT_NE(m[2].str().find("no space left on device"), std::string::npos) << text;
    EXPECT_NE(m[2].str().find("fs.inotify.max_user_watches, 2;"), std::string::npos) << text;
    EXPECT_NE(m[2].str().find("sysctl fs.inotify.max_user_watches="), std::string::npos) << text;
}

TEST_F(MonitorTest, ENGINE017_S12_AnInputOutsideTheWorkspaceIsntWatched) {
    // The gcc toolchain from a directory outside the workspace, first on PATH.
    auto gxx = OnPath("g++");
    auto gcc = OnPath("gcc");
    ASSERT_TRUE(gxx && gcc);
    const std::string tools = Join(base, "tools");
    MkdirAll(tools);
    WriteFile(Join(tools, "g++.txt"), "the toolchain's directory\n");
    ASSERT_TRUE(Symlink(*gxx, Join(tools, "g++")));
    ASSERT_TRUE(Symlink(*gcc, Join(tools, "gcc")));
    std::string path(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", tools + ":" + path);
    start({"monitor", "app"});
    gopp::os::Setenv("PATH", path);
    watching(1);
    // The compiler replaced outside the workspace.
    RemoveAll(Join(tools, "g++"));
    ASSERT_TRUE(Symlink(*gxx, Join(tools, "g++")));
    WriteFile(Join(tools, "g++.txt"), "replaced\n");
    gopp::time::Sleep(gopp::time::Millisecond * 1500);
    EXPECT_EQ(count(out(), "changed: "), 0u) << out();
    EXPECT_EQ(count(out(), "; Ctrl-C to stop"), 1u) << out();
}

TEST_F(MonitorTest, ENGINE017_Rule2_FilesInExcludedDirectoriesArentWatched) {
    // app/vendor is excluded by the workspace's exclude list, and vendor of
    // the included workspace third_party/inc by its own (DSL-011, DSL-022);
    // the sources of lib and inc are there.
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  exclude        = ["app/vendor"]
  include        = ["third_party/inc"]
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("third_party/inc/jolt.workspace", "workspace {\n  exclude = [\"vendor\"]\n}\n");
    write("third_party/inc/jolt.build", R"(task inc {
  use rule.cxx.library
  cxx.sources = glob("vendor/*.cpp")
}
)");
    write("third_party/inc/vendor/inc.cpp", "int inc() { return 0; }\n");
    write("app/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = glob("vendor/*.cpp")
}
task app {
  requires = [lib, inc]
  use rule.cxx.executable
  cxx.sources = glob("src/*.cpp")
}
)");
    write("app/vendor/lib.cpp", "int lib() { return 0; }\n");
    start({"monitor", "app"});
    watching(1);
    EXPECT_NE(out().find("succeeded inc@linux-amd64-gcc"), std::string::npos) << out();
    // A source changed, and a file created, in each excluded directory.
    write("app/vendor/lib.cpp", "int lib() { return 1 - 1; }\n");
    write("app/vendor/more.cpp", "int more() { return 0; }\n");
    write("third_party/inc/vendor/inc.cpp", "int inc() { return 2 - 2; }\n");
    write("third_party/inc/vendor/more.cpp", "int more2() { return 0; }\n");
    gopp::time::Sleep(gopp::time::Millisecond * 1500);
    EXPECT_EQ(count(out(), "changed: "), 0u) << out();
    // Still watching the inputs outside them.
    write("app/src/main.cpp", "int lib();\nint main() { return lib() * 1; }\n");
    ASSERT_TRUE(waitFor("changed: ", 1, std::chrono::seconds(30))) << out();
    watching(2);
    EXPECT_EQ(count(out(), "changed: app/src/main.cpp\n"), 1u) << out();
}

TEST_F(MonitorTest, ENGINE017_Rule2_ARulesFileCreatedInARulesDirectoryStartsABuild) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/base.rules", "");
    start({"monitor", "app"});
    watching(1);
    write("rules/extra.rules", "");
    ASSERT_TRUE(waitFor("changed: rules/extra.rules\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    write("rules/more.classes", "");
    ASSERT_TRUE(waitFor("changed: rules/more.classes\n", 1, std::chrono::seconds(30))) << out();
    watching(3);
    RemoveAll(Join(ws, "rules", "extra.rules"));
    ASSERT_TRUE(waitFor("changed: rules/extra.rules\n", 2, std::chrono::seconds(30))) << out();
    watching(4);
    EXPECT_EQ(out().find("failed"), std::string::npos) << out();
}

TEST_F(MonitorTest, ENGINE017_Rule7_AFirstBuildsExitCode2ThatIsntARecipeErrorEndsMonitor) {
    // --remote with no scheduler configured (ENGINE-003 rule 13).
    start({"monitor", "--remote", "app"});
    EXPECT_EQ(exitCode(std::chrono::seconds(120)), 2) << out();
    // The error, as jolt build prints it.
    EXPECT_NE(out().find("needs a scheduler in jolt.workspace or client.conf"), std::string::npos) << out();
    EXPECT_EQ(out().find("; Ctrl-C to stop"), std::string::npos) << out();
}

TEST_F(MonitorTest, ENGINE017_Rule7_AFirstBuildsRecipeErrorKeepsMonitorWatching) {
    // An error in jolt.workspace, which jolt build reports with exit code 2.
    write("jolt.workspace", "workspace {\n  default_config = = linux-amd64-gcc\n}\n");
    start({"monitor", "app"});
    watching(1);
    EXPECT_NE(out().find("jolt.workspace:2:"), std::string::npos) << out();
    EXPECT_NE(out().find("the recipes have errors"), std::string::npos) << out();
    EXPECT_TRUE(running()) << out();
}

// A syntax error in a recipe, which its parse job reports and jolt build
// ends with exit code 1, is a recipe error: monitor watches the inputs of
// the last build whose evaluation succeeded too, so that saving a source
// starts a build.
TEST_F(MonitorTest, ENGINE017_Rule7_ASyntaxErrorReportedWithExitCode1KeepsTheLastGoodInputsWatched) {
    start({"monitor", "app"});
    watching(1);
    const std::size_t good = watched();
    std::string broken = recipe;
    broken.replace(broken.find("cxx.sources = [\"lib.cpp\"]"), std::string("cxx.sources = [").size(), "cxx.sources = = [");
    write("app/jolt.build", broken);
    ASSERT_TRUE(waitFor("changed: app/jolt.build\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    EXPECT_NE(after("changed: app/jolt.build\n").find("app/jolt.build:3:"), std::string::npos) << out();
    EXPECT_GE(watched(), good) << out();
    // app/lib.cpp, which only the first build read.
    write("app/lib.cpp", "int lib() { return 0 + 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/lib.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(3);
    EXPECT_GE(watched(), good) << out();
    write("app/jolt.build", recipe);
    ASSERT_TRUE(waitFor("changed: app/jolt.build\n", 2, std::chrono::seconds(30))) << out();
    watching(4);
    EXPECT_NE(after("changed: app/jolt.build\n", 2).find("build succeeded"), std::string::npos) << out();
}

// A broken rules file, which jolt build reports with exit code 1 before
// the build starts, and a broken classes file, which a parse job reports,
// are recipe errors too.
TEST_F(MonitorTest, ENGINE017_Rule7_ABrokenRulesOrClassesFileKeepsTheLastGoodInputsWatched) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("rules/base.rules", "");
    start({"monitor", "app"});
    watching(1);
    const std::size_t good = watched();
    write("rules/base.rules", "rule = =\n");
    ASSERT_TRUE(waitFor("changed: rules/base.rules\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    EXPECT_NE(after("changed: rules/base.rules\n").find("rules/base.rules:1:"), std::string::npos) << out();
    EXPECT_GE(watched(), good) << out();
    write("app/lib.cpp", "int lib() { return 0 + 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/lib.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(3);
    write("rules/base.rules", "");
    ASSERT_TRUE(waitFor("changed: rules/base.rules\n", 2, std::chrono::seconds(30))) << out();
    watching(4);
    EXPECT_NE(after("changed: rules/base.rules\n", 2).find("build succeeded"), std::string::npos) << out();

    write("rules/more.classes", "class = =\n");
    ASSERT_TRUE(waitFor("changed: rules/more.classes\n", 1, std::chrono::seconds(30))) << out();
    watching(5);
    EXPECT_NE(after("changed: rules/more.classes\n").find("rules/more.classes:1:"), std::string::npos) << out();
    EXPECT_GE(watched(), good) << out();
    write("app/lib.cpp", "int lib() { return 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/lib.cpp\n", 2, std::chrono::seconds(30))) << out();
    watching(6);
    EXPECT_TRUE(running()) << out();
}

// A remote include (DSL-024) that can't be fetched is a recipe error: the
// first build doesn't end monitor, and fixing jolt.workspace starts a
// build.
TEST_F(MonitorTest, ENGINE017_Rule7_AFirstBuildsRemoteIncludeThatCantBeFetchedKeepsMonitorWatching) {
    const std::string cfg = R"(config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";
    // Nothing listens on port 1.
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ url = \"https://127.0.0.1:1/pkgs.tar.gz\", sha256 = \"" +
                                std::string(64, '0') + "\" }]\n}\n" + cfg);
    start({"monitor", "app"});
    watching(1);
    EXPECT_NE(out().find("https://127.0.0.1:1/pkgs.tar.gz"), std::string::npos) << out();
    EXPECT_NE(out().find("the recipes have errors"), std::string::npos) << out();
    EXPECT_TRUE(running()) << out();
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n}\n" + cfg);
    ASSERT_TRUE(waitFor("changed: jolt.workspace\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    EXPECT_NE(after("changed: jolt.workspace\n").find("build succeeded"), std::string::npos) << out();
}

TEST_F(MonitorTest, ENGINE017_Rule7_ALaterBuildsExitCode2IsPrintedAndMonitorKeepsWatching) {
    start({"monitor", "app"});
    watching(1);
    // client.conf made invalid, which stops a build before it starts
    // (DSL-026), then a source saved.
    const std::string conf = Join(config, "jolt", "client.conf");
    WriteFile(conf, "running_interval = 1 s\nno_such_setting = 1\n");
    write("app/src/main.cpp", "int lib();\nint main() { return lib() + 0; }\n");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 1, std::chrono::seconds(30))) << out();
    watching(2);
    const std::string second = after("changed: app/src/main.cpp\n");
    EXPECT_NE(second.find("no_such_setting"), std::string::npos) << second;
    EXPECT_NE(second.find("build failed"), std::string::npos) << second;
    EXPECT_EQ(second.find("the recipes have errors"), std::string::npos) << second;
    EXPECT_TRUE(running()) << out();
    // Fixed, the next save builds.
    WriteFile(conf, "running_interval = 1 s\n");
    write("app/src/main.cpp", "int lib();\nint main() { return lib() + 1 - 1; }\n");
    ASSERT_TRUE(waitFor("changed: app/src/main.cpp\n", 2, std::chrono::seconds(30))) << out();
    watching(3);
    EXPECT_NE(after("changed: app/src/main.cpp\n", 2).find("build succeeded"), std::string::npos) << out();
}

}  // namespace

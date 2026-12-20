// End-to-end tests of cxx.debug_level = "lines" and the presets
// preset.cxx.release_traceback, preset.cxx.min_size_traceback and
// preset.cxx.traceback (CXX-018). S01 and S02 build and run a program with
// the configuration's gcc; the others check the commands cxx::Translate
// makes of the fields the rules evaluated, as the tests of the builtin
// presets do (DSL-032).
//
// The program of S01 is a go++ program: go++'s runtime takes SIGQUIT and
// prints its traceback (third_party/go++/src/runtime/traceback.cpp). It
// links a prebuilt go++, JOLT_TEST_GOPP: a directory with go++'s public
// headers in include/ and its library in lib/libgopp.a, which jolt.verify
// gets from the task jolt.test_gopp and the legacy test task from its
// gopp artifact. Without it S01 skips. The program of the other tests is
// plain C++, which needs no go++.
#include "acceptance/elf.hpp"
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bufio.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <span>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of CXX-018.feature, with the configurations of its
// scenarios.
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}

config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}

config rel {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.release
  use preset.cxx.traceback
}

config dbg {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.traceback
  use preset.cxx.debug
}
)";

// The function wait_forever blocks on line 12 until SIGQUIT comes, and the
// traceback is printed from a function it calls on that line. The local
// variable jolt_local_marker is named in full debug information only.
const char* mainText = R"(#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <stacktrace>
#include <string>

[[gnu::noipa]] int take(const sigset_t* set) { int sig = 0; sigwait(set, &sig); return sig; }
[[gnu::noipa]] void traceback(int) {
  std::string s = std::to_string(std::stacktrace::current());
  std::fputs(s.c_str(), stdout); std::fflush(stdout); }
[[gnu::noipa]] void wait_forever(const sigset_t* set) {
  traceback(take(set));
  std::_Exit(0);
}
int main() {
  volatile int jolt_local_marker = 7;
  sigset_t set; sigemptyset(&set); sigaddset(&set, SIGQUIT);
  std::signal(SIGQUIT, SIG_DFL); sigprocmask(SIG_BLOCK, &set, nullptr);
  std::puts("ready"); std::fflush(stdout);
  wait_forever(&set);
  return jolt_local_marker;
}
)";

// The go++ program of S01: wait_forever sleeps on line 12, on the main
// thread, until SIGQUIT comes, and go++'s runtime prints the traceback.
// main sleeps first, which starts go++'s runtime: that is done on the
// first sleep, and a SIGQUIT that came while it was, in musl's memset,
// which has no unwind tables, would get a traceback of that frame alone.
const char* goppMainText = R"(#include <gopp/fmt.hpp>
#include <gopp/time.hpp>

// Blocks until SIGQUIT comes: go++'s runtime prints its traceback, which
// names this function and the line it sleeps on. The runtime installs its
// handler of SIGQUIT before main.
[[gnu::noipa]] void wait_forever() {
  gopp::fmt::Println("ready");
  for (;;) {
    // The main thread sleeps: the traceback walks its stack by unwinding,
    // without frame pointers.
    gopp::time::Sleep(gopp::time::Hour);
  }
}

int main() { gopp::time::Sleep(gopp::time::Millisecond); wait_forever(); }
)";

// A library built elsewhere, as files of the workspace: its headers and
// its archive, with the system libraries it links.
const char* prebuiltRules = R"(rule prebuilt {
  param headers: list<path>
  param incpaths: list<path>
  param archives: list<path>
  param libs: list<string> = []

  export headers {
    files: list<path>    = headers
    incpaths: list<path> = incpaths
  }
  export archive {
    files: list<path>  = archives
    libs: list<string> = libs
  }
}
)";

// The prebuilt go++ (JOLT_TEST_GOPP), with the system libraries of go++'s
// rules/system.rules.
const char* goppBuild = R"(task gopp {
  use rule.prebuilt
  prebuilt.headers  = glob("include/**/*.hpp")
  prebuilt.incpaths = ["include"]
  prebuilt.archives = ["lib/libgopp.a"]
  prebuilt.libs     = ["uring", "ssl", "crypto", "z", "stdc++exp"]
}
)";

// The task app, with the lines of a scenario.
std::string appBuild(const std::string& lines) {
    return "task app {\n  use rule.cxx.executable\n" + lines + "  cxx.sources = [\"main.cpp\"]\n  cxx.std     = \"c++23\"\n  cxx.libs    = [\"stdc++exp\"]\n}\n";
}

class TracebackTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "traceback-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        WriteFile(Join(ws, "jolt.workspace"), workspaceText);
        WriteFile(Join(ws, "rules/.keep"), "");
        WriteFile(Join(ws, "app/main.cpp"), mainText);
        task("");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void task(const std::string& lines) { WriteFile(Join(ws, "app/jolt.build"), appBuild(lines)); }
    // The task app with cxx.debug_level = "lines" and cxx.debug_info.
    void linesTask(bool debugInfo) {
        WriteFile(Join(ws, "app/jolt.build"), std::string("task app {\n  use rule.cxx.executable\n  cxx.sources     = [\"main.cpp\"]\n"
                                                          "  cxx.std         = \"c++23\"\n  cxx.libs        = [\"stdc++exp\"]\n"
                                                          "  cxx.debug_level = \"lines\"\n  cxx.debug_info  = ") +
                                                  (debugInfo ? "true" : "false") + "\n}\n");
    }

    SessionResult session(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    // The command of the instance's job of kind (the compile of main.cpp
    // or the link) for the toolchain, as one string with a space at each
    // end: text as is, ${placeholder} and <path>.
    static std::string command(const SessionResult& r, const std::string& name, const std::string& kind, const std::string& toolchain = "gcc") {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + ")";
        for (const auto& j : i->jobs) {
            if (j.kind != kind) continue;
            jolt::cxx::Context ctx;
            ctx.toolchain = toolchain;
            ctx.target_os = toolchain == "msvc" ? "windows" : "linux";
            ctx.target_arch = "amd64";
            ctx.exec_os = "linux";
            ctx.task_dir = "app";
            ctx.task_name = "app";
            auto c = jolt::cxx::Translate(j.kind, j.fields, ctx);
            if (auto* e = std::get_if<std::string>(&c)) return "(error " + *e + ")";
            std::string s;
            for (const auto& a : std::get<jolt::cxx::Command>(c).run) {
                s += " ";
                for (const auto& seg : a.segments) {
                    if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                    if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                    if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
                }
            }
            return s + " ";
        }
        return "(no " + kind + " in " + name + ")";
    }
    static bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }
    std::string program(const std::string& config = "linux-amd64-gcc") const { return Join(ws, ".jolt/out", config, "app/bin/app"); }
};

}  // namespace

TEST_F(TracebackTest, CXX018_S01_AReleaseTracebackProgramNamesFunctionsFilesAndLinesOnSigquit) {
    const std::string prebuilt(gopp::os::Getenv("JOLT_TEST_GOPP").view());
    if (prebuilt.empty()) GTEST_SKIP() << "JOLT_TEST_GOPP isn't set: run the tests with jolt build jolt.verify or python3 -m jolt build test, or set it to a prebuilt go++ (AGENTS.md)";
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    // The prebuilt go++, copied into the workspace as the task gopp.
    for (const auto& rel : WalkTree(Join(prebuilt, "include"))) {
        const std::string src = Join(prebuilt, "include", rel), dst = Join(ws, "gopp/include", rel);
        if (IsDir(src)) {
            MkdirAll(dst);
            continue;
        }
        MkdirAll(Dir(dst));
        ASSERT_TRUE(CopyFile(src, dst)) << src;
        Chmod(dst, 0644);
    }
    MkdirAll(Join(ws, "gopp/lib"));
    ASSERT_TRUE(CopyFile(Join(prebuilt, "lib/libgopp.a"), Join(ws, "gopp/lib/libgopp.a")));
    Chmod(Join(ws, "gopp/lib/libgopp.a"), 0644);
    WriteFile(Join(ws, "rules/prebuilt.rules"), prebuiltRules);
    WriteFile(Join(ws, "gopp/jolt.build"), goppBuild);
    WriteFile(Join(ws, "app/main.cpp"), goppMainText);
    // go++'s settings (third_party/go++/jolt.build): C++26 with static
    // reflection; the program links fully statically against musl, as
    // Jolt's own (ADR-0016).
    WriteFile(Join(ws, "app/jolt.build"), "task app {\n  use rule.cxx.executable\n  use preset.cxx.release_traceback\n  requires     = [gopp]\n"
                                          "  cxx.sources  = [\"main.cpp\"]\n  cxx.std      = \"c++26\"\n"
                                          "  cxx.cxxflags = [\"-freflection\"]\n  cxx.ldflags  = [\"-static\"]\n}\n");
    auto r = session({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string c = command(r, "app@linux-amd64-gcc", "cxx.compile");
    EXPECT_TRUE(has(c, "-O2")) << c;
    EXPECT_TRUE(has(c, "-g1")) << c;
    EXPECT_FALSE(has(c, "-g")) << c;

    std::vector<gopp::string> none;
    auto cmd = gopp::os::exec::Command(program(), std::span<const gopp::string>(none));
    auto [out, oerr] = cmd->StdoutPipe();
    ASSERT_FALSE(oerr);
    auto [errPipe, eerr] = cmd->StderrPipe();
    ASSERT_FALSE(eerr);
    ASSERT_FALSE(cmd->Start());
    gopp::os::exec::Cmd* p = cmd.get();
    // A program that hasn't printed its traceback within 30 s is killed.
    auto stop = gopp::time::AfterFunc(std::chrono::seconds(30), [p] { (void)p->Process->Kill(); });
    gopp::bufio::Reader lines(out);
    auto [ready, rerr] = lines.ReadString('\n');
    ASSERT_EQ(ready, "ready\n");
    // The line can come before the main thread is back from writing it:
    // SIGQUIT is sent once the main thread sleeps (its state in
    // /proc/<pid>/stat, after the command's name in parentheses, is S), on
    // line 12, so that its traceback names that line, not line 8.
    const std::string stat = "/proc/" + std::to_string(p->Process->Pid) + "/stat";
    auto sleeping = [&] {
        const std::string s = ReadFile(stat);
        const size_t paren = s.rfind(')');
        return paren != std::string::npos && paren + 2 < s.size() && s[paren + 2] == 'S';
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!sleeping() && std::chrono::steady_clock::now() < deadline) gopp::time::Sleep(gopp::time::Millisecond);
    ASSERT_TRUE(sleeping()) << ReadFile(stat);
    ASSERT_FALSE(gopp::syscall::Kill(p->Process->Pid, gopp::syscall::SIGQUIT_));
    // go++ prints the traceback on standard error.
    auto [stderrText, serr] = gopp::io::ReadAll(*errPipe);
    auto [rest, aerr] = gopp::io::ReadAll(lines);
    stop->Stop();
    (void)cmd->Wait();
    const std::string traceback(gopp::asStringView(stderrText));
    EXPECT_NE(traceback.find("SIGQUIT"), std::string::npos) << traceback;
    EXPECT_NE(traceback.find("wait_forever"), std::string::npos) << traceback;
    EXPECT_NE(traceback.find("main.cpp:12"), std::string::npos) << traceback;
}

TEST_F(TracebackTest, CXX018_S02_LineTablesAreSmallerThanFullDebugInformation) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    task("  use preset.cxx.release_debug_info\n");
    auto r = session({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string full = DebugSections(ReadFile(program()));
    task("  use preset.cxx.release_traceback\n");
    r = session({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string lines = DebugSections(ReadFile(program()));
    ASSERT_FALSE(lines.empty());
    EXPECT_LT(lines.size(), full.size());
    // Full debug information names the local variable; line tables don't.
    EXPECT_NE(full.find("jolt_local_marker"), std::string::npos);
    EXPECT_EQ(lines.find("jolt_local_marker"), std::string::npos);
    // And still name the function, for a traceback.
    EXPECT_NE(lines.find("wait_forever"), std::string::npos);
}

TEST_F(TracebackTest, CXX018_S03_ClangKeepsLineTablesOnly) {
    task("  use preset.cxx.release_traceback\n");
    auto r = session({"app@linux-amd64-clang"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = command(r, "app@linux-amd64-clang", "cxx.compile", "clang");
    EXPECT_TRUE(has(c, "-gline-tables-only")) << c;
    EXPECT_FALSE(has(c, "-g")) << c;
    EXPECT_FALSE(has(c, "-g1")) << c;
}

TEST_F(TracebackTest, CXX018_S04_MinSizeTracebackOptimizesForSizeAndKeepsLineTables) {
    task("  use preset.cxx.min_size_traceback\n");
    auto r = session({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = command(r, "app@linux-amd64-gcc", "cxx.compile");
    EXPECT_TRUE(has(c, "-Os")) << c;
    EXPECT_TRUE(has(c, "-g1")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
    EXPECT_FALSE(has(c, "-g")) << c;
}

TEST_F(TracebackTest, CXX018_S05_PresetTracebackChangesAnEarlierPresetAndALaterOneChangesItBack) {
    auto r = session({"app@rel", "app@dbg"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string rel = command(r, "app@rel", "cxx.compile");
    EXPECT_TRUE(has(rel, "-O2")) << rel;
    EXPECT_TRUE(has(rel, "-DNDEBUG")) << rel;
    EXPECT_TRUE(has(rel, "-g1")) << rel;
    EXPECT_FALSE(has(rel, "-g")) << rel;
    std::string dbg = command(r, "app@dbg", "cxx.compile");
    EXPECT_TRUE(has(dbg, "-g")) << dbg;
    EXPECT_FALSE(has(dbg, "-g1")) << dbg;
}

TEST_F(TracebackTest, CXX018_S06_DebugLevelIsIgnoredWithoutDebugInformationAndWithMsvcLinesAreFull) {
    linesTask(false);
    auto r = session({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = command(r, "app@linux-amd64-gcc", "cxx.compile");
    EXPECT_EQ(c.find(" -g"), std::string::npos) << c;
    linesTask(true);
    r = session({"app@windows-amd64-msvc"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    c = command(r, "app@windows-amd64-msvc", "cxx.compile", "msvc");
    EXPECT_TRUE(has(c, "/Z7")) << c;
    std::string link = command(r, "app@windows-amd64-msvc", "cxx.link", "msvc");
    EXPECT_TRUE(has(link, "/DEBUG")) << link;
}

// Rule 4: debug_level is a field of each compile, which with
// debug_info = false is "full" whatever the task sets, so that it doesn't
// change a fingerprint where it changes no command; the link has none.
TEST_F(TracebackTest, CXX018_DebugLevelIsAFieldOfTheCompilesOnly) {
    task("  use preset.cxx.release_traceback\n");
    auto r = session({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "app@linux-amd64-gcc");
    ASSERT_TRUE(i);
    bool compiled = false, linked = false;
    for (const auto& j : i->jobs) {
        auto level = j.fields.find("debug_level");
        if (j.kind == "cxx.compile") {
            compiled = true;
            ASSERT_NE(level, j.fields.end());
            EXPECT_EQ(level->second.Plain(), "lines");
        }
        if (j.kind == "cxx.link") {
            linked = true;
            EXPECT_EQ(level, j.fields.end());
        }
    }
    EXPECT_TRUE(compiled);
    EXPECT_TRUE(linked);
    linesTask(false);
    r = session({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    i = instance(r, "app@linux-amd64-gcc");
    ASSERT_TRUE(i);
    for (const auto& j : i->jobs) {
        if (j.kind == "cxx.compile") {
            EXPECT_EQ(j.fields.at("debug_level").Plain(), "full");
        }
    }
}

// Rule 7: like CXX-013's params, debug_level doesn't reach the project of
// rule.cmake, whose family doesn't have it: the configuration's preset
// leaves it out (DSL-020 rule 8).
TEST_F(TracebackTest, CXX018_DebugLevelDoesntReachCmake) {
    WriteFile(Join(ws, "ext/jolt.build"), "task ext {\n  use rule.cmake\n}\n");
    WriteFile(Join(ws, "ext/CMakeLists.txt"), "cmake_minimum_required(VERSION 3.20)\nproject(ext C)\n");
    auto r = session({"ext@rel"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "ext@rel");
    ASSERT_TRUE(i);
    for (const auto& j : i->jobs) {
        EXPECT_EQ(j.fields.find("debug_level"), j.fields.end()) << j.kind;
        std::string all;
        for (const auto& a : j.run) {
            for (const auto& seg : a.segments) all += seg.text + " ";
        }
        EXPECT_EQ(all.find("-g1"), std::string::npos) << j.kind << all;
        EXPECT_EQ(all.find("line-tables"), std::string::npos) << j.kind << all;
    }
}

// Rules 5 and 6: the builtin presets' values (DSL-032 rules 3 and 7), as
// jolt inspect shows them.
TEST_F(TracebackTest, CXX018_ThePresetsValues) {
    SessionOptions o;
    o.print = [](const std::string&) {};
    o.cwd = ws;
    o.cache_dir = cache;
    auto values = [&](const std::string& name) {
        std::string s;
        for (const auto& d : InspectDefinitions(o, "preset." + name).definitions) {
            EXPECT_TRUE(d.builtin) << name;
            for (const auto& u : d.uses) s += "use preset." + u + "\n";
            for (const auto& v : d.values) s += v.name + " " + v.op + " " + v.text + "\n";
        }
        return s;
    };
    EXPECT_EQ(values("cxx.release_traceback"),
              "cxx.optimize = \"speed\"\ncxx.debug_info = true\ncxx.debug_level = \"lines\"\ncxx.defines += [\"NDEBUG\"]\n");
    EXPECT_EQ(values("cxx.min_size_traceback"),
              "cxx.optimize = \"size\"\ncxx.debug_info = true\ncxx.debug_level = \"lines\"\ncxx.defines += [\"NDEBUG\"]\n");
    EXPECT_EQ(values("cxx.traceback"), "cxx.debug_info = true\ncxx.debug_level = \"lines\"\n");
    // No preset without a family uses them (rule 5).
    for (const char* p : {"release", "release_debug_info", "debug", "min_size"}) {
        EXPECT_EQ(values(p).find("traceback"), std::string::npos) << p;
    }
}

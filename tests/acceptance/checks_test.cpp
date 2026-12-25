// End-to-end tests of check functions (DSL-044) and of the checks cc.* and
// cxx.* (CXX-019): a recipe asks the toolchain a question while its task is
// evaluated, and a cached check job gives the answer. They run the
// machine's gcc in the sandbox, and, for the scenarios that change the
// toolchain or break its compiler, a toolchain that a task provides
// (DSL-016), whose drivers the tests build.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config windows-amd64-gcc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "mingw"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
config sdk {
  os        = "linux"
  arch      = "arm64"
  toolchain = "poky"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

// DSL-044's Background, with the header the check asks for.
std::string netBuild(const std::string& header = "sys/epoll.h") {
    return R"(task net {
  use rule.cxx.library
  let epoll = cc.has_header(")" +
           header + R"(")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : ["poll.c"])
  cxx.defines = epoll ? ["HAVE_EPOLL=1"] : []
}
)";
}

// A compiler, archiver and linker for the toolchain that a task provides.
// Its sysroot's file have.txt lists the headers it has: it finds each
// #include <name> of its source there, or fails as a compiler does, and
// writes its arguments to its output. With the line KILL in that file it
// kills itself when it compiles a check.
const char* fakeDriver = R"(#include <signal.h>
#include <stdio.h>
#include <string.h>

static int ends(const char* s, const char* e) {
    size_t n = strlen(s), m = strlen(e);
    return n >= m && !strcmp(s + n - m, e);
}

static int has(const char* sysroot, const char* name) {
    char path[4096], line[512];
    snprintf(path, sizeof path, "%s/have.txt", sysroot);
    FILE* f = fopen(path, "r");
    int found = 0;
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strcmp(line, name)) found = 1;
    }
    if (f) fclose(f);
    return found;
}

int main(int argc, char** argv) {
    const char* out = 0;
    const char* sysroot = 0;
    const char* src = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strncmp(argv[i], "--sysroot=", 10)) sysroot = argv[i] + 10;
        else if (!strcmp(argv[i], "-MF") && i + 1 < argc) {
            FILE* d = fopen(argv[++i], "w");
            if (d) fclose(d);
        } else if (argv[i][0] != '-' && (ends(argv[i], ".c") || ends(argv[i], ".cpp"))) src = argv[i];
    }
    if (!out && argc > 2 && !strcmp(argv[1], "rcsD")) out = argv[2];
    if (src && sysroot && ends(src, "/check.c") && has(sysroot, "KILL")) raise(SIGKILL);
    if (src && sysroot) {
        FILE* in = fopen(src, "r");
        char line[1024];
        while (in && fgets(line, sizeof line, in)) {
            char name[512];
            if (sscanf(line, "#include <%511[^>]>", name) != 1) continue;
            if (!has(sysroot, name)) {
                fprintf(stderr, "check.c:1:10: fatal error: %s: No such file or directory\n", name);
                return 1;
            }
        }
        if (in) fclose(in);
    }
    if (!out) return 0;
    FILE* f = fopen(out, "w");
    if (!f) return 1;
    fprintf(f, "FAKE");
    for (int i = 1; i < argc; i++) fprintf(f, " %s", argv[i]);
    fprintf(f, "\n");
    fclose(f);
    return 0;
}
)";

// The rule of the toolchain's task: it builds the drivers with the
// machine's gcc, and copies the list of what the sysroot has.
const char* sdkRules = R"(host sh

toolchain poky : gcc { task = poky_sdk }

toolchain mingw : gcc {
  cc  = "x86_64-w64-mingw32-gcc"
  cxx = "x86_64-w64-mingw32-g++"
}

rule sdk {
  param src: path
  param have: path
  use host.sh
  job {
    inputs  = [src, have]
    outputs = ["sdk/bin/fake-gcc", "sdk/bin/fake-g++", "sdk/bin/fake-ar", "sdk/sysroot/have.txt"]
    run     = ["${host.sh}", "-c", "for t in gcc g++ ar; do gcc -o ${out}/sdk/bin/fake-$t \"$0\" || exit 1; done; while read -r l; do echo \"$l\"; done < \"$1\" > ${out}/sdk/sysroot/have.txt", src, have]
  }
}
)";

const char* sdkBuild = R"(task poky_sdk {
  use rule.sdk
  sdk.src  = "fake.c"
  sdk.have = "have.txt"

  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/fake-gcc"
    cxx     = "sdk/bin/fake-g++"
    ar      = "sdk/bin/fake-ar"
    sysroot = "sdk/sysroot"
  }
}
)";

// What a command of the tests gives besides its requests.
struct Options {
    bool kept = false;
    bool evaluate = false;
    int verbosity = 0;
};

class ChecksTest : public ::testing::Test {
protected:
    std::string ws, cache, printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "checks-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("rules/sdk.rules", sdkRules);
        write("sdk/have.txt", "stddef.h\nsys/epoll.h\n");
        write("sdk/jolt.build", sdkBuild);
        write("sdk/fake.c", fakeDriver);
        write("net/jolt.build", netBuild());
        write("net/net.c", "int net(void) { return 0; }\n");
        write("net/epoll.c", "#ifndef HAVE_EPOLL\n#error no HAVE_EPOLL\n#endif\nint net_poll(void) { return 1; }\n");
        write("net/poll.c", "int net_poll(void) { return 2; }\n");
    }
    void TearDown() override {
        if (ws.empty()) return;
        MakeTreeWritable(Dir(ws));
        RemoveAll(Dir(ws));
    }

    // A file last modified an hour ago, so that the index trusts its time.
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
        SetModTime(Join(ws, rel), gopp::time::Now().UnixNano() - 3600LL * 1000000000LL);
    }

    SessionResult run(std::vector<std::string> requests, Options with = {}) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.kept = with.kept;
        o.evaluate = with.evaluate;
        o.verbosity = with.verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    InspectResult inspect(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        return InspectTask(o, request, InspectLevel::instance);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::string errors(const InspectResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    bool has(const std::string& x) const { return printed.find(x) != std::string::npos; }
    // The sources of the compiles of the task instance, by name.
    static std::vector<std::string> compiled(const SessionResult& r, const std::string& instance) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == "cxx.compile" && j.fields.contains("source")) out.push_back(Base(j.fields.at("source").text));
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static const jolt::dsl::DeclaredJob* compileOf(const SessionResult& r, const std::string& source) {
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == "cxx.compile" && j.fields.contains("source") && Base(j.fields.at("source").text) == source) return &j;
            }
        }
        return nullptr;
    }
    // The jobs of the build's graph of the kind (lookup, or job for one
    // that ran) whose names hold text.
    static std::size_t count(const SessionResult& r, const std::string& kind, const std::string& text) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == kind && j.name.find(text) != std::string::npos ? 1 : 0;
        return n;
    }
    // The text of each log of a check job that the last builds wrote.
    std::vector<std::string> checkLogs() {
        std::vector<std::string> out;
        const std::string dir = Join(ws, ".jolt", "log");
        for (const auto& rel : WalkTree(dir)) {
            if (rel.find("/cxx.check/") != std::string::npos && rel.ends_with(".log")) out.push_back(ReadFile(Join(dir, rel)));
        }
        return out;
    }
    // The artifacts of check jobs in the local cache: their result files.
    std::vector<std::string> cachedResults() {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(cache)) {
            if (rel.ends_with("/files/result") && IsRegular(Join(cache, rel))) out.push_back(ReadFile(Join(cache, rel)));
        }
        return out;
    }

    using V = std::vector<std::string>;

    // CXX-019's Background: the task probe, whose export block has the
    // field answer, set to the check; before: lines before the export.
    void probe(const std::string& check, const std::string& before = "") {
        write("probe/jolt.build", "task probe {\n" + before + "  export probe {\n    answer = " + check + "\n  }\n}\n");
    }
    // The field answer as jolt inspect shows it, or its errors.
    std::string answer(const std::string& check, const std::string& config = "linux-amd64-gcc", const std::string& before = "") {
        probe(check, before);
        auto r = inspect("probe@" + config);
        if (r.exit_code != 0 || !r.inspection) return "error: " + errors(r);
        auto art = r.inspection->artifacts.find("probe");
        if (art == r.inspection->artifacts.end() || !art->second.contains("answer")) return "error: no answer";
        return art->second.at("answer").String();
    }
    // Whether the machine has a gcc that compiles for x86-64 Windows whose
    // headers a job's sandbox shows: the Nix shell's (JOLT_WINDOWS=1). A
    // distribution's, with its headers in /usr/x86_64-w64-mingw32/include,
    // doesn't count: no compile of a job finds windows.h there.
    static bool mingw() {
        auto [path, err] = gopp::os::exec::LookPath("x86_64-w64-mingw32-gcc");
        return !err && path.str().starts_with("/nix/store/");
    }
};

}  // namespace

// ---- DSL-044

TEST_F(ChecksTest, DSL044_S01_AChecksResultDecidesWhichSourcesATaskCompiles) {
    auto r = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("succeeded net@linux-amd64-gcc cxx.check cc.has_header(\"sys/epoll.h\") = true (")) << printed;
    EXPECT_EQ(compiled(r, "net@linux-amd64-gcc"), (V{"epoll.c", "net.c"}));
    const auto* epoll = compileOf(r, "epoll.c");
    ASSERT_NE(epoll, nullptr);
    V defines;
    for (const auto& d : epoll->fields.at("defines").items) defines.push_back(d.Plain());
    EXPECT_EQ(defines, V{"HAVE_EPOLL=1"});
    // The check job is no job of the task instance: it answers for the
    // toolchain (CXX-019 rule 3).
    for (const auto& i : r.instances) {
        EXPECT_NE(i.task, "cxx.check") << i.name;
        for (const auto& j : i.jobs) EXPECT_NE(j.kind, "cxx.check") << i.name;
    }
    // Its artifact holds the result and the log (rule 4).
    EXPECT_EQ(cachedResults(), V{"true\n"});
}

// S02: the answer comes from the cache; the scenario's shared cache is the
// local cache here.
TEST_F(ChecksTest, DSL044_S02_ACheckFoundInTheCacheDoesntRun) {
    auto first = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_EQ(count(first, "job", "cxx.check"), 1u);
    auto r = run({"net@linux-amd64-gcc"}, {.kept = true, .evaluate = true});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count(r, "job", "cxx.check"), 0u) << printed;
    EXPECT_EQ(count(r, "lookup", "cxx.check"), 1u);
    // A check found in a cache gets no line (rule 9).
    EXPECT_FALSE(has("cxx.check")) << printed;
    EXPECT_EQ(compiled(r, "net@linux-amd64-gcc"), (V{"epoll.c", "net.c"}));
}

TEST_F(ChecksTest, DSL044_S03_TheSameCheckInTwoTasksIsOneJob) {
    write("io/jolt.build", "task io {\n  use rule.cxx.library\n  cxx.sources = cc.has_header(\"sys/epoll.h\") ? [\"io.c\"] : []\n}\n");
    write("io/io.c", "int io(void) { return 0; }\n");
    auto r = run({"net@linux-amd64-gcc", "io@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count(r, "job", "cxx.check"), 1u) << printed;
    EXPECT_EQ(count(r, "lookup", "cxx.check"), 1u);
    EXPECT_EQ(compiled(r, "io@linux-amd64-gcc"), V{"io.c"});
    EXPECT_EQ(compiled(r, "net@linux-amd64-gcc"), (V{"epoll.c", "net.c"}));
}

TEST_F(ChecksTest, DSL044_S04_ASourceTheCompilerRejectsIsAnAnswerNotAFailure) {
    write("net/jolt.build", netBuild("sys/kqueue.h"));
    auto r = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("succeeded net@linux-amd64-gcc cxx.check cc.has_header(\"sys/kqueue.h\") = false (")) << printed;
    EXPECT_EQ(compiled(r, "net@linux-amd64-gcc"), (V{"net.c", "poll.c"}));
    // What the compiler printed about the source is no output of the build.
    EXPECT_FALSE(has("No such file or directory")) << printed;
    auto logs = checkLogs();
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_NE(logs[0].find("#include <sys/kqueue.h>"), std::string::npos) << logs[0];
    EXPECT_NE(logs[0].find("sys/kqueue.h: No such file or directory"), std::string::npos) << logs[0];
    EXPECT_NE(logs[0].find("command:"), std::string::npos) << logs[0];
    EXPECT_NE(logs[0].find("result: false"), std::string::npos) << logs[0];
    EXPECT_EQ(cachedResults(), V{"false\n"});
}

// S05, with a toolchain from a task whose compiler kills itself.
TEST_F(ChecksTest, DSL044_S05_ACheckThatCouldntBePerformedFailsTheBuildAndCachesNothing) {
    write("sdk/have.txt", "sys/epoll.h\nKILL\n");
    auto r = run({"net@sdk"});
    EXPECT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("net@sdk"), std::string::npos) << e;
    EXPECT_NE(e.find("cc.has_header(\"sys/epoll.h\")"), std::string::npos) << e;
    EXPECT_NE(e.find("net/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("killed by signal 9"), std::string::npos) << e;
    EXPECT_TRUE(cachedResults().empty());
    // Nothing of the task was compiled.
    EXPECT_FALSE(has("cxx.compile")) << printed;
}

// Rule 7: a check that was declared and never read fails nothing.
TEST_F(ChecksTest, DSL044_ACheckThatIsNeverReadFailsNothing) {
    write("sdk/have.txt", "sys/epoll.h\nKILL\n");
    write("net/jolt.build", "task net {\n  use rule.cxx.library\n  cxx.sources = [\"net.c\"] + (false ? (cc.has_header(\"sys/epoll.h\") ? [\"epoll.c\"] : []) : [\"poll.c\"])\n}\n");
    auto r = run({"net@sdk"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r, "net@sdk"), (V{"net.c", "poll.c"}));
    // It was declared when the evaluation began, and ran.
    EXPECT_EQ(count(r, "job", "cxx.check"), 1u) << printed;
    EXPECT_TRUE(cachedResults().empty());
}

// Rule 7: the checks whose arguments are literals are all declared when
// the evaluation begins, those of branches it doesn't take included, and
// each runs once; one whose argument is another check's result is
// declared when the evaluation reaches it.
TEST_F(ChecksTest, DSL044_TheLiteralChecksOfATaskAreDeclaredWhenItsEvaluationBegins) {
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  let epoll = cc.has_header("sys/epoll.h")
  let kqueue = cc.has_header("sys/event.h")
  let ports = epoll ? false : cc.has_header("port.h")
  let size = cc.sizeof(epoll ? "long" : "int")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : (kqueue ? ["kqueue.c"] : ["poll.c"]))
  cxx.defines = (epoll ? ["HAVE_EPOLL=1"] : []) + (ports ? ["HAVE_PORTS=1"] : []) + ["SIZE=${size}"]
}
)");
    auto r = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // port.h is asked though no branch that is taken reads it.
    for (const char* call : {"cc.has_header(\"sys/epoll.h\") = true", "cc.has_header(\"sys/event.h\") = false", "cc.has_header(\"port.h\") = false",
                             "cc.sizeof(\"long\") = 8"}) {
        EXPECT_TRUE(has(std::string("succeeded net@linux-amd64-gcc cxx.check ") + call + " (")) << call << "\n" << printed;
    }
    EXPECT_EQ(count(r, "job", "cxx.check"), 4u) << printed;
    EXPECT_FALSE(has("cc.sizeof(\"int\")")) << printed;
    // jolt inspect shows the ones the evaluation read.
    auto in = inspect("net@linux-amd64-gcc");
    ASSERT_TRUE(in.inspection) << errors(in);
    std::vector<std::string> read;
    for (const auto& c : in.inspection->checks) read.push_back(c.call);
    EXPECT_EQ(read, (V{"cc.has_header(\"sys/epoll.h\")", "cc.has_header(\"sys/event.h\")", "cc.sizeof(\"long\")"}));
}

// Rule 8: a toolchain's task is evaluated for its configuration with the
// builtin toolchain of its kind (DSL-016), so a check that it calls asks
// that one, and waits for nothing of its own: no cycle arises.
TEST_F(ChecksTest, DSL044_ACheckInAToolchainsTaskAsksTheBuiltinToolchain) {
    std::string build = sdkBuild;
    const std::string at = "  use rule.sdk\n";
    build.replace(build.find(at), at.size(), at + "  let epoll = cc.has_header(\"sys/epoll.h\")\n");
    write("sdk/jolt.build", build);
    write("sdk/have.txt", "stddef.h\n");
    auto r = run({"net@sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The machine's gcc has the header; the task's toolchain doesn't.
    EXPECT_TRUE(has("cxx.check cc.has_header(\"sys/epoll.h\") = true (")) << printed;
    EXPECT_TRUE(has("succeeded net@sdk cxx.check cc.has_header(\"sys/epoll.h\") = false (")) << printed;
    EXPECT_EQ(compiled(r, "net@sdk"), (V{"net.c", "poll.c"}));
}

// Rule 8: with a toolchain from a task, the check waits for the toolchain
// artifact, and compiles with it.
TEST_F(ChecksTest, DSL044_ACheckWaitsForTheToolchainOfATask) {
    auto r = run({"net@sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("succeeded net@sdk cxx.check cc.has_header(\"sys/epoll.h\") = true (")) << printed;
    EXPECT_LT(printed.find("succeeded poky_sdk@"), printed.find("succeeded net@sdk cxx.check")) << printed;
    EXPECT_EQ(compiled(r, "net@sdk"), (V{"epoll.c", "net.c"}));
    auto logs = checkLogs();
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_NE(logs[0].find("fake-gcc"), std::string::npos) << logs[0];
    EXPECT_NE(logs[0].find("--sysroot="), std::string::npos) << logs[0];
}

TEST_F(ChecksTest, DSL044_S06_ACheckInJoltWorkspaceIsAnEvaluationError) {
    write("jolt.workspace", std::string(workspaceText) + "config probing {\n  os        = cc.has_header(\"sys/epoll.h\") ? \"linux\" : \"macos\"\n  arch      = \"amd64\"\n"
                                                         "  toolchain = \"gcc\"\n}\n");
    auto r = run({"net@linux-amd64-gcc"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("jolt.workspace:29:"), std::string::npos) << e;
    EXPECT_NE(e.find("cc.has_header"), std::string::npos) << e;
    EXPECT_NE(e.find("needs the configuration of a task instance"), std::string::npos) << e;
}

TEST_F(ChecksTest, DSL044_S07_AKeptEvaluationIsUsedWhileItsChecksFingerprintsAreTheSame) {
    // Without JOLT_CHECK_KEPT, which looks the checks up anyway (rule 12,
    // the next test).
    const std::string saved(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
    gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    struct Restore {
        const std::string& saved;
        ~Restore() {
            if (!saved.empty()) gopp::os::Setenv("JOLT_CHECK_KEPT", saved);
        }
    } restore{saved};
    auto first = run({"net@linux-amd64-gcc"}, {.kept = true});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto r = run({"net@linux-amd64-gcc"}, {.kept = true, .verbosity = 2});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("kept: net@linux-amd64-gcc: its kept evaluation is used\n")) << printed;
    // No check is declared or looked up (rule 12).
    EXPECT_EQ(count(r, "lookup", "cxx.check"), 0u);
    EXPECT_EQ(count(r, "job", "cxx.check"), 0u);
    EXPECT_EQ(count(r, "check", "cxx.check"), 0u);
    EXPECT_EQ(compiled(r, "net@linux-amd64-gcc"), (V{"epoll.c", "net.c"}));
}

// Rule 12: with JOLT_CHECK_KEPT=1 the checks are looked up, and the kept
// evaluation is what evaluating gives.
TEST_F(ChecksTest, DSL044_CheckingAKeptEvaluationLooksItsChecksUp) {
    auto first = run({"net@linux-amd64-gcc"}, {.kept = true});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string saved(gopp::os::Getenv("JOLT_CHECK_KEPT").view());
    gopp::os::Setenv("JOLT_CHECK_KEPT", "1");
    auto r = run({"net@linux-amd64-gcc"}, {.kept = true, .verbosity = 2});
    if (saved.empty()) gopp::os::Unsetenv("JOLT_CHECK_KEPT");
    else gopp::os::Setenv("JOLT_CHECK_KEPT", saved);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(count(r, "lookup", "cxx.check"), 1u);
    EXPECT_EQ(count(r, "job", "cxx.check"), 0u);
}

// S08, with a toolchain from a task, whose sysroot loses the header.
TEST_F(ChecksTest, DSL044_S08_AChangeToTheToolchainEvaluatesTheTaskAgainAndAsksAgain) {
    auto first = run({"net@sdk"}, {.kept = true});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_EQ(compiled(first, "net@sdk"), (V{"epoll.c", "net.c"}));
    write("sdk/have.txt", "stddef.h\n");
    auto r = run({"net@sdk"}, {.kept = true, .verbosity = 2});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(has("kept: net@sdk: its kept evaluation is used")) << printed;
    EXPECT_TRUE(has("kept: net@sdk: evaluated because the check cc.has_header(\"sys/epoll.h\") is another job")) << printed;
    EXPECT_EQ(count(r, "job", "cxx.check"), 1u);
    EXPECT_TRUE(has("succeeded net@sdk cxx.check cc.has_header(\"sys/epoll.h\") = false (")) << printed;
    EXPECT_EQ(compiled(r, "net@sdk"), (V{"net.c", "poll.c"}));
}

// S07 with a toolchain from a task: the kept evaluation is used while the
// toolchain's jobs are the same.
TEST_F(ChecksTest, DSL044_AKeptEvaluationWithAToolchainOfATaskIsUsed) {
    auto first = run({"net@sdk"}, {.kept = true});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto r = run({"net@sdk"}, {.kept = true, .verbosity = 2});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(has("kept: net@sdk: its kept evaluation is used\n")) << printed;
    EXPECT_EQ(count(r, "job", "cxx.check"), 0u);
    EXPECT_EQ(compiled(r, "net@sdk"), (V{"epoll.c", "net.c"}));
}

TEST_F(ChecksTest, DSL044_S09_JoltInspectShowsTheChecksATaskInstanceRead) {
    auto r = inspect("net@linux-amd64-gcc");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    ASSERT_EQ(r.inspection->checks.size(), 1u);
    EXPECT_EQ(r.inspection->checks[0].call, "cc.has_header(\"sys/epoll.h\")");
    EXPECT_EQ(r.inspection->checks[0].result, "true");
    // It ran the check job, as jolt build does (rule 10): a build finds it.
    auto b = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(b.exit_code, 0) << errors(b) << printed;
    EXPECT_EQ(count(b, "job", "cxx.check"), 0u) << printed;
}

// Rule 1: a result decides the task instance's requires.
TEST_F(ChecksTest, DSL044_AResultDecidesTheRequires) {
    write("io/jolt.build", "task io {\n  use rule.cxx.library\n  cxx.sources = [\"io.c\"]\n}\n");
    write("io/io.c", "int io(void) { return 0; }\n");
    write("net/jolt.build", "task net {\n  use rule.cxx.library\n  requires    = cc.has_header(\"sys/epoll.h\") ? [io] : []\n  cxx.sources = [\"net.c\"]\n}\n");
    auto r = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r, "io@linux-amd64-gcc"), V{"io.c"});
    EXPECT_EQ(count(r, "job", "cxx.check"), 1u);
}

// Rule 3: an argument may come from the result of another check; rule 7:
// such a call is declared when the evaluation reaches it.
TEST_F(ChecksTest, DSL044_AnArgumentMayComeFromAnotherChecksResult) {
    EXPECT_EQ(answer("cc.has_header(cc.has_header(\"sys/epoll.h\") ? \"sys/epoll.h\" : \"no/such.h\")"), "true");
    EXPECT_EQ(answer("cc.sizeof(cc.has_header(\"sys/epoll.h\") ? \"long\" : \"char\")"), "8");
}

// Rule 2: a check in a rule's body.
TEST_F(ChecksTest, DSL044_ACheckInARulesBody) {
    write("rules/asks.rules", "rule asks {\n  param header: string\n  provide found = cc.has_header(header)\n}\n");
    write("probe/jolt.build", "task probe {\n  a = use rule.asks {\n    header = \"unistd.h\"\n  }\n  export probe {\n    answer = a.found\n  }\n}\n");
    auto r = inspect("probe@linux-amd64-gcc");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    ASSERT_EQ(r.inspection->checks.size(), 1u);
    EXPECT_EQ(r.inspection->checks[0].call, "cc.has_header(\"unistd.h\")");
}

// Rule 2: a check may be called wherever an expression is evaluated for
// one task instance: a use block, a file block, a switch case, a preset
// the task applies, the default of a rule's param and a class's task.
// epoll.c compiles only with the define each place gives. Rule 5: the six
// task instances share one check job.
TEST_F(ChecksTest, DSL044_ACheckInAUseBlockAFileBlockASwitchAPresetAParamsDefaultAndAClass) {
    write("jolt.build", R"jolt(preset probed {
  cxx.defines = cc.has_header("sys/epoll.h") ? ["HAVE_EPOLL=1"] : []
}
)jolt");
    write("rules/asks.rules", R"jolt(rule defaulted {
  param found: bool = cc.has_header("sys/epoll.h")
  provide found = found
}
)jolt");
    write("rules/net.classes", R"jolt(class netlib {
  task ${name} {
    use rule.cxx.library
    cxx.sources = ["net.c"] + (cc.has_header("sys/epoll.h") ? ["epoll.c"] : ["poll.c"])
    cxx.defines = cc.has_header("sys/epoll.h") ? ["HAVE_EPOLL=1"] : []
  }
}
)jolt");
    write("places/jolt.build", R"jolt(task in_use {
  use rule.cxx.library {
    sources = ["net.c"] + (cc.has_header("sys/epoll.h") ? ["epoll.c"] : ["poll.c"])
    defines = cc.has_header("sys/epoll.h") ? ["HAVE_EPOLL=1"] : []
  }
}

task in_file {
  use rule.cxx.library
  cxx.sources = ["net.c", "epoll.c"]
  file "epoll.c" {
    cxx.defines += cc.has_header("sys/epoll.h") ? ["HAVE_EPOLL=1"] : []
  }
}

task in_switch {
  use rule.cxx.library
  cxx.sources = ["net.c"]
  switch config.os {
    case "linux" {
      cxx.sources += cc.has_header("sys/epoll.h") ? ["epoll.c"] : ["poll.c"]
      cxx.defines += cc.has_header("sys/epoll.h") ? ["HAVE_EPOLL=1"] : []
    }
  }
}

task in_preset {
  use rule.cxx.library
  use preset.probed
  cxx.sources = ["net.c", "epoll.c"]
}

task in_default {
  got = use rule.defaulted
  use rule.cxx.library {
    sources = ["net.c"] + (got.found ? ["epoll.c"] : ["poll.c"])
    defines = got.found ? ["HAVE_EPOLL=1"] : []
  }
}
)jolt");
    write("comp/jolt.build", "component comp {\n  use class.netlib\n}\n");
    for (const char* dir : {"places", "comp"}) {
        write(Join(dir, "net.c"), "int net(void) { return 0; }\n");
        write(Join(dir, "epoll.c"), "#ifndef HAVE_EPOLL\n#error no HAVE_EPOLL\n#endif\nint net_poll(void) { return 1; }\n");
        write(Join(dir, "poll.c"), "int net_poll(void) { return 2; }\n");
    }
    auto r = run({"in_use", "in_file", "in_switch", "in_preset", "in_default", "comp"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* task : {"in_use", "in_file", "in_switch", "in_preset", "in_default", "comp"}) {
        EXPECT_EQ(compiled(r, std::string(task) + "@linux-amd64-gcc"), (V{"epoll.c", "net.c"})) << task;
    }
    EXPECT_EQ(count(r, "job", "cxx.check"), 1u) << printed;
}

// ---- CXX-019

TEST_F(ChecksTest, CXX019_S01_AHeaderIsFoundByThePreprocessor) {
    EXPECT_EQ(answer("cc.has_header(\"unistd.h\")"), "true");
    // check_header also compiles it (rule 4).
    EXPECT_EQ(answer("cc.check_header(\"unistd.h\")"), "true");
}

TEST_F(ChecksTest, CXX019_S02_AHeaderOfAnotherPlatformIsNotFound) {
    EXPECT_EQ(answer("cc.has_header(\"windows.h\")"), "false");
    EXPECT_EQ(answer("cc.check_header(\"windows.h\")"), "false");
}

TEST_F(ChecksTest, CXX019_S03_TheAnswerIsTheTargetsWhenCrossCompiling) {
    if (!mingw()) GTEST_SKIP() << "no x86_64-w64-mingw32-gcc of the Nix shell on PATH (shell.nix adds it with JOLT_WINDOWS=1)";
    EXPECT_EQ(answer("cc.has_header(\"windows.h\")", "windows-amd64-gcc"), "true");
    EXPECT_EQ(answer("cc.has_header(\"sys/epoll.h\")", "windows-amd64-gcc"), "false");
}

TEST_F(ChecksTest, CXX019_S04_ASymbolThatAHeaderDeclares) {
    EXPECT_EQ(answer("cc.has_header_symbol(\"fcntl.h\", \"O_CLOEXEC\")"), "true");
    // A function, and a name the header doesn't declare.
    EXPECT_EQ(answer("cc.has_header_symbol(\"string.h\", \"memcpy\")"), "true");
    EXPECT_EQ(answer("cc.has_header_symbol(\"fcntl.h\", \"O_NO_SUCH_FLAG\")"), "false");
}

TEST_F(ChecksTest, CXX019_S05_AFunctionTheLibrariesHaveAndOneTheyLack) {
    EXPECT_EQ(answer("cc.has_function(\"strlcpy_does_not_exist\")"), "false");
    EXPECT_EQ(answer("cc.has_function(\"memcpy\")"), "true");
    // With includes, they declare it (rule 6).
    EXPECT_EQ(answer("cc.has_function(\"memcpy\", includes = [\"string.h\"])"), "true");
    EXPECT_EQ(answer("cc.has_function(\"strlcpy_does_not_exist\", includes = [\"string.h\"])"), "false");
    EXPECT_EQ(answer("cxx.has_function(\"memcpy\")"), "true");
}

TEST_F(ChecksTest, CXX019_S06_AFunctionInASystemLibraryGivenWithRequires) {
    write("rules/system.rules", "syslib z { libs = [\"z\"] }\n");
    EXPECT_EQ(answer("cc.has_function(\"deflate\", requires = [syslib.z])"), "true");
    EXPECT_EQ(answer("cc.has_function(\"deflate\")"), "false");
    // A system library that isn't defined (rule 2).
    const std::string e = answer("cc.has_function(\"deflate\", requires = [syslib.nope])");
    EXPECT_NE(e.find("there is no system library named \"syslib.nope\""), std::string::npos) << e;
}

TEST_F(ChecksTest, CXX019_S07_ATypeAndAMemberOfAStruct) {
    EXPECT_EQ(answer("cc.has_member(\"struct stat\", \"st_mtim\", includes = [\"sys/stat.h\"])"), "true");
    EXPECT_EQ(answer("cc.has_member(\"struct stat\", \"st_no_such_member\", includes = [\"sys/stat.h\"])"), "false");
    EXPECT_EQ(answer("cc.has_type(\"struct no_such_type\")"), "false");
    EXPECT_EQ(answer("cc.has_type(\"size_t\", includes = [\"stddef.h\"])"), "true");
}

TEST_F(ChecksTest, CXX019_S08_TheSizeAndAlignmentOfATypeAreTheTargets) {
    EXPECT_EQ(answer("cc.sizeof(\"long\")"), "8");
    EXPECT_EQ(answer("cc.alignment(\"double\")"), "8");
    EXPECT_EQ(answer("cc.sizeof(\"struct no_such_type\")"), "-1");
    EXPECT_EQ(answer("cc.alignment(\"struct no_such_type\")"), "-1");
    EXPECT_EQ(answer("cc.alignment(\"char\")"), "1");
    // -m32 gives the target another long: the size is the compile's.
    EXPECT_EQ(answer("cxx.sizeof(\"wchar_t\")"), "4");
    if (!mingw()) return;
    EXPECT_EQ(answer("cc.sizeof(\"long\")", "windows-amd64-gcc"), "4");
}

TEST_F(ChecksTest, CXX019_S09_TheByteOrderOfTheTarget) { EXPECT_EQ(answer("cc.endian()"), "\"little\""); }

// S10: the source's file is given as a path (rule 10).
TEST_F(ChecksTest, CXX019_S10_ASourceOfTheRecipeCompilesAsCxxAndLinks) {
    write("probe/atomic.cpp", "#include <atomic>\nint main() { std::atomic<long long> v{0}; return static_cast<int>(v.load()); }\n");
    EXPECT_EQ(answer("cxx.links(src)", "linux-amd64-gcc", "  let src: path = \"atomic.cpp\"\n"), "true");
    EXPECT_EQ(answer("cxx.compiles(\"int main() { return no_such_name; }\")"), "false");
    EXPECT_EQ(answer("cxx.compiles(\"int main() { return 0; }\")"), "true");
    // A source that compiles and doesn't link.
    EXPECT_EQ(answer("cc.compiles(\"int no_such_function(void); int main(void) { return no_such_function(); }\")"), "true");
    EXPECT_EQ(answer("cc.links(\"int no_such_function(void); int main(void) { return no_such_function(); }\")"), "false");
    // A path that names no workspace file.
    const std::string e = answer("cxx.links(src)", "linux-amd64-gcc", "  let src: path = \"none.cpp\"\n");
    EXPECT_NE(e.find("probe/none.cpp"), std::string::npos) << e;
}

TEST_F(ChecksTest, CXX019_S11_AFlagTheCompilerAcceptsAndOneItDoesntKnow) {
    EXPECT_EQ(answer("cc.has_argument(\"-Wno-such-warning-exists\")"), "false");
    EXPECT_EQ(answer("cc.has_argument(\"-fno-strict-aliasing\")"), "true");
    EXPECT_EQ(answer("cc.has_argument(\"-Wno-unused-parameter\")"), "true");
    EXPECT_EQ(answer("cc.has_argument(\"-fno-such-option-exists\")"), "false");
    EXPECT_EQ(answer("cc.has_link_argument(\"-Wl,--no-such-option\")"), "false");
    EXPECT_EQ(answer("cc.has_link_argument(\"-Wl,--as-needed\")"), "true");
}

TEST_F(ChecksTest, CXX019_S12_ALibraryTheLinkerFinds) {
    EXPECT_EQ(answer("cc.has_library(\"m\")"), "true");
    EXPECT_EQ(answer("cc.has_library(\"no_such_library\")"), "false");
}

TEST_F(ChecksTest, CXX019_S13_ANamedArgumentTheFunctionDoesntHaveIsAnEvaluationError) {
    const std::string e = answer("cc.has_header(\"unistd.h\", ldflags = [\"-static\"])");
    EXPECT_NE(e.find("probe/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("ldflags"), std::string::npos) << e;
    EXPECT_NE(e.find("cc.has_header doesn't link"), std::string::npos) << e;
}

// Rule 2: flags and defines reach the compile, and std is the call's.
TEST_F(ChecksTest, CXX019_TheNamedArgumentsReachTheCompile) {
    EXPECT_EQ(answer("cc.compiles(\"#ifndef ASKED\\n#error not asked\\n#endif\\n\", defines = [\"ASKED=1\"])"), "true");
    EXPECT_EQ(answer("cc.compiles(\"#ifndef ASKED\\n#error not asked\\n#endif\\n\")"), "false");
    EXPECT_EQ(answer("cc.compiles(\"#ifndef ASKED\\n#error not asked\\n#endif\\n\", flags = [\"-DASKED\"])"), "true");
    EXPECT_EQ(answer("cc.compiles(\"#ifndef ASKED\\n#error not asked\\n#endif\\n\", prefix = \"#define ASKED 1\")"), "true");
    EXPECT_EQ(answer("cxx.compiles(\"#if __cplusplus < 202302L\\n#error old\\n#endif\\n\", std = \"c++23\")"), "true");
    EXPECT_EQ(answer("cxx.compiles(\"#if __cplusplus < 202302L\\n#error old\\n#endif\\n\", std = \"c++17\")"), "false");
}

// Rule 3: a check doesn't get the task's cxx.* values: the same call has
// the same answer in every task.
TEST_F(ChecksTest, CXX019_ACheckDoesntGetTheTasksValues) {
    write("probe/jolt.build", "task probe {\n  use rule.cxx.library\n  cxx.sources = []\n  cxx.defines = [\"ASKED=1\"]\n  export probe {\n"
                              "    answer = cc.compiles(\"#ifndef ASKED\\n#error not asked\\n#endif\\n\")\n  }\n}\n");
    auto r = inspect("probe@linux-amd64-gcc");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    EXPECT_EQ(r.inspection->artifacts.at("probe").at("answer").String(), "false");
}

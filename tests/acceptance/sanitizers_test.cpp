// End-to-end tests of cxx.warnings = "strict" and cxx.sanitizers (CXX-011)
// with the builtin presets preset.cxx.strict, asan and ubsan (DSL-032).
//
// The compiles of S01, S02, S06 and S07 use the configuration's gcc. A
// sanitized program needs the sanitizers' runtimes, which a gcc for musl,
// as the Nix shell's, doesn't have: S03 to S05 link and run with the first
// of gcc and x86_64-unknown-linux-gnu-gcc (the shell's glibc gcc) whose
// runtime of the sanitizer they need exists (-print-file-name), as a
// toolchain definition gcc-san, and skip naming the sanitizer and the
// toolchains otherwise. Their test program is a stand-in for a googletest
// program, which writes a JUnit report as googletest does once its test
// passes: googletest itself is built for the shell's musl gcc only.
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of CXX-011, with the configurations asan and ubsan.
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config asan {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc-san"
  use preset.cxx.asan
}

config ubsan {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc-san"
  use preset.cxx.ubsan
}

config msan {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
  use preset.cxx.msan
}
)";

const char* buildText = R"(task lib {
  use rule.cxx.library
  cxx.sources = ["src/lib.cpp", "src/parse.cpp", "src/util.c"]
  cxx.headers = ["src/lib.h"]
  export headers { incpaths = ["src"] }
}

task lib.tests {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["tests/tests.cpp"]
}

task unittests {
  requires = [lib.tests]
  use rule.googletest.run
}
)";

// The test program: a stand-in for a googletest program, which runs body
// and, if the environment has the sanitizer options of CXX-011 rule 5 for
// the sanitizers in expect, writes the report of one passed test case to
// the file --gtest_output names. The includes aren't at the start of a
// line of this file (ADR-0021's check reads those).
std::string testsSource(const std::string& body, const std::string& expect) {
    return std::string("#include <climits>\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n#include \"lib.h\"\n") +
           "static bool env(const char* name, const char* want) {\n"
           "  const char* v = std::getenv(name);\n"
           "  std::printf(\"%s=%s\\n\", name, v ? v : \"\");\n"
           "  return !want || (v && std::strcmp(v, want) == 0);\n"
           "}\n"
           "int main(int argc, char** argv) {\n"
           "  const char* out = nullptr;\n"
           "  for (int i = 1; i < argc; ++i) {\n"
           "    if (std::strncmp(argv[i], \"--gtest_output=xml:\", 19) == 0) out = argv[i] + 19;\n"
           "  }\n"
           "  bool ok = " + expect + ";\n"
           "  " + body + "\n"
           "  if (!ok || !out || lib() != 1) return 3;\n"
           "  std::FILE* f = std::fopen(out, \"w\");\n"
           "  if (!f) return 4;\n"
           "  std::fputs(\"<?xml version=\\\"1.0\\\" encoding=\\\"UTF-8\\\"?>\\n<testsuites tests=\\\"1\\\" failures=\\\"0\\\" disabled=\\\"0\\\" "
           "errors=\\\"0\\\" name=\\\"AllTests\\\">\\n  <testsuite name=\\\"Lib\\\" tests=\\\"1\\\" failures=\\\"0\\\" disabled=\\\"0\\\" "
           "errors=\\\"0\\\">\\n    <testcase name=\\\"Works\\\" status=\\\"run\\\" result=\\\"completed\\\" classname=\\\"Lib\\\" />\\n  "
           "</testsuite>\\n</testsuites>\\n\", f);\n"
           "  std::fclose(f);\n"
           "  return 0;\n"
           "}\n";
}

class SanitizersTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "sanitizers-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        write("rules/toolchains.rules", "toolchain gcc-san : gcc {\n  cc  = \"gcc\"\n  cxx = \"g++\"\n}\n");
        write("jolt.build", buildText);
        write("src/lib.h", "#pragma once\n#ifdef __cplusplus\nextern \"C\" int util(int);\n#endif\nint lib();\n");
        write("src/lib.cpp", "#include \"lib.h\"\nint lib() { return util(1); }\n");
        write("src/parse.cpp", "#include \"lib.h\"\nint parse(long n) { return static_cast<int>(n); }\n");
        write("src/util.c", "int util(int x) { return x; }\n");
        write("tests/tests.cpp", testsSource("", "true"));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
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
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    SessionResult run(std::vector<std::string> requests) { return session(std::move(requests), true); }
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
    // The command of each of the instance's jobs of kind, as one string:
    // text as is, ${placeholder} and <path>.
    static std::vector<std::string> commands(const SessionResult& r, const std::string& name, const std::string& kind) {
        std::vector<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind != kind) continue;
            std::string s;
            for (const auto& a : j.run) {
                s += " ";
                for (const auto& seg : a.segments) {
                    if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                    if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                    if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
                }
            }
            out.push_back(s + " ");
        }
        return out;
    }
    static bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.find(" " + kind + " ") != std::string::npos) ++n;
        }
        return n;
    }

    // A gcc whose runtime of the sanitizer exists: the shell's gcc, or its
    // glibc gcc; nothing if neither has it.
    static std::optional<std::pair<std::string, std::string>> sanitizerGcc(const std::string& runtime) {
        for (const auto& [cc, cxx] : {std::pair<std::string, std::string>{"gcc", "g++"}, {"x86_64-unknown-linux-gnu-gcc", "x86_64-unknown-linux-gnu-g++"}}) {
            auto p = jolt::ident::Output({cc, "-print-file-name=" + runtime});
            if (!p) continue;
            p->erase(p->find_last_not_of("\n") + 1);
            if (p->starts_with("/") && IsRegular(*p)) return std::pair{cc, cxx};
        }
        return std::nullopt;
    }
    // Makes gcc-san that gcc, or says why the test can't run.
    std::optional<std::string> useSanitizerGcc(const std::string& sanitizer, const std::string& runtime) {
        if (auto why = jolt::sandbox::Unavailable()) return *why;
        auto gcc = sanitizerGcc(runtime);
        if (!gcc) return "no toolchain can link " + sanitizer + ": neither gcc nor x86_64-unknown-linux-gnu-gcc has " + runtime;
        write("rules/toolchains.rules", "toolchain gcc-san : gcc {\n  cc  = \"" + gcc->first + "\"\n  cxx = \"" + gcc->second + "\"\n}\n");
        return std::nullopt;
    }
};

}  // namespace

TEST_F(SanitizersTest, CXX011_S01_PresetCxxStrictCompilesWithTheStrictWarnings) {
    replace("jolt.build", "  use rule.cxx.library\n", "  use preset.cxx.strict\n  use rule.cxx.library\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = commands(r, "lib@linux-amd64-gcc", "cxx.compile");
    ASSERT_EQ(compiles.size(), 3u);
    for (const auto& c : compiles) {
        for (const char* w : {"-Wall", "-Wextra", "-Werror", "-Wpedantic", "-Wshadow", "-Wconversion", "-Wsign-conversion"}) {
            EXPECT_TRUE(has(c, w)) << w << c;
        }
        // The C++-only flags for the C++ sources only.
        const bool cxx = c.find("util.c>") == std::string::npos;
        for (const char* w : {"-Wnon-virtual-dtor", "-Wold-style-cast", "-Woverloaded-virtual"}) EXPECT_EQ(has(c, w), cxx) << w << c;
    }
}

TEST_F(SanitizersTest, CXX011_S02_AStrictWarningFailsTheCompile) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    // Without strict, parse.cpp compiles.
    write("src/parse.cpp", "#include \"lib.h\"\nint parse(long n) {\n  int r = n;\n  return r;\n}\n");
    auto ok = run({"lib"});
    ASSERT_EQ(ok.exit_code, 0) << errors(ok) << printed;
    replace("jolt.build", "  use rule.cxx.library\n", "  use preset.cxx.strict\n  use rule.cxx.library\n");
    auto r = run({"lib"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::size_t line = printed.find("failed lib@linux-amd64-gcc cxx.compile src/parse.cpp.o");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("-Werror=conversion", line), std::string::npos) << printed;
}

TEST_F(SanitizersTest, CXX011_S03_AConfigurationBuildsAndTestsEverythingWithAddressSanitizer) {
    if (auto why = useSanitizerGcc("address", "libasan.so")) GTEST_SKIP() << *why;
    if (!sanitizerGcc("libubsan.so")) GTEST_SKIP() << "no toolchain can link undefined: neither gcc nor x86_64-unknown-linux-gnu-gcc has libubsan.so";
    write("tests/tests.cpp", testsSource("", "env(\"ASAN_OPTIONS\", \"halt_on_error=1:detect_leaks=1\") & "
                                             "env(\"UBSAN_OPTIONS\", \"halt_on_error=1:print_stacktrace=1\") & env(\"TSAN_OPTIONS\", nullptr)"));
    auto r = run({"unittests@asan"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& [name, kind] : std::vector<std::pair<std::string, std::string>>{
             {"lib@asan", "cxx.compile"}, {"lib.tests@asan", "cxx.compile"}, {"lib.tests@asan", "cxx.link"}}) {
        auto cs = commands(r, name, kind);
        ASSERT_FALSE(cs.empty()) << name << kind;
        for (const auto& c : cs) EXPECT_NE(c.find(" -fsanitize=address -fsanitize=undefined "), std::string::npos) << name << c;
    }
    // The test program's bin artifact records its sanitizers, and its test
    // job ran with their options (the program checks them).
    const InstanceInfo* u = instance(r, "unittests@asan");
    ASSERT_TRUE(u);
    std::size_t runs = 0;
    for (const auto& j : u->jobs) {
        if (j.kind != "googletest.run") continue;
        ++runs;
        ASSERT_TRUE(j.fields.contains("sanitizers"));
        EXPECT_EQ(j.fields.at("sanitizers").items.size(), 2u);
    }
    EXPECT_EQ(runs, 1u);
    EXPECT_NE(printed.find("ASAN_OPTIONS=halt_on_error=1:detect_leaks=1"), std::string::npos) << printed;
    EXPECT_EQ(ranOfKind(r, "googletest.run"), 1u) << printed;
    // In the configuration without sanitizers, the test job has none.
    auto plain = evaluate({"unittests"});
    ASSERT_EQ(plain.exit_code, 0) << errors(plain);
    for (const auto& j : instance(plain, "unittests@linux-amd64-gcc")->jobs) EXPECT_FALSE(j.fields.contains("sanitizers")) << j.kind;
}

TEST_F(SanitizersTest, CXX011_S04_ASanitizerReportFailsTheTest) {
    if (auto why = useSanitizerGcc("address", "libasan.so")) GTEST_SKIP() << *why;
    if (!sanitizerGcc("libubsan.so")) GTEST_SKIP() << "no toolchain can link undefined: neither gcc nor x86_64-unknown-linux-gnu-gcc has libubsan.so";
    // One element past the end of an array.
    // (Through a function the compiler can't see into, so that
    // UndefinedBehaviorSanitizer's object-size check, which knows the
    // array's size where it is allocated, doesn't report it first.)
    write("tests/tests.cpp", testsSource("int (*volatile at)(const int*, int) = [](const int* p, int k) { return p[k]; };\n"
                                         "  int* a = new int[4]();\n  int past = at(a, 4);\n  delete[] a;\n  ok = ok && past == 0;",
                                         "true"));
    auto r = run({"unittests@asan"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::size_t line = printed.find("failed unittests@asan googletest.run");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("ERROR: AddressSanitizer: heap-buffer-overflow", line), std::string::npos) << printed;
}

TEST_F(SanitizersTest, CXX011_S05_UndefinedBehaviorFailsTheTest) {
    if (auto why = useSanitizerGcc("undefined", "libubsan.so")) GTEST_SKIP() << *why;
    write("tests/tests.cpp", testsSource("volatile int big = INT_MAX;\n  int over = big + 1;\n  ok = ok && over != 0;", "true"));
    auto r = run({"unittests@ubsan"});
    ASSERT_NE(r.exit_code, 0) << printed;
    std::size_t line = printed.find("failed unittests@ubsan googletest.run");
    ASSERT_NE(line, std::string::npos) << printed;
    std::size_t report = printed.find("runtime error: signed integer overflow", line);
    ASSERT_NE(report, std::string::npos) << printed;
    // Its stack trace (print_stacktrace=1).
    EXPECT_NE(printed.find("#0 ", report), std::string::npos) << printed;
}

TEST_F(SanitizersTest, CXX011_S06_IncompatibleSanitizersAreAnError) {
    replace("jolt.build", "  cxx.sources = [\"src/lib.cpp\", \"src/parse.cpp\", \"src/util.c\"]\n  cxx.headers = [\"src/lib.h\"]\n",
            "  cxx.sources    = [\"src/lib.cpp\", \"src/parse.cpp\", \"src/util.c\"]\n  cxx.headers    = [\"src/lib.h\"]\n"
            "  cxx.sanitizers = [\"address\", \"thread\"]\n");
    auto r = evaluate({"lib"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* name : {"\"lib\"", "\"address\"", "\"thread\"", "\"gcc\""}) EXPECT_NE(e.find(name), std::string::npos) << name << e;
}

TEST_F(SanitizersTest, CXX011_S07_SanitizedAndUnsanitizedBuildsDontShareObjects) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    // Compiles only: lib is a static library, which no sanitizer runtime
    // links, so the configuration's gcc builds it either way.
    replace("jolt.workspace", "  toolchain = \"gcc-san\"\n  use preset.cxx.asan\n", "  toolchain = \"gcc\"\n  use preset.cxx.asan\n");
    auto first = run({"lib"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(ranOfKind(first, "cxx.compile"), 3u) << printed;
    auto again = run({"lib"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, "cxx.compile"), 0u) << printed;
    auto asan = run({"lib@asan"});
    ASSERT_EQ(asan.exit_code, 0) << errors(asan) << printed;
    EXPECT_EQ(ranOfKind(asan, "cxx.compile"), 3u) << printed;
}

TEST_F(SanitizersTest, CXX011_S08_MemorySanitizerNeedsClangOnLinux) {
    replace("jolt.workspace", "  toolchain = \"gcc\"\n}\n", "  toolchain = \"gcc\"\n  use preset.cxx.msan\n}\n");
    auto r = evaluate({"lib"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* name : {"\"lib\"", "\"memory\"", "\"gcc\""}) EXPECT_NE(e.find(name), std::string::npos) << name << e;
}

// MemorySanitizer with the clang on PATH, if it links its runtime (a clang
// for glibc; not with -static on musl).
TEST_F(SanitizersTest, CXX011_S09_AReadOfUninitializedMemoryFailsTheTestWithMemorySanitizer) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!OnPath("clang++") || !OnPath("clang")) GTEST_SKIP() << "memory: clang++ or clang isn't on PATH";
    {
        const std::string dir = Join(base, "msan-probe");
        WriteFile(Join(dir, "p.cpp"), "int main() { return 0; }\n");
        if (!jolt::ident::Output({"clang++", "-fsanitize=memory", Join(dir, "p.cpp"), "-o", Join(dir, "p")})) {
            GTEST_SKIP() << "memory: the clang on PATH can't link MemorySanitizer's runtime";
        }
    }
    write("tests/tests.cpp", testsSource("std::fflush(stdout);\n  int* u = new int;\n  int* volatile at = u;\n  if (*at == 42) std::puts(\"42\");\n  delete u;",
                                         "env(\"MSAN_OPTIONS\", \"halt_on_error=1\")"));
    auto r = run({"unittests@msan"});
    ASSERT_NE(r.exit_code, 0) << printed;
    for (const auto& [name, kind] : std::vector<std::pair<std::string, std::string>>{
             {"lib@msan", "cxx.compile"}, {"lib.tests@msan", "cxx.compile"}, {"lib.tests@msan", "cxx.link"}}) {
        auto cs = commands(r, name, kind);
        ASSERT_FALSE(cs.empty()) << name << kind;
        for (const auto& c : cs) EXPECT_TRUE(has(c, "-fsanitize=memory")) << name << c;
    }
    std::size_t line = printed.find("failed unittests@msan googletest.run");
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("MSAN_OPTIONS=halt_on_error=1", line), std::string::npos) << printed;
    EXPECT_NE(printed.find("MemorySanitizer: use-of-uninitialized-value", line), std::string::npos) << printed;
}

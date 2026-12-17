// End-to-end tests of programs built with a toolchain from a task that
// need the toolchain's shared libraries when a job runs them (DSL-034): a
// real SDK, the Nix shell's gcc 16, binutils, musl and googletest laid out
// in the toolchain task's tree, whose programs name a dynamic loader that
// no machine has and link libstdc++.so.6, libgcc_s.so.1 and the SDK's own
// libgreet.so, none of which the machine's loader finds.
#include "acceptance/gcc_sdk.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;
using namespace jolt::testing::gccsdk;

namespace {

// The configuration linux-amd64-sdk names the toolchain sdk, which the task
// gcc_sdk provides (DSL-016, DSL-023).
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-sdk
  rules          = "rules"
}

config linux-amd64-sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "sdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

// A rule whose job starts with a tool (DSL-008).
const char* greetingRules = R"(rule greeting {
  tool gen = task greet.gen
  job {
    outputs = ["greeting.txt"]
    run     = ["${gen}", "${out}/greeting.txt"]
  }
  export out { files = outputs(".txt") }
}
)";

class ToolchainRuntimeTest : public ::testing::Test {
protected:
    // One SDK and one local cache for the suite: the SDK's tree is about
    // 100 MB, laid out and stored once.
    static inline std::string base, ws, cache;
    static inline bool prepared = false;
    static inline std::string unavailable;  // why there is no SDK
    std::string printed;

    static void TearDownTestSuite() {
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
        base.clear();
        prepared = false;
    }

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!prepared) {
            prepared = true;
            unavailable.clear();
            prepare();
        }
        if (!unavailable.empty()) GTEST_SKIP() << unavailable;
        if (HasFatalFailure()) return;
        // The recipes as the Background has them.
        write("sdk/jolt.build", sdkBuild());
        write("app/jolt.build", appBuild("greet", ""));
        write("app/tests.cpp", testsSource("greet"));
    }

    static void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    static void prepare() {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "toolchain-runtime-" + std::to_string(gopp::os::Getpid()));
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        LayOut(Join(ws, "sdk/files"), Join(base, "vendor"), cache, unavailable);
        if (!unavailable.empty() || ::testing::Test::HasFatalFailure()) return;
        WriteFile(Join(ws, "jolt.workspace"), workspaceText);
        WriteFile(Join(ws, "rules/toolchains.rules"), "toolchain sdk : gcc { task = gcc_sdk }\n");
        WriteFile(Join(ws, "rules/greeting.rules"), greetingRules);
        WriteFile(Join(ws, "rules/hosts.rules"), "host sh\n");
    }

    SessionResult run(std::vector<std::string> requests, int verbosity = 0) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t count(const std::string& s, const std::string& what) {
        std::size_t n = 0;
        for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + 1)) ++n;
        return n;
    }
    std::string report(const std::string& program) const { return ReadFile(Join(ws, ".jolt/out/linux-amd64-sdk/unittests/report", program + ".xml")); }
};

}  // namespace

// The program's libstdc++.so.6 and libgcc_s.so.1 are in <triple>/lib of the
// toolchain artifact and its libgreet.so in the sysroot's usr/lib, which
// the driver reports; no directory of the machine holds them.
TEST_F(ToolchainRuntimeTest, DSL034_S01_AUnitTestFindsASharedLibraryInTheToolchainsSysroot) {
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report("greet.tests");
    EXPECT_NE(xml.find("name=\"CallsTheSdksLibrary\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("tests=\"4\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("failures=\"0\""), std::string::npos) << xml;
}

TEST_F(ToolchainRuntimeTest, DSL034_S02_AUnitTestFindsASharedLibraryInADirectoryThatRuntimeLibpathsNames) {
    write("sdk/jolt.build", sdkBuild("tree/opt/hello/lib"));
    write("app/jolt.build", appBuild("hello", ""));
    write("app/tests.cpp", testsSource("hello"));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report("hello.tests");
    EXPECT_NE(xml.find("name=\"CallsTheSdksLibrary\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("failures=\"0\""), std::string::npos) << xml;
}

TEST_F(ToolchainRuntimeTest, DSL034_S03_AToolBuiltWithTheToolchainFindsTheToolchainsSharedLibrary) {
    write("app/jolt.build", "task greet.gen {\n  use rule.cxx.executable\n  cxx.sources = [\"gen.cpp\"]\n  cxx.libs    = [\"greet\", \"gcc_s\"]\n}\n\n"
                            "task greeting {\n  use rule.greeting\n}\n");
    write("app/gen.cpp", "#include <cstdio>\n#include <string>\nextern \"C\" {\n#include \"greet.h\"\n}\n"
                         "int main(int argc, char** argv) {\n  if (argc < 2) return 2;\n  std::string text = std::string(greet()) + \"\\n\";\n"
                         "  std::FILE* f = std::fopen(argv[1], \"w\");\n  if (!f) return 1;\n  std::fputs(text.c_str(), f);\n  return std::fclose(f);\n}\n");
    auto r = run({"greeting"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string text;
    for (const auto& rel : WalkTree(Join(ws, ".jolt/out/linux-amd64-sdk/greeting"))) {
        if (rel.ends_with("greeting.txt")) text = ReadFile(Join(ws, ".jolt/out/linux-amd64-sdk/greeting", rel));
    }
    EXPECT_EQ(text, "greet from the sdk\n") << printed;
}

TEST_F(ToolchainRuntimeTest, DSL034_S04_TheBinArtifactHoldsNoCopyOfTheToolchainsLibraries) {
    auto r = run({"greet.tests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadDirNames(Join(ws, ".jolt/out/linux-amd64-sdk/greet.tests/bin")), std::vector<std::string>{"greet.tests"});
}

// Its tests see the loader as /proc/self/exe and the program as argv[0].
TEST_F(ToolchainRuntimeTest, DSL034_S05_TheProgramStartsWithTheToolchainsOwnLoader) {
    ASSERT_FALSE(Exists("/lib/ld-sdk.so.1"));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report("greet.tests");
    for (const char* test : {"IsStartedByTheSdksLoader", "SeesItsOwnPathAsItsFirstArgument"}) {
        EXPECT_NE(xml.find(std::string("name=\"") + test + "\""), std::string::npos) << xml;
    }
    EXPECT_NE(xml.find("failures=\"0\""), std::string::npos) << xml;
}

TEST_F(ToolchainRuntimeTest, DSL034_S06_AnotherProgramOfTheJobDoesntGetTheToolchainsLibraries) {
    if (!OnPath("sh")) GTEST_SKIP() << "no sh on PATH, which the test program runs";
    write("app/jolt.build", appBuild("greet", "use host.sh"));
    write("app/tests.cpp", testsSource("greet", runsSh));
    auto r = run({"unittests"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string xml = report("greet.tests");
    EXPECT_NE(xml.find("name=\"RunsAHostProgram\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("name=\"HasTheLdLibraryPathTheSdkExports\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("tests=\"5\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("failures=\"0\""), std::string::npos) << xml;
}

TEST_F(ToolchainRuntimeTest, DSL034_S07_ARuntimeLibpathsEntryThatIsntADirectoryOfTheToolchainArtifactFailsTheJob) {
    write("sdk/jolt.build", sdkBuild("tree/no/such/lib"));
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"googletest.run", "runtime_libpaths", "gcc_sdk", "\"tree/no/such/lib\"", "isn't a directory in its toolchain artifact"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(printed.find("[ RUN      ]"), std::string::npos) << printed;
}

// Rule 9: libhello.so is linked, but in no run-time library directory of
// the toolchain.
TEST_F(ToolchainRuntimeTest, DSL034_ALibraryTheToolchainsDirectoriesDontHoldFailsTheProgramAsItsLoaderReports) {
    write("app/jolt.build", appBuild("hello", ""));
    write("app/tests.cpp", testsSource("hello"));
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE((errors(r) + printed).find("libhello.so"), std::string::npos) << errors(r) << printed;
    EXPECT_NE(errors(r).find("hello.tests"), std::string::npos) << errors(r);
}

// Rule 8: only gcc and clang name runtime_libpaths.
TEST_F(ToolchainRuntimeTest, DSL034_RuntimeLibpathsThatNoJobOutputsIsAnEvaluationError) {
    write("sdk/jolt.build", sdkBuild("elsewhere/lib"));
    auto r = run({"unittests"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"gcc_sdk", "runtime_libpaths = \"elsewhere/lib\"", "which none of its jobs outputs"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

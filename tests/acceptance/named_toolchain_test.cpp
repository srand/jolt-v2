// End-to-end tests of toolchains defined in the rules directory and named
// by configurations (DSL-023), built with the machine's gcc.
#include "engine/session.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class NamedToolchainTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;
    std::string version;  // the machine's gcc's, as it reports it
    std::string major;    // and up to its first dot

    void SetUp() override {
        auto v = jolt::ident::Output({"g++", "-dumpfullversion"});
        if (!v) GTEST_SKIP() << "no g++ on PATH";
        version = *v;
        while (!version.empty() && (version.back() == '\n' || version.back() == '\r')) version.pop_back();
        major = version.substr(0, version.find('.'));
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "named-toolchain-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\nint main() { std::printf(\"hello\\n\"); }\n");
    }
    void TearDown() override {
        if (!ws.empty()) RemoveAll(Dir(ws));
    }

    // A workspace whose configuration linux-amd64 names toolchain, as
    // written, and whose rules define the given toolchains.
    void workspace(const std::string& toolchain, const std::string& definitions) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n");
        write("rules/toolchains.rules", definitions);
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string program() { return jolt::ident::Output({Join(ws, ".jolt/out/linux-amd64/app/bin/app")}).value_or(""); }

    // SANDBOX-001 rule 3, S18: a job of the machine's toolchain, cxx and cc
    // in /usr/bin, reads of a system library directory only its
    // toolchain's runtime files: an <iostream> program builds and runs, a
    // link with -lz of /usr/lib/x86_64-linux-gnu fails, and one that
    // requires zlib as a system library (DSL-018 rule 7) succeeds.
    void machineToolchainLinksNoUndeclaredSystemLibrary(const std::string& kind, const std::string& cxx, const std::string& cc) {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!IsRegular(cxx) || !IsRegular(cc)) GTEST_SKIP() << "there is no " << cxx;
        const std::string multiarch = "/usr/lib/x86_64-linux-gnu";
        if (!IsRegular(multiarch + "/libz.so") && !IsRegular(multiarch + "/libz.a")) GTEST_SKIP() << "there is no libz in " << multiarch;
        workspace("\"machine\"", "toolchain machine : " + kind + " {\n  cxx = \"" + cxx + "\"\n  cc  = \"" + cc + "\"\n}\n");
        write("rules/system.rules", "syslib zlib { libs = [\"z\"] }\n");
        write("app/main.cpp", "#include <iostream>\nint main() { std::cout << \"hello\\n\"; }\n");
        // With the machine's linker, /usr/bin/ld, which the driver runs
        // from PATH: not a Nix shell's ld, a script whose interpreter is no
        // part of a machine toolchain.
        const std::string path(gopp::os::Getenv("PATH").view());
        gopp::os::Setenv("PATH", "/usr/bin:/bin:" + path);
        auto r = run({"app@linux-amd64"});
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
        // -lz, which the link would find in /usr/lib/x86_64-linux-gnu
        // outside the sandbox.
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"z\"]\n}\n");
        r = run({"app@linux-amd64"});
        EXPECT_NE(r.exit_code, 0) << printed;
        // GNU ld's "cannot find -lz", lld's "unable to find library -lz".
        const std::string said = errors(r) + printed;
        EXPECT_TRUE(said.find("cannot find -lz") != std::string::npos || said.find("unable to find library -lz") != std::string::npos) << said;
        // The same library as a system library it links.
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.zlib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        r = run({"app@linux-amd64"});
        gopp::os::Setenv("PATH", path);
        EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
        EXPECT_EQ(program(), "hello\n");
    }
};

}  // namespace

TEST_F(NamedToolchainTest, DSL023_S01_AConfigurationNamesADefinedToolchain) {
    // The machine's gcc, by the major version it is a prefix of, and its
    // go, by major.minor, which the configuration names beside it
    // (DSL-005); the build has no Go jobs (GO-001).
    auto goVersion = jolt::ident::Output({"go", "env", "GOVERSION"});  // go1.26.8
    if (!goVersion || !goVersion->starts_with("go")) GTEST_SKIP() << "no go on PATH";
    std::string go = goVersion->substr(2);
    go = go.substr(0, go.find('.', go.find('.') + 1));  // 1.26
    while (!go.empty() && (go.back() == '\n' || go.back() == '\r')) go.pop_back();
    workspace("[\"gcc" + major + "\", \"golang\"]",
              "toolchain gcc" + major + " : gcc { version = \"" + major + "\" }\ntoolchain golang : go { version = \"" + go + "\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_TheWholeVersionMatchesToo) {
    workspace("\"exact\"", "toolchain exact : gcc { version = \"" + version + "\" }\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S02_AToolchainWhoseVersionIsntFoundIsAnError) {
    // 99 is no prefix of the machine's version that ends before a dot, and
    // there is no g++-99.
    workspace("\"gcc99\"", "toolchain gcc99 : gcc { version = \"99\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);  // before the build starts
    std::string e = errors(r);
    EXPECT_NE(e.find("\"gcc99\""), std::string::npos) << e;
    EXPECT_NE(e.find("version 99"), std::string::npos) << e;
    EXPECT_NE(e.find("version " + version), std::string::npos) << e;
    EXPECT_TRUE(r.jobs.empty() || std::none_of(r.jobs.begin(), r.jobs.end(), [](const JobInfo& j) { return j.kind == "cxx.compile"; })) << printed;
}

TEST_F(NamedToolchainTest, DSL023_AVersionThatIsAPrefixNotEndingBeforeADotDoesntMatch) {
    // The machine's major version without its last digit: "1" for 16.1.0.
    if (major.size() < 2) GTEST_SKIP() << "the major version " << major << " has one digit";
    std::string shorter = major.substr(0, major.size() - 1);
    workspace("\"short\"", "toolchain short : gcc { version = \"" + shorter + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"short\""), std::string::npos) << errors(r);
}

TEST_F(NamedToolchainTest, DSL023_TheDefinitionsDriverReplacesThePathLookup) {
    workspace("\"missing\"", "toolchain missing : gcc { cxx = \"/nonexistent/bin/g++\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("/nonexistent/bin/g++"), std::string::npos) << errors(r) << printed;

    // The machine's own g++, by its path.
    std::string path(gopp::os::Getenv("PATH").view());
    auto gxx = jolt::ident::FindOnPath("g++", path);
    ASSERT_TRUE(gxx);
    workspace("\"mine\"", "toolchain mine : gcc { cxx = \"" + *gxx + "\" }\n");
    r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, DSL023_S04_AnInheritedVersionIsCheckedWithTheBasesDriver) {
    // gccx inherits the version 99 of its base, which its own driver, the
    // machine's g++, doesn't have.
    std::string path(gopp::os::Getenv("PATH").view());
    auto gxx = jolt::ident::FindOnPath("g++", path);
    ASSERT_TRUE(gxx);
    workspace("\"gccx\"", "toolchain gcc99 : gcc { version = \"99\" }\ntoolchain gccx : gcc99 { cxx = \"" + *gxx + "\" }\n");
    auto r = run({"app@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("\"gccx\" of version 99"), std::string::npos) << errors(r);
}

// SANDBOX-001 rule 3: a job's toolchain includes the default library
// directories the compiler reports (-print-search-dirs), which a compile
// reads as clang does to select its GCC installation: a fake clang whose
// compiles and links fail unless they find its crtbegin.o and a file of a
// directory it names through a link and "..".
TEST_F(NamedToolchainTest, SANDBOX001_AJobReadsTheLibraryDirectoriesItsCompilerReports) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    const std::string bin = FakeClangToolchain(Join(Dir(ws), "fakeclang"));
    workspace("\"fake\"", "toolchain fake : clang {\n  cxx = \"" + bin + "/fake-clang++\"\n  cc  = \"" + bin + "/fake-clang\"\n}\n");
    auto r = run({"app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64/app/bin/app")), "fake output\n");
}

// The machine's clang selects its GCC installation in the sandbox, and so
// finds libstdc++'s headers and library (SANDBOX-001 rule 3).
TEST_F(NamedToolchainTest, SANDBOX001_TheMachinesClangFindsItsGccInstallation) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!IsRegular("/usr/bin/clang++") || !IsRegular("/usr/bin/clang")) GTEST_SKIP() << "there is no /usr/bin/clang++";
    workspace("\"machineclang\"", "toolchain machineclang : clang {\n  cxx = \"/usr/bin/clang++\"\n  cc  = \"/usr/bin/clang\"\n}\n");
    write("app/main.cpp", "#include <iostream>\nint main() { std::cout << \"hello\\n\"; }\n");
    // With the machine's linker, /usr/bin/ld, which clang runs from PATH:
    // not a Nix shell's ld, a script whose interpreter is no part of a
    // machine toolchain.
    const std::string path(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", "/usr/bin:/bin:" + path);
    auto r = run({"app@linux-amd64"});
    gopp::os::Setenv("PATH", path);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "hello\n");
}

TEST_F(NamedToolchainTest, SANDBOX001_S18_AJobOfTheMachinesClangCantLinkAnUndeclaredSystemLibrary) {
    machineToolchainLinksNoUndeclaredSystemLibrary("clang", "/usr/bin/clang++", "/usr/bin/clang");
}

TEST_F(NamedToolchainTest, SANDBOX001_S18_AJobOfTheMachinesGccCantLinkAnUndeclaredSystemLibrary) {
    machineToolchainLinksNoUndeclaredSystemLibrary("gcc", "/usr/bin/g++", "/usr/bin/gcc");
}

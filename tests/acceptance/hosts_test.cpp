// End-to-end tests of host program definitions whose dirs are relative to
// the program (DSL-015).
#include "engine/session.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class HostDirsTest : public WorkspaceTest {
protected:
    std::string savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        makeWorkspace("hosts-");
        // pkg/bin/jtprog, the test program, beside pkg/share/data-1; on PATH
        // through the link links/jtprog.
        MkdirAll(Join(base, "pkg/bin"));
        const std::string program = Join(base, std::string("pkg/bin/jtprog") + jolt::testing::ExeSuffix);
#if defined(__APPLE__)
        // macOS' sandbox may know a file by another of its hard links.
        CopyFile(jolt::testing::HelperProgram(), program);
#else
        if (gopp::os::Link(jolt::testing::HelperProgram(), program)) CopyFile(jolt::testing::HelperProgram(), program);
#endif
        MkdirAll(Join(base, "pkg/share/data-1"));
        WriteFile(Join(base, "pkg/share/data-1/marker.txt"), "found\n");
        MkdirAll(Join(base, "links"));
        Symlink(Join(base, std::string("pkg/bin/jtprog") + jolt::testing::ExeSuffix), Join(base, std::string("links/jtprog") + jolt::testing::ExeSuffix));
        savedPath = gopp::os::Getenv("PATH").view();
        gopp::os::Setenv("PATH", Join(base, "links") + jolt::testing::PathSep + savedPath);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) RemoveAll(base);
    }
    // A task whose job copies a file with the program.
    void copyTask(const std::string& dirs, const std::string& from) {
        write("build/rules/hosts.rules", "host jtprog {\n  dirs = [" + dirs + "]\n}\n\nrule copy {\n  use host.jtprog\n  job {\n    outputs = [\"copy.txt\"]\n"
                                         "    run     = [\"${host.jtprog}\", \"__jolt-test\", \"copy\", \"" + from + "\", \"${out}/copy.txt\"]\n  }\n"
                                         "  export copy {\n    files = outputs(\".txt\")\n  }\n}\n");
        write("t/jolt.build", "task t {\n  use rule.copy\n}\n");
    }
    SessionResult run() {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = {"t"};
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
};

}  // namespace

TEST_F(HostDirsTest, DSL015_S08_ADirectoryRelativeToTheExecutableIsFoundBesideIt) {
    copyTask("\"../share/data-*\"", Join(base, "pkg/share/data-1/marker.txt"));
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/copy.txt")), "found\n");
}

TEST_F(HostDirsTest, CMAKE001_S32_HomebrewsCMakeIsFoundWithItsDataDirectory) {
    // Beside pkg/bin/cmake, share/cmake and no share/cmake-<version>.
    const std::string exe = jolt::testing::ExeSuffix;
    CopyFile(jolt::testing::HelperProgram(), Join(base, "pkg/bin/cmake" + exe));
    Symlink(Join(base, "pkg/bin/cmake" + exe), Join(base, "links/cmake" + exe));
    MkdirAll(Join(base, "pkg/share/cmake"));
    WriteFile(Join(base, "pkg/share/cmake/marker.txt"), "homebrew\n");
    write("build/rules/hosts.rules", "rule copy {\n  use host.cmake\n  job {\n    outputs = [\"copy.txt\"]\n    run     = [\"${host.cmake}\", \"__jolt-test\", \"copy\", \"" +
                                         Join(base, "pkg/share/cmake/marker.txt") + "\", \"${out}/copy.txt\"]\n  }\n  export copy {\n    files = outputs(\".txt\")\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.copy\n}\n");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/copy.txt")), "homebrew\n");
    // Where a share/cmake-<version> is, that alone.
    MkdirAll(Join(base, "pkg/share/cmake-4.1"));
    WriteFile(Join(base, "pkg/share/cmake/marker.txt"), "changed\n");
    write("build/rules/hosts.rules", ReadFile(Join(ws, "build/rules/hosts.rules")) + "\n");
    WriteFile(Join(base, "pkg/share/cmake-4.1/marker.txt"), "versioned\n");
    cache = Join(base, "cache-2");
    EXPECT_EQ(run().exit_code, 1) << printed;
}

TEST_F(HostDirsTest, DSL015_WithoutTheDirectoryTheJobCantReadIt) {
    copyTask("", Join(base, "pkg/share/data-1/marker.txt"));
    auto r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
}

TEST_F(HostDirsTest, DSL015_APatternThatMatchesNoDirectoryFailsTheJob) {
    copyTask("\"../share/nothing-*\"", Join(base, "pkg/share/data-1/marker.txt"));
    auto r = run();
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no directory matches"), std::string::npos) << errors(r);
}

TEST_F(HostDirsTest, DSL015_AnEntryThatIsntAbsoluteOrBesideTheProgramIsAnError) {
    copyTask("\"share/data-1\"", "x");
    auto r = run();
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/hosts.rules:2:"), std::string::npos) << errors(r);
}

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

// Host programs at a fixed path (DSL-046).

namespace {

class HostPathTest : public HostDirsTest {
protected:
    // The program tool, which is the test program, at base/fixed/<name>;
    // PATH doesn't lead to it.
    std::string fixed(const std::string& name = "tool") {
        MkdirAll(Join(base, "fixed"));
        const std::string at = Join(base, "fixed/" + name + jolt::testing::ExeSuffix);
        CopyFile(jolt::testing::HelperProgram(), at);
        return at;
    }
    // A task whose job copies in.txt with the program at path.
    void toolTask(const std::string& path) {
        write("t/in.txt", "in\n");
        write("build/rules/hosts.rules", "host tool {\n  path = \"" + path + "\"\n}\n\nrule copy {\n  param from: path\n  use host.tool\n  job {\n    inputs  = [from]\n"
                                         "    outputs = [\"copy.txt\"]\n    run     = [\"${host.tool}\", \"__jolt-test\", \"copy\", from, \"${out}/copy.txt\"]\n"
                                         "  }\n\n  export copy { files = outputs(\".txt\") }\n}\n");
        write("t/jolt.build", "task t {\n  use rule.copy { from = \"in.txt\" }\n}\n");
    }
    std::string copied() { return ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/copy.txt")); }
    // A task whose job is run, with the host programs of the rules file.
    void jobTask(const std::string& hosts, const std::string& uses, const std::string& run) {
        write("build/rules/hosts.rules", hosts + "\nrule j {\n" + uses + "  job {\n    outputs = [\"o.txt\"]\n    run     = " + run +
                                             "\n  }\n\n  export copy { files = outputs(\".txt\") }\n}\n");
        write("t/jolt.build", "task t {\n  use rule.j\n}\n");
    }
    bool ran() const { return printed.find("succeeded t@linux-amd64-gcc") != std::string::npos; }
};

}  // namespace

TEST_F(HostPathTest, DSL046_AProgramOutsidePathIsRunAtItsPath) {
    toolTask(fixed());
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(copied(), "in\n");
}

TEST_F(HostPathTest, DSL046_APathThroughALinkedDirectory) {
    fixed();
    Symlink(Join(base, "fixed"), Join(base, "linked"));
    toolTask(Join(base, "linked/tool") + jolt::testing::ExeSuffix);
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(copied(), "in\n");
}

TEST_F(HostPathTest, DSL046_S03_AnotherProgramAtThePathRunsTheJobAgain) {
    const std::string at = fixed();
    toolTask(at);
    ASSERT_EQ(run().exit_code, 0) << printed;
    EXPECT_TRUE(ran()) << printed;
    ASSERT_EQ(run().exit_code, 0) << printed;
    EXPECT_FALSE(ran()) << printed;
    Chmod(at, 0755);  // the copy of a build's program is read-only
    ASSERT_TRUE(WriteFile(at, ReadFile(at) + "\n"));
    ASSERT_EQ(run().exit_code, 0) << printed;
    EXPECT_TRUE(ran()) << printed;
}

TEST_F(HostPathTest, DSL046_TheFingerprintCoversThePath) {
    toolTask(fixed());
    ASSERT_EQ(run().exit_code, 0) << printed;
    // The same program and name, elsewhere.
    toolTask(fixed("other"));
    ASSERT_EQ(run().exit_code, 0) << printed;
    EXPECT_TRUE(ran()) << printed;
}

TEST_F(HostPathTest, DSL046_S04_AMachineWithoutTheProgram) {
#if defined(_WIN32)
    const std::string none = "C:/none/tool";
#else
    const std::string none = "/opt/none/tool";
#endif
    toolTask(none);
    auto r = run();
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the host program \"tool\" isn't at its path " + none + " on "), std::string::npos) << errors(r);
}

TEST_F(HostPathTest, DSL046_S05_APathThatIsntAbsoluteIsAnError) {
    for (const std::string path : {"bin/tool", "", "/opt/../tool", "/opt/./tool", "./tool"}) {
        toolTask(path);
        auto r = run();
        EXPECT_NE(r.exit_code, 0) << path;
        EXPECT_NE(errors(r).find("build/rules/hosts.rules:2:"), std::string::npos) << path << ": " << errors(r);
        EXPECT_NE(errors(r).find("the path \"" + path + "\" of host.tool"), std::string::npos) << errors(r);
    }
}

TEST_F(HostPathTest, DSL046_ASwitchChoosesThePath) {
    const std::string at = fixed();
    toolTask(at);
    std::string rules = ReadFile(Join(ws, "build/rules/hosts.rules"));
    const std::string line = "  path = \"" + at + "\"\n";
    rules.replace(rules.find(line), line.size(),
                  "  switch config.os {\n    case \"linux\" { path = \"" + at + "\" }\n    case \"macos\" { path = \"" + at + "\" }\n    case \"windows\" { path = \"/none\" }\n  }\n");
    write("build/rules/hosts.rules", rules);
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(copied(), "in\n");
}

#if !defined(_WIN32)
TEST_F(HostPathTest, DSL046_S01_AMakefileWhoseCommandsNeedAShell) {
    write("t/Makefile", "all:\n\tfor f in a b; do echo $$f; done > $(OUT)\n");
    write("build/rules/hosts.rules", "host sh { path = \"/bin/sh\" }\n\nrule j {\n  param makefile: path\n  use host.sh\n  use host.make\n  job {\n    inputs  = [makefile]\n"
                                     "    outputs = [\"o.txt\"]\n    run     = [\"${host.make}\", \"-f\", makefile, \"OUT=${out}/o.txt\"]\n  }\n\n"
                                     "  export copy { files = outputs(\".txt\") }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.j { makefile = \"Makefile\" }\n}\n");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/o.txt")), "a\nb\n");
}

TEST_F(HostPathTest, DSL046_S02_NothingElseOfTheDirectoryIsVisible) {
    const std::string at = fixed();
    const std::string neighbour = fixed("neighbour");
    const std::string hosts = "host sh { path = \"/bin/sh\" }\n\nhost tool { path = \"" + at + "\" }\n";
    const std::string uses = "  use host.sh\n  use host.tool\n";
    auto look = [&](const std::string& file) { return "[\"${host.sh}\", \"-c\", \"test -e " + file + " && echo there > $1\", \"sh\", \"${out}/o.txt\"]"; };
    jobTask(hosts, uses, look(at));
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    jobTask(hosts, uses, look(neighbour));
    r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
}

TEST_F(HostPathTest, DSL046_S06_PerlStartsTheShellForAPipe) {
    write("t/pipe.pl", "open(my $in, '-|', 'echo b a | tr b c | cat') or die \"no pipe: $!\"; my $l = <$in>;\n"
                       "open(my $out, '>', $ARGV[0]) or die; print $out $l; close($out) or die;\n");
    write("build/rules/hosts.rules", "host sh { path = \"/bin/sh\" }\n\nhost tr\n\nhost cat\n\nrule j {\n  param script: path\n  use host.sh\n  use host.tr\n  use host.cat\n  job {\n"
                                     "    inputs  = [script]\n    outputs = [\"o.txt\"]\n    run     = [\"${toolchain.perl}\", script, \"${out}/o.txt\"]\n  }\n\n"
                                     "  export copy { files = outputs(\".txt\") }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.j { script = \"pipe.pl\" }\n}\n");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/o.txt")), "c a\n");
}
#endif

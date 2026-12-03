// End-to-end tests of host program definitions whose dirs are relative to
// the program (DSL-015).
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class HostDirsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "hosts-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        // pkg/bin/jtprog, the test program, beside pkg/share/data-1; on PATH
        // through the link links/jtprog.
        MkdirAll(Join(base, "pkg/bin"));
        if (gopp::os::Link(jolt::testing::HelperProgram(), Join(base, "pkg/bin/jtprog"))) CopyFile(jolt::testing::HelperProgram(), Join(base, "pkg/bin/jtprog"));
        MkdirAll(Join(base, "pkg/share/data-1"));
        WriteFile(Join(base, "pkg/share/data-1/marker.txt"), "found\n");
        MkdirAll(Join(base, "links"));
        Symlink(Join(base, "pkg/bin/jtprog"), Join(base, "links/jtprog"));
        savedPath = gopp::os::Getenv("PATH").view();
        gopp::os::Setenv("PATH", Join(base, "links") + ":" + savedPath);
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
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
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
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

}  // namespace

TEST_F(HostDirsTest, DSL015_S08_ADirectoryRelativeToTheExecutableIsFoundBesideIt) {
    copyTask("\"../share/data-*\"", Join(base, "pkg/share/data-1/marker.txt"));
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/copy/copy.txt")), "found\n");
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

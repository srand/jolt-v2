// End-to-end tests of host program definitions whose dirs are relative to
// the program (DSL-015).
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class HostDirsTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("hosts-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        // pkg/bin/jtprog, the test program, beside pkg/share/data-1; on PATH
        // through the link links/jtprog.
        fs::create_directories(base / "pkg/bin");
        std::error_code ec;
        fs::create_hard_link(jolt::testing::HelperProgram(), base / "pkg/bin/jtprog", ec);
        if (ec) fs::copy_file(jolt::testing::HelperProgram(), base / "pkg/bin/jtprog");
        fs::create_directories(base / "pkg/share/data-1");
        std::ofstream(base / "pkg/share/data-1/marker.txt") << "found\n";
        fs::create_directories(base / "links");
        fs::create_symlink(base / "pkg/bin/jtprog", base / "links/jtprog");
        const char* path = std::getenv("PATH");
        savedPath = path ? path : "";
        ::setenv("PATH", ((base / "links").string() + ":" + savedPath).c_str(), 1);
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
        if (!savedPath.empty()) ::setenv("PATH", savedPath.c_str(), 1);
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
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
    copyTask("\"../share/data-*\"", (base / "pkg/share/data-1/marker.txt").string());
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::ifstream f(ws / ".jolt/out/linux-amd64-gcc/t/copy/copy.txt");
    std::stringstream ss;
    ss << f.rdbuf();
    EXPECT_EQ(ss.str(), "found\n");
}

TEST_F(HostDirsTest, DSL015_WithoutTheDirectoryTheJobCantReadIt) {
    copyTask("", (base / "pkg/share/data-1/marker.txt").string());
    auto r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
}

TEST_F(HostDirsTest, DSL015_APatternThatMatchesNoDirectoryFailsTheJob) {
    copyTask("\"../share/nothing-*\"", (base / "pkg/share/data-1/marker.txt").string());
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

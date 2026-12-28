// End-to-end test of DSL-002 rule 10: paths are /-separated on every OS.
// The paths Jolt writes into a job's command, ${out}'s directory and a
// workspace path among them, hold no '\', on Windows too, where they start
// with the drive (C:/...).
#include "engine/session.hpp"
#include "sandbox/sandbox.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class SlashPathsTest : public WorkspaceTest {
protected:
    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        HelperOnPath();
        makeWorkspace("slash-");
        WriteFile(Join(ws, "jolt.workspace"), R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        WriteFile(Join(ws, "rules/hosts.rules"), "host jolttest\n");
    }
};

}  // namespace

TEST_F(SlashPathsTest, DSL002_S12_ThePathsInAJobsCommandAreSlashSeparated) {
    // The Scenario's task gen, whose jobs run the test program with
    // ${out}/a.txt and with src = "data/in.txt"; the program writes the
    // argument it got into a file of ${out}, as a printargs would print it.
    WriteFile(Join(ws, "rules/gen.rules"), R"(rule gen {
  param src: path
  use host.jolttest
  job {
    outputs = ["first.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/first.txt", "${out}/a.txt"]
  }
  job {
    inputs  = [src]
    outputs = ["second.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/second.txt", src]
  }
  export args { files = outputs(".txt") }
}
)");
    WriteFile(Join(ws, "gen/data/in.txt"), "in\n");
    WriteFile(Join(ws, "gen/jolt.build"), "task gen {\n  use rule.gen { src = \"data/in.txt\" }\n}\n");
    SessionOptions o;
    o.stage_after = std::chrono::hours(1);
    o.cwd = ws;
    o.requests = {"gen"};
    o.cache_dir = cache;
    o.print = [this](const std::string& s) { printed += s; };
    auto r = RunSession(o);
    std::string errs;
    for (const auto& e : r.errors) errs += e + "\n";
    ASSERT_EQ(r.exit_code, 0) << errs << printed;
    const std::string out = Join(ws, ".jolt/out/linux-amd64-gcc/gen/args");
    std::string first = ReadFile(Join(out, "first.txt")), second = ReadFile(Join(out, "second.txt"));
    ASSERT_TRUE(first.ends_with("\n") && second.ends_with("\n")) << first << second;
    first.pop_back();
    second.pop_back();
#if defined(_WIN32)
    EXPECT_TRUE(first.size() > 3 && first[1] == ':' && first[2] == '/') << first;
#else
    EXPECT_TRUE(first.starts_with("/")) << first;
#endif
    EXPECT_TRUE(first.ends_with("/a.txt")) << first;
    EXPECT_EQ(second, Join(ws, "gen/data/in.txt"));
    EXPECT_EQ(first.find('\\'), std::string::npos) << first;
    EXPECT_EQ(second.find('\\'), std::string::npos) << second;
}

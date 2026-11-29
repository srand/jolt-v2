// End-to-end tests of jobs that really run: fingerprint, local cache lookup,
// sandboxed execution and .jolt/out (IDENT-001, CACHE-001, ENGINE-004,
// ENGINE-005, ENGINE-006, SANDBOX-001).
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

const char* rules = R"(host sh

rule text.shout {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "while read l; do echo \"$l!\"; done < \"$0\" > ${out}/out.txt", src]
  }
  provides texts += outputs(".txt")
  export out { files = outputs(".txt") }
}

rule text.count {
  param texts: list<path>
  use host.sh
  job {
    inputs  = texts
    outputs = ["count.txt"]
    run     = ["${host.sh}", "-c", "n=0; while read l; do n=$((n+1)); done < \"$0\"; echo $n > ${out}/count.txt"] + texts
  }
  export out { files = outputs(".txt") }
}

rule fail {
  use host.sh
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "echo broken >&2; exit 3"]
  }
  export out { files = outputs("") }
}

rule forgetful {
  use host.sh
  job {
    outputs = ["promised.txt"]
    run     = ["${host.sh}", "-c", "true"]
  }
  export out { files = outputs("") }
}

rule undeclared {
  use host.sh
  job {
    outputs = ["x"]
    run     = ["cat", "/etc/hostname"]
  }
  export out { files = outputs("") }
}
)";

class ExecuteTest : public ::testing::Test {
protected:
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("execute-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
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
        write("build/rules/test.rules", rules);
        write("gen/in.txt", "a\nb\n");
        write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n}\n");
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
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

TEST_F(ExecuteTest, ENGINE005_JobRunsInTheSandboxAndItsResultLandsInJoltOut) {
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded gen@linux-amd64-gcc job out.txt ("), std::string::npos) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/gen/out/out.txt"), "a!\nb!\n");
}

TEST_F(ExecuteTest, ENGINE004_S02_FullyCachedBuildExecutesNoCommand) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "") << "a cache hit prints nothing (ENGINE-006)";
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/gen/out/out.txt"), "a!\nb!\n");
}

TEST_F(ExecuteTest, ChangedInputRunsTheJobAgain) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    write("gen/in.txt", "c\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("succeeded"), std::string::npos);
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/gen/out/out.txt"), "c!\n");
}

TEST_F(ExecuteTest, GeneratedFilesFeedTheNextRulesJob) {
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/gen/out/count.txt"), "2\n");
}

TEST_F(ExecuteTest, ENGINE003_FailingCommandFailsTheBuildAndShowsItsOutput) {
    write("bad/jolt.build", "task bad {\n  use rule.fail\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(printed.find("failed bad@linux-amd64-gcc job x ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("broken"), std::string::npos) << printed;
    EXPECT_NE(errors(r).find("exited with code 3"), std::string::npos) << errors(r);
}

TEST_F(ExecuteTest, SANDBOX001_S11_MissingDeclaredOutputFailsTheJob) {
    write("bad/jolt.build", "task bad {\n  use rule.forgetful\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"promised.txt\" is missing"), std::string::npos) << errors(r);
}

TEST_F(ExecuteTest, SANDBOX001_UndeclaredProgramIsntThere) {
    write("bad/jolt.build", "task bad {\n  use rule.undeclared\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("cat"), std::string::npos) << errors(r);
}

TEST_F(ExecuteTest, ENGINE004_JoltOutHoldsOnlyTheLatestBuildsRequests) {
    write("other/jolt.build", "task other {\n  use rule.text.shout { src = \"../gen/in.txt\" }\n}\n");
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    ASSERT_EQ(run({"other"}).exit_code, 0) << printed;
    EXPECT_FALSE(fs::exists(ws / ".jolt/out/linux-amd64-gcc/gen"));
    EXPECT_TRUE(fs::exists(ws / ".jolt/out/linux-amd64-gcc/other/out/out.txt"));
}

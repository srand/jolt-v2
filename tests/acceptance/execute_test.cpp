// End-to-end tests of jobs that really run: fingerprint, local cache lookup,
// sandboxed execution and .jolt/out (IDENT-001, CACHE-001, ENGINE-004,
// ENGINE-005, ENGINE-006, SANDBOX-001).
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

rule peek {
  use host.sh
  job {
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "read l < secret.txt 2>/dev/null; echo ok > ${out}/out.txt; exit 0"]
  }
  export out { files = outputs(".txt") }
}

rule scribble {
  use host.sh
  job {
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "echo x > generated.h 2>/dev/null; echo ok > ${out}/out.txt; exit 0"]
  }
  export out { files = outputs(".txt") }
}

rule whereami {
  use host.sh
  job {
    outputs = ["where.txt"]
    run     = ["${host.sh}", "-c", "echo \"${out} $HOME $TMPDIR $TMP\" > ${out}/where.txt; for d in /jolt/*; do echo $d; done >> ${out}/where.txt"]
  }
  export out { files = outputs(".txt") }
}

rule pyenv {
  use host.sh
  job {
    outputs = ["env.txt"]
    run     = ["${host.sh}", "-c", "echo \"$PYTHONDONTWRITEBYTECODE $LANG $TZ\" > ${out}/env.txt"]
  }
  export out { files = outputs(".txt") }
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
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "execute-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    static std::string read(const std::string& p) {
        return ReadFile(p);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        // Only jobs print: the client's slower work isn't named however
        // loaded the machine is (ENGINE-006).
        o.activity_after = std::chrono::hours(1);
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
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")), "a!\nb!\n");
}

TEST_F(ExecuteTest, ENGINE004_S02_FullyCachedBuildExecutesNoCommand) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed, "") << "a cache hit prints nothing (ENGINE-006)";
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")), "a!\nb!\n");
}

TEST_F(ExecuteTest, ChangedInputRunsTheJobAgain) {
    ASSERT_EQ(run({"gen"}).exit_code, 0) << printed;
    write("gen/in.txt", "c\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("succeeded"), std::string::npos);
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/out.txt")), "c!\n");
}

TEST_F(ExecuteTest, GeneratedFilesFeedTheNextRulesJob) {
    write("gen/jolt.build", "task gen {\n  use rule.text.shout { src = \"in.txt\" }\n  use rule.text.count\n}\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/gen/out/count.txt")), "2\n");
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
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/gen")));
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/other/out/out.txt")));
}

TEST_F(ExecuteTest, SANDBOX001_S02_ReadingAnExistingUndeclaredFileFailsTheJob) {
    write("peek/jolt.build", "task peek {\n  use rule.peek\n}\n");
    write("peek/secret.txt", "secret\n");
    auto r = run({"peek"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("peek@linux-amd64-gcc job out.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("read " + Join(ws, "peek/secret.txt")), std::string::npos) << e;
    // No artifact: its output isn't in .jolt/out, and the next build runs
    // the job again (SANDBOX-001 rule 13).
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/peek/out/out.txt")));
    r = run({"peek"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(printed.find("failed peek@linux-amd64-gcc job out.txt ("), std::string::npos) << printed;
}

TEST_F(ExecuteTest, SANDBOX001_S26_AJobSeesItsOwnDirectoriesAtFixedPaths) {
    // Inside a Jolt job (jolt.verify), whose own directories are at /jolt,
    // a job sees its directories at their real paths.
    if (ws.starts_with("/jolt/")) GTEST_SKIP() << "the workspace " << ws << " is below /jolt, inside another Jolt's job";
    write("where/jolt.build", "task where {\n  use rule.whereami\n}\n");
    auto r = run({"where"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string w = ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/where/out/where.txt"));
    EXPECT_EQ(w.substr(0, w.find('\n')), "/jolt/out /jolt/home /jolt/tmp /jolt/tmp") << w;
    // Under /jolt only the job's own directories, and nothing of the local
    // cache or the user's name.
    std::string rest = w.substr(w.find('\n') + 1);
    for (std::size_t at = 0; at < rest.size();) {
        std::size_t nl = rest.find('\n', at);
        std::string d = rest.substr(at, nl - at);
        EXPECT_TRUE(d == "/jolt/out" || d == "/jolt/tmp" || d == "/jolt/home" || d == "/jolt/deps" || d == "/jolt/tools") << d;
        at = nl == std::string::npos ? rest.size() : nl + 1;
    }
    const std::string user(gopp::os::Getenv("USER").view());
    if (!user.empty() && user != "jolt") {
        EXPECT_EQ(w.find(user), std::string::npos) << w;
    }
}

// Rule 9 and S27: every job's environment holds PYTHONDONTWRITEBYTECODE=1,
// so that a Python program doesn't try to write bytecode next to its
// read-only modules, which would be a violation (rule 6).
TEST_F(ExecuteTest, SANDBOX001_S27_AJobsEnvironmentKeepsPythonFromWritingBytecode) {
    write("py/jolt.build", "task py {\n  use rule.pyenv\n}\n");
    auto r = run({"py"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/py/out/env.txt")), "1 C.UTF-8 UTC\n");
}

TEST_F(ExecuteTest, SANDBOX001_S05_WritingOutsideTheOutputDirectoryFailsTheJob) {
    write("scrib/jolt.build", "task scrib {\n  use rule.scribble\n}\n");
    auto r = run({"scrib"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("scrib@linux-amd64-gcc job out.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("write " + Join(ws, "scrib/generated.h")), std::string::npos) << e;
    EXPECT_FALSE(Exists(Join(ws, "scrib/generated.h")));
}

TEST_F(ExecuteTest, SANDBOX001_S06_RunningAnUndeclaredHostProgramFailsTheJob) {
    auto cat = OnPath("cat");
    if (!cat) GTEST_SKIP() << "no cat on PATH";
    write("bad/jolt.build", "task bad {\n  use rule.undeclared\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("execute " + *cat), std::string::npos) << errors(r);
}

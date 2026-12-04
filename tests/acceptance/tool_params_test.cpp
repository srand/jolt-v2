// End-to-end tests of tool params (DSL-008 rules 32 to 34): a rule's param
// whose value is a program for its jobs' commands, a host program by
// default or the program of a task.
#include "engine/session.hpp"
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

// rule idl.gen of DSL-008-S52, its jobs copying each .idl file with idlc,
// which is the test program (tests/sandbox/helper.hpp) as a host program.
const char* rules = R"(host idlc

rule idl.gen {
  param idlc: tool = host.idlc
  param idls: list<path>
  for each i in idls {
    job {
      inputs  = [i]
      outputs = ["${i.stem}.gen"]
      run     = ["${idlc}", "__jolt-test", "copy", i, "${out}/${i.stem}.gen"]
    }
  }
  export gen { files = outputs(".gen") }
}
)";

// The idlc of the task idlc: a C++ program that, called as the test program
// is (__jolt-test copy <from> <to>), copies the file with a line before it.
const char* idlcMain = R"(#include <fstream>
#include <iterator>
#include <string>
int main(int, char** argv) {
    std::ifstream in(argv[3]);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::ofstream(argv[4]) << "built idlc\n" << text;
}
)";

class ToolParamsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "toolparams-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        // idlc on PATH: a copy of the test program, so that a test can
        // change it.
        MkdirAll(Join(base, "bin"));
        CopyFile(HelperProgram(), Join(base, "bin/idlc"));
        Chmod(Join(base, "bin/idlc"), 0755);
        savedPath = gopp::os::Getenv("PATH").view();
        gopp::os::Setenv("PATH", Join(base, "bin") + ":" + savedPath);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-other {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("build/rules/idl.rules", rules);
        write("api/api.idl", "interface api\n");
        write("idlc/jolt.build", "task idlc {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("idlc/main.cpp", idlcMain);
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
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
    // The jobs that ran, whose names start with prefix.
    static std::vector<const JobInfo*> ran(const SessionResult& r, const std::string& prefix) {
        std::vector<const JobInfo*> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(prefix)) out.push_back(&j);
        }
        return out;
    }
    std::string out(const std::string& config, const std::string& rel) const { return ReadFile(Join(ws, ".jolt/out", config, rel)); }
};

}  // namespace

TEST_F(ToolParamsTest, DSL008_S52_AToolParamDefaultsToAHostProgram) {
    write("api/jolt.build", "task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The idlc found on PATH copied the file.
    EXPECT_EQ(out("linux-amd64-gcc", "api/gen/api.gen"), "interface api\n");
    ASSERT_EQ(ran(r, "api@").size(), 1u);
    // The identity of the host program idlc is part of the job's
    // fingerprint: another idlc runs the job again (DSL-015).
    EXPECT_TRUE(ran(run({"api"}), "api@").empty()) << printed;
    ASSERT_TRUE(AppendFile(Join(base, "bin/idlc"), "another build"));
    auto again = run({"api"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ran(again, "api@").size(), 1u) << printed;
}

TEST_F(ToolParamsTest, DSL008_S53_ATaskSetsAToolParamInTaskScopeToTheProgramOfATask) {
    write("api/jolt.build", "task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  idl.idlc = task idlc@exec\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // It ran the staged program of idlc, not the host program idlc.
    EXPECT_EQ(out("linux-amd64-gcc", "api/gen/api.gen"), "built idlc\ninterface api\n");
    // After the jobs that produce the bin artifact of idlc@exec.
    auto gen = ran(r, "api@");
    auto link = ran(r, "idlc@");
    ASSERT_EQ(gen.size(), 1u);
    ASSERT_FALSE(link.empty());
    for (const auto* l : link) EXPECT_GT(gen[0]->started, l->finished) << l->name;
}

TEST_F(ToolParamsTest, DSL008_S54_AToolParamsTaskWithoutAConfigIsBuiltInTheUsingTasksConfiguration) {
    write("api/jolt.build", "task api {\n  use rule.idl.gen {\n    idls = [\"api.idl\"]\n    idlc = task idlc\n  }\n}\n");
    auto r = run({"api@linux-amd64-other"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(out("linux-amd64-other", "api/gen/api.gen"), "built idlc\ninterface api\n");
    // The program of idlc@linux-amd64-other, and of no other instance.
    std::vector<std::string> idlcs;
    for (const auto& i : r.instances) {
        if (i.task == "idlc") idlcs.push_back(i.name);
    }
    EXPECT_EQ(idlcs, (std::vector<std::string>{"idlc@linux-amd64-other"}));
}

TEST_F(ToolParamsTest, DSL008_S58_AToolParamsTaskWithoutABinArtifactIsAnError) {
    write("idlc/jolt.build", "task idlc {\n  use rule.cxx.library\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("api/jolt.build", "task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  idl.idlc = task idlc@exec\n}\n");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"api/jolt.build:3:", "the param \"idlc\"", "the task \"idlc\"", "no bin artifact"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_TRUE(ran(r, "api@").empty()) << printed;
}

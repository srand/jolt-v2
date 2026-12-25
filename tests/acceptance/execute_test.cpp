// End-to-end tests of jobs that really run: fingerprint, local cache lookup,
// sandboxed execution and .jolt/out (IDENT-001, CACHE-001, ENGINE-004,
// ENGINE-005, ENGINE-006, SANDBOX-001).
#include "cache/local.hpp"
#include "engine/cpus.hpp"
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "ident/nix.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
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
  provide texts += outputs(".txt")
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
    // jolt build --audit (SANDBOX-011): a test that expects a sandbox
    // violation asks for an audit.
    std::optional<bool> audit;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.audit = audit;
        // No stage line, however loaded the machine is (ENGINE-006).
        o.stage_after = std::chrono::hours(1);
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
    EXPECT_EQ(WithoutClientWork(printed), "") << "a cache hit prints nothing (ENGINE-006)";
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
    audit = true;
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

// The rules of the tests of a dependency's workspace files, staged by name
// (SANDBOX-001 rule 16): a task that exports headers of the workspace, and
// a job that looks at them where it sees them. `look` is the job's script,
// with the staged include path as $0 and the staged files after it.
std::string headerRules(const std::string& look) {
    return R"(rule hdr.lib {
  param headers: list<path>
  export headers {
    files: list<path>    = headers
    incpaths: list<path> = []
  }
}

rule hdr.look {
  use host.sh
  job {
    inputs  = deps.headers.files
    outputs = ["look.txt", "started"]
    run     = ["${host.sh}", "-c", ")" + look + R"("] + deps.headers.incpaths + deps.headers.files
  }
  export out { files = outputs(".txt") }
}
)";
}

TEST_F(ExecuteTest, SANDBOX001_Rule16_AWholeDirectoryOfADependencysWorkspaceFilesIsShownNotCopied) {
    // Every file of lib's include directory is a header it exports: a job
    // of a task that requires it sees that directory under deps/ as it is
    // in the workspace, the same files and not a copy of each of them.
    if (!ViewsDependencies()) GTEST_SKIP() << "dependencies are shown as views on Linux";
    write("build/rules/hdr.rules",
          headerRules("echo started > ${out}/started; cd $0/lib && for f in * sub/*; do echo $f; done > ${out}/look.txt; [ $1 -ef " +
                      Join(ws, "lib/include/lib/a.h") + " ] && echo same >> ${out}/look.txt; echo $0 >> ${out}/look.txt"));
    write("lib/include/lib/a.h", "#define A 1\n");
    write("lib/include/lib/b.h", "#define B 2\n");
    write("lib/include/lib/sub/c.h", "#define C 3\n");
    write("lib/jolt.build", "task lib {\n  use rule.hdr.lib { headers = glob(\"include/**/*.h\") }\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("look/jolt.build", "task look {\n  requires = [lib]\n  use rule.hdr.look\n}\n");
    auto r = run({"look"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/look/out/look.txt")), "a.h\nb.h\nsub\nsub/c.h\nsame\n/jolt/deps/linux-amd64-gcc/lib/headers/include\n");
}

TEST_F(ExecuteTest, SANDBOX001_Rule6_AJobCantWriteBesideWhatItsDependenciesShowIt) {
    audit = true;
    // The directories that hold what a job sees of its dependencies are
    // made for it, and aren't its to write: making a file beside lib's
    // include directory fails, and fails the job (SANDBOX-001 rule 6).
    if (!ViewsDependencies()) GTEST_SKIP() << "dependencies are shown as views on Linux";
    write("build/rules/hdr.rules",
          headerRules("echo started > ${out}/started; if echo x > $0/../new.txt; then echo made; else echo refused; fi > ${out}/look.txt"));
    write("lib/include/lib/a.h", "#define A 1\n");
    write("lib/jolt.build", "task lib {\n  use rule.hdr.lib { headers = glob(\"include/**/*.h\") }\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("look/jolt.build", "task look {\n  requires = [lib]\n  use rule.hdr.look\n}\n");
    auto r = run({"look"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("look@linux-amd64-gcc job look.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("write "), std::string::npos) << e;
    EXPECT_NE(e.find("lib/headers/new.txt"), std::string::npos) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/look/out/look.txt")));
}

TEST_F(ExecuteTest, SANDBOX001_Rule5_AFileBesideADependencysHeadersIsntShownWithThem) {
    // lib's include directory also holds a file that isn't a header it
    // exports: the job sees the exported one there, and not the other
    // (SANDBOX-001 rules 2 and 5).
    write("build/rules/hdr.rules", headerRules("echo started > ${out}/started; cd $0/lib && for f in *; do echo $f; done > ${out}/look.txt"));
    write("lib/include/lib/a.h", "#define A 1\n");
    write("lib/include/lib/private.h", "#define SECRET 2\n");
    write("lib/jolt.build", "task lib {\n  use rule.hdr.lib { headers = [\"include/lib/a.h\"] }\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("look/jolt.build", "task look {\n  requires = [lib]\n  use rule.hdr.look\n}\n");
    auto r = run({"look"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/look/out/look.txt")), "a.h\n");
}

TEST_F(ExecuteTest, SANDBOX001_Rule2_AFileAddedToADirectoryAJobSeesWholeFailsTheJob) {
    // The job sees lib's include directory whole. A file added to it
    // while the job runs is one the job can read though it isn't declared,
    // and here it does: the job fails, as for a file that changed during
    // the build (DIST-001), and nothing is stored.
    if (!ViewsDependencies()) GTEST_SKIP() << "dependencies are shown as views on Linux";
    write("build/rules/hdr.rules", headerRules("echo started > ${out}/started; i=0; while [ $i -lt 400000 ] && [ ! -e $0/lib/new.h ]; do i=$((i+1)); done; "
                                               "echo $i > ${out}/look.txt"));
    write("lib/include/lib/a.h", "#define A 1\n");
    write("lib/jolt.build", "task lib {\n  use rule.hdr.lib { headers = glob(\"include/**/*.h\") }\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("look/jolt.build", "task look {\n  requires = [lib]\n  use rule.hdr.look\n}\n");
    auto result = std::make_shared<SessionResult>();
    auto done = gopp::make_chan<bool>(1);
    gopp::go([this, result, done] {
        *result = run({"look"});
        done.send(true);
    });
    // Once the job runs (its output directory has the file it writes
    // first), the new header appears.
    auto started = [&] {
        for (const char* jobs : {"jobs", "jolt/jobs"}) {
            auto [entries, err] = gopp::os::ReadDir(Join(cache, jobs));
            if (err) continue;
            for (const auto& e : entries) {
                if (Exists(Join(Join(cache, jobs), e->Name().str(), "out/started"))) return true;
            }
        }
        return false;
    };
    bool running = false;
    for (int k = 0; k < 3000 && !running; ++k) {
        running = started();
        if (!running) gopp::time::Sleep(gopp::time::Millisecond * 10);
    }
    // Later than the tick of a coarse file system clock after the build
    // listed the directory.
    gopp::time::Sleep(gopp::time::Millisecond * 30);
    write("lib/include/lib/new.h", "#define NEW 1\n");
    done.recv();
    ASSERT_TRUE(running) << printed;
    const auto& r = *result;
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("look@linux-amd64-gcc job look.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("lib/include/lib changed during the build: a file was added to it while the job ran"), std::string::npos) << e;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/look/out/look.txt")));
    // The next build lists the directory again: new.h is a header of lib
    // now, the job's fingerprint covers it, and the job succeeds.
    auto again = run({"look"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/look/out/look.txt")), "0\n");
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
    audit = true;
    write("scrib/jolt.build", "task scrib {\n  use rule.scribble\n}\n");
    auto r = run({"scrib"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("scrib@linux-amd64-gcc job out.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("write " + Join(ws, "scrib/generated.h")), std::string::npos) << e;
    EXPECT_FALSE(Exists(Join(ws, "scrib/generated.h")));
}

TEST_F(ExecuteTest, SANDBOX001_S06_RunningAnUndeclaredHostProgramFailsTheJob) {
    audit = true;
    auto cat = OnPath("cat");
    if (!cat) GTEST_SKIP() << "no cat on PATH";
    write("bad/jolt.build", "task bad {\n  use rule.undeclared\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("execute " + *cat), std::string::npos) << errors(r);
}

// ---- DSL-003: what reaches a job's command and its environment

namespace {

// Writes the variables a job's environment holds: CC_LAUNCHER and SDK_ROOT,
// or "unset" for one that isn't set.
const char* envRules = R"(rule showenv {
  use host.sh
  job {
    outputs = ["env.txt"]
    run     = ["${host.sh}", "-c", "echo \"\${CC_LAUNCHER-unset} \${SDK_ROOT-unset}\" > \"$0\"/env.txt", "${out}"]
  }
  export out { files = outputs(".txt") }
}

rule home.write {
  use host.sh
  job {
    outputs = ["home.txt"]
    run     = ["${host.sh}", "-c", "echo \${HOME} > \"$0\"/home.txt", "${out}"]
  }
  export out { files = outputs(".txt") }
}
)";

}  // namespace

class ExecuteEnvTest : public ExecuteTest {
protected:
    void SetUp() override {
        ExecuteTest::SetUp();
        if (IsSkipped()) return;
        write("build/rules/env.rules", envRules);
    }
    // Runs requests with the client's environment: this process's, with
    // these variables set and those unset.
    SessionResult runWith(std::vector<std::string> requests, std::vector<std::pair<std::string, std::string>> set,
                          std::vector<std::string> unset = {}) {
        printed.clear();
        auto env = jolt::ident::ProcessEnvironment();
        for (const auto& [k, v] : set) unset.push_back(k);
        std::erase_if(env, [&](const auto& kv) { return std::find(unset.begin(), unset.end(), kv.first) != unset.end(); });
        for (const auto& kv : set) env.push_back(kv);
        SessionOptions o;
        o.stage_after = std::chrono::hours(1);
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.environment = env;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    std::vector<std::string> fingerprints(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name == instance) return i.fingerprints;
        }
        ADD_FAILURE() << "no instance " << instance;
        return {};
    }
};

TEST_F(ExecuteEnvTest, DSL003_S13_AListedVariableTheClientDoesntSetIsntSetInTheJob) {
    write("lib/jolt.build", "task lib {\n  use rule.showenv\n  env = [\"CC_LAUNCHER\"]\n}\n");
    auto unset = runWith({"lib"}, {}, {"CC_LAUNCHER"});
    ASSERT_EQ(unset.exit_code, 0) << errors(unset) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/env.txt")), "unset unset\n");
    // Set to the empty string, it is set to the empty string in the job,
    // whose fingerprint differs.
    auto empty = runWith({"lib"}, {{"CC_LAUNCHER", ""}});
    ASSERT_EQ(empty.exit_code, 0) << errors(empty) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/env.txt")), " unset\n");
    EXPECT_NE(fingerprints(empty, "lib@linux-amd64-gcc"), fingerprints(unset, "lib@linux-amd64-gcc"));
    // The client's value reaches the job.
    auto set = runWith({"lib"}, {{"CC_LAUNCHER", "ccache"}});
    ASSERT_EQ(set.exit_code, 0) << errors(set) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/env.txt")), "ccache unset\n");
}

TEST_F(ExecuteEnvTest, DSL003_S16_AnEscapedDollarReachesTheCommandAsWritten) {
    write("show/jolt.build", "task show {\n  use rule.home.write\n}\n");
    auto r = runWith({"show"}, {});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(r.instances.size(), 1u);
    ASSERT_EQ(r.instances[0].jobs.size(), 1u);
    const auto& run = r.instances[0].jobs[0].run;
    ASSERT_GE(run.size(), 3u);
    ASSERT_TRUE(run[2].IsPlainString()) << run[2].String();
    EXPECT_EQ(run[2].Plain(), "echo ${HOME} > \"$0\"/home.txt");
    // The shell expands it in the job's own environment: its private home
    // directory, not the client's.
    std::string home = read(Join(ws, ".jolt/out/linux-amd64-gcc/show/out/home.txt"));
    std::string mine(gopp::os::Getenv("HOME").view());
    EXPECT_TRUE(home.starts_with("/")) << home;
    EXPECT_TRUE(home.ends_with("/home\n")) << home;
    EXPECT_NE(home, mine + "\n");
}

TEST_F(ExecuteEnvTest, DSL003_S20_AnExportedVariableTakesPrecedenceOverTheEnvList) {
    write("sdk/jolt.build", R"(task sdk {
  use rule.showenv
  export env {
    SDK_ROOT = "${root}/sdk"
  }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.showenv\n  env      = [\"SDK_ROOT\"]\n  requires = [sdk]\n}\n");
    auto r = runWith({"lib"}, {{"SDK_ROOT", "/opt/sdk"}});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string got = read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/out/env.txt"));
    EXPECT_TRUE(got.ends_with("/sdk\n")) << got;
    EXPECT_EQ(got.find("/opt/sdk"), std::string::npos) << got;
    EXPECT_NE(got.find("/deps/"), std::string::npos) << got;
}

// ---- ENGINE-006 rule 29: a job's output is handed over while it runs

namespace {

// A job that runs the test program's command with the arguments, through an
// executor of its own, handing its output to out.
class LiveOutput {
public:
    explicit LiveOutput(const std::string& ws, const std::string& base) : ws_(ws) {
        jolt::testing::HelperOnPath();
        auto opened = jolt::cache::LocalCache::Open(Join(base, "live-cache"));
        cache_ = std::move(std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened));
        cpus_ = std::make_unique<CpuSlots>(Join(base, "live-cpus"));
    }
    RunResult run(const std::vector<std::string>& args, std::vector<std::string> caps,
                  std::function<void(std::string_view, bool)> output) {
        Executor exec(ws_, *cache_, *cpus_,
                      [](const std::string&, const std::string& n) -> std::optional<jolt::dsl::HostDef> {
                          jolt::dsl::HostDef h;
                          h.name = n;
                          h.evaluated_dirs = std::vector<std::string>{};
                          return h;
                      },
                      [](const std::string&) {});
        exec.KeepIndexUnchanged();
        job_ = {};
        job_.id = "live#1";
        job_.kind = "job";
        job_.file = "live/jolt.build";
        job_.hosts = {"jolttest"};
        job_.caps = std::move(caps);
        jolt::dsl::Value host = jolt::dsl::Value::String("");
        host.segments.clear();
        host.segments.emplace_back(jolt::dsl::Segment::Kind::placeholder, "host.jolttest");
        job_.run.push_back(host);
        job_.run.push_back(jolt::dsl::Value::String("__jolt-test"));
        for (const auto& a : args) job_.run.push_back(jolt::dsl::Value::String(a));
        job_.resources.cpus = 1;
        job_.resources.timeout = 120;
        cfg_ = {};
        cfg_.name = "linux-amd64-gcc";
        cfg_.attrs["os"] = jolt::dsl::Value::String("linux");
        cfg_.attrs["arch"] = jolt::dsl::Value::String("amd64");
        cfg_.attrs["toolchain"] = jolt::dsl::Value::String("gcc");
        cfg_.exec_os = "linux";
        cfg_.exec_arch = "amd64";
        RunRequest req;
        req.job = &job_;
        req.config = &cfg_;
        req.name = "live job";
        req.task = "live";
        req.task_dir = "live";
        req.output = std::move(output);
        exec.SetJobLines([&](const std::string&, const std::string&, const std::vector<jolt::sandbox::OutputPart>& parts, bool) {
            stored = jolt::sandbox::JoinOutput(parts);
        });
        auto r = exec.Run(req);
        returned = std::chrono::steady_clock::now();
        return r;
    }
    std::string stored;
    std::chrono::steady_clock::time_point returned;

private:
    std::string ws_;
    std::unique_ptr<jolt::cache::LocalCache> cache_;
    std::unique_ptr<CpuSlots> cpus_;
    jolt::dsl::DeclaredJob job_;
    jolt::dsl::Config cfg_;
};

}  // namespace

TEST_F(ExecuteTest, ENGINE006_S41_AJobsOutputIsHandedOverWhileItRuns) {
    LiveOutput live(ws, Dir(ws));
    std::string got;
    std::vector<std::pair<std::chrono::steady_clock::time_point, std::string>> chunks;
    auto r = live.run({"drip", "1000", "one", "two"}, {}, [&](std::string_view t, bool) {
        got += t;
        chunks.emplace_back(std::chrono::steady_clock::now(), std::string(t));
    });
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(got, "one\ntwo\n");
    ASSERT_FALSE(chunks.empty());
    // The first text arrived while the command was still running.
    EXPECT_EQ(chunks.front().second, "one\n");
    EXPECT_GE(live.returned - chunks.front().first, std::chrono::milliseconds(500));
    EXPECT_EQ(live.stored, "one\ntwo\n");
}

TEST_F(ExecuteTest, ENGINE006_TheLiveOutputIsTheStoredOutput) {
    // A job that prints its secret: what it hands over and what is stored
    // and printed are masked alike (SANDBOX-007).
    const std::string value = "s3cr3t-live-value";
    gopp::os::Setenv("JOLT_SECRET_LIVEKEY", value);
    LiveOutput live(ws, Dir(ws));
    std::string got;
    auto r = live.run({"drip", "10", "key=" + value, "again " + value}, {"secret.livekey"}, [&](std::string_view t, bool) { got += t; });
    gopp::os::Unsetenv("JOLT_SECRET_LIVEKEY");
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(got, "key=****\nagain ****\n");
    EXPECT_EQ(live.stored, got);
}

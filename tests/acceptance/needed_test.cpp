// End-to-end tests of which jobs a build looks up and runs, and where it
// places requested artifacts (ENGINE-004), with the local cache.
#include "cache/local.hpp"
#include "cache/shared_store.hpp"
#include "cli/clean.hpp"
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <regex>
#include <set>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// lib/compile produces the archive of lib; app/link reads it and produces
// the bin artifact of app.
const char* rules = R"(host sh

rule compile {
  use host.sh
  job {
    outputs = ["lib.a"]
    run     = ["${host.sh}", "-c", "echo lib > ${out}/lib.a"]
  }
  export archive { files = outputs(".a") }
}

rule link {
  use host.sh
  job {
    inputs  = deps.archive.files
    outputs = ["app"]
    run     = ["${host.sh}", "-c", "read l < \"$0\"; echo \"$l\" > ${out}/app; echo app >> ${out}/app"] + deps.archive.files
  }
  export bin { files = outputs("app") }
}
)";

class NeededTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "needed-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.compile\n}\n");
        write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.link\n}\n");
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
    int verbosity = 0;
    std::optional<std::chrono::milliseconds> stageAfter;  // ENGINE-006; 1 s if unset
    std::string cwd;  // where jolt build runs; ws if empty
    std::optional<std::chrono::steady_clock::time_point> started;  // when jolt build started, if not now
    std::vector<std::pair<std::string, std::string>> defaults;  // jolt build -d (DSL-004)
    SessionResult run(std::vector<std::string> requests, bool force = false, std::string salt = {}) {
        printed.clear();
        SessionOptions o;
        o.defaults = defaults;
        o.started = started;
        o.verbosity = verbosity;
        o.stage_after = stageAfter;
        o.force = force;
        o.salt = std::move(salt);
        o.cwd = cwd.empty() ? ws : cwd;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) {
            std::lock_guard lock(printMu);
            printed += s;
        };
        o.before_resolve = beforeResolve;
        return RunSession(o);
    }
    gopp::sync::Mutex printMu;  // printed, while a build runs
    std::function<void(const std::string&, const std::string&)> beforeResolve;
    // Delays the resolution of task as reached from parent (empty: as a
    // build request) until the build has printed line, or for at most 2 s,
    // which a build that waits for that resolution takes (ENGINE-007).
    // delayed tells whether it happened.
    void delay(std::string task, std::string parent, std::string line, std::shared_ptr<std::atomic<bool>> delayed) {
        beforeResolve = [this, task, parent, line, delayed](const std::string& t, const std::string& p) {
            if (t != task || p != parent) return;
            delayed->store(true);
            auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (std::chrono::steady_clock::now() < until) {
                {
                    std::lock_guard lock(printMu);
                    if (printed.find(line) != std::string::npos) return;
                }
                gopp::time::Sleep(gopp::time::Millisecond * 10);
            }
        };
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> jobsOf(const SessionResult& r, const std::string& kind) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == kind) out.push_back(j.name);
        }
        return out;
    }
    static std::string fingerprint(const SessionResult& r, const std::string& instance) {
        for (const auto& i : r.instances) {
            if (i.name == instance && !i.fingerprints.empty()) return i.fingerprints[0];
        }
        return "";
    }
    // Removes the artifact with this fingerprint from the local cache.
    void evict(const std::string& fp) { RemoveAll(Join(cache, "artifacts", fp.substr(0, 2), fp)); }
    // The entries of .jolt/out, as paths relative to it, directories only.
    std::vector<std::string> outDirs() {
        std::vector<std::string> out;
        std::string base = Join(ws, ".jolt", "out");
        for (const auto& rel : WalkTree(base)) {
            if (std::count(rel.begin(), rel.end(), '/') == 2 && IsDir(Join(base, rel))) out.push_back(rel);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

const std::string libCompile = "lib@linux-amd64-gcc job lib.a";
const std::string appLink = "app@linux-amd64-gcc job app";

}  // namespace

TEST_F(NeededTest, ENGINE004_S01_EveryNeededJobRunsAndTheRequestedArtifactIsPlaced) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "job"), (std::vector<std::string>{appLink, libCompile}));
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "lib\napp\n");
    EXPECT_EQ(outDirs(), std::vector<std::string>{"linux-amd64-gcc/app/bin"});  // no artifact of lib
}

TEST_F(NeededTest, ENGINE004_S02_AFullyCachedBuildExecutesNoCommand) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    for (const auto& j : r.jobs) {
        EXPECT_TRUE(j.kind == "parse" || j.kind == "discover" || j.kind == "request" || j.kind == "instantiate" || j.kind == "lookup" ||
                    j.kind == "fetch")
            << j.kind << " " << j.name;
    }
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE004_S03_AHitPrunesTheJobsThatOnlyFeedIt) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0);
    evict(fingerprint(first, "lib@linux-amd64-gcc"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "lookup"), std::vector<std::string>{appLink});  // none for lib/compile
    EXPECT_TRUE(jobsOf(r, "job").empty());
}

TEST_F(NeededTest, ENGINE004_S04_ADependencyThatHitsIsntRunOrFetched) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0);
    evict(fingerprint(first, "app@linux-amd64-gcc"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{appLink});
    EXPECT_EQ(jobsOf(r, "fetch"), std::vector<std::string>{"app@linux-amd64-gcc bin"});
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE004_S08_TheOutputPathIncludesParametersBoundToNonDefaultValues) {
    ASSERT_EQ(run({"lib"}).exit_code, 0);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a")));
    ASSERT_EQ(run({"lib:debug=false"}).exit_code, 0);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a")));
    ASSERT_EQ(run({"lib:debug=true@linux-amd64-gcc"}).exit_code, 0);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib+debug=true/archive/lib.a")));
}

TEST_F(NeededTest, ENGINE004_S09_JoltOutHoldsOnlyTheRequestedArtifactsOfTheLatestBuild) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    ASSERT_EQ(run({"lib"}).exit_code, 0);
    EXPECT_EQ(outDirs(), std::vector<std::string>{"linux-amd64-gcc/lib/archive"});
}

TEST_F(NeededTest, ENGINE004_S10_ABareBuildPlacesTheArtifactsOfTheTasksDefaultRequires) {
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    auto r = run({});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(outDirs(), std::vector<std::string>{"linux-amd64-gcc/app/bin"});
}

TEST_F(NeededTest, ENGINE004_S12_ATaskWithoutRulesPassesTheRequestOn) {
    write("tools/jolt.build", "task tools {\n  requires = [lib]\n  use rule.link\n}\n");
    write("all/jolt.build", "task all {\n  requires = [app, tools]\n}\n");
    write("jolt.build", "task default {\n  requires = [all]\n}\n");
    auto r = run({});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(outDirs(), (std::vector<std::string>{"linux-amd64-gcc/app/bin", "linux-amd64-gcc/tools/bin"}));
}

TEST_F(NeededTest, ENGINE004_ARequestPassesThroughTasksWithoutRules) {
    write("tools/jolt.build", "task tools {\n  requires = [lib]\n  use rule.link\n}\n");
    write("all/jolt.build", "task all {\n  requires = [app, tools]\n}\n\ntask everything {\n  requires = [all]\n}\n");
    auto r = run({"everything"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(outDirs(), (std::vector<std::string>{"linux-amd64-gcc/app/bin", "linux-amd64-gcc/tools/bin"}));
}

TEST_F(NeededTest, ENGINE004_S11_AmbiguousCharactersArePercentEncoded) {
    auto r = run({"lib:name=a+b/c_d"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib+name=a%2Bb%2Fc_d/archive/lib.a")));
}

TEST_F(NeededTest, ENGINE004_AJobInNoRequestedArtifactNeverRuns) {
    write("build/rules/extra.rules", R"(host sh

rule extra {
  use host.sh
  job {
    outputs = ["unused.txt"]
    run     = ["${host.sh}", "-c", "echo > ${out}/unused.txt"]
  }
}
)");
    write("build/rules/test.rules", std::string(rules).substr(std::string("host sh\n\n").size()));
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.compile\n  use rule.extra\n}\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{libCompile});
}

TEST_F(NeededTest, ENGINE007_S01_TheRequestedTasksJobsRunAgainItsDependenciesDont) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{appLink});
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE007_S02_EachForcedBuildRunsTheJobsAgain) {
    auto plain = run({"app"});
    ASSERT_EQ(plain.exit_code, 0);
    auto first = run({"app"}, true);
    auto second = run({"app"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    EXPECT_EQ(jobsOf(second, "job"), std::vector<std::string>{appLink});
    std::string a = fingerprint(plain, "app@linux-amd64-gcc"), b = fingerprint(first, "app@linux-amd64-gcc"),
                c = fingerprint(second, "app@linux-amd64-gcc");
    EXPECT_NE(a, b);
    EXPECT_NE(b, c);
    EXPECT_NE(a, c);
}

TEST_F(NeededTest, ENGINE007_S03_ABuildWithoutForceDoesntUseAForcedArtifact) {
    auto before = run({"app"});
    ASSERT_EQ(run({"app"}, true).exit_code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    EXPECT_EQ(fingerprint(r, "app@linux-amd64-gcc"), fingerprint(before, "app@linux-amd64-gcc"));
}

TEST_F(NeededTest, ENGINE007_S04_ForcingADependencyRebuildsWhatReadsIt) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto r = run({"lib", "app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto ran = jobsOf(r, "job");
    std::sort(ran.begin(), ran.end());
    EXPECT_EQ(ran, (std::vector<std::string>{appLink, libCompile}));
}

// The race of S04: app's instantiation reaches lib, as a dependency,
// before the request lib is resolved. The build waits for that request
// before it computes any fingerprint, as it would otherwise miss lib's taint
// and hit lib/compile.
TEST_F(NeededTest, ENGINE007_S04_ARequestResolvedAfterItsTaskInstanceWasReachedIsForced) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto delayed = std::make_shared<std::atomic<bool>>(false);
    delay("lib", "", "succeeded " + appLink + " (", delayed);
    auto r = run({"lib", "app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(delayed->load());
    auto ran = jobsOf(r, "job");
    std::sort(ran.begin(), ran.end());
    EXPECT_EQ(ran, (std::vector<std::string>{appLink, libCompile}));
}

// The same with a request of one job by its output (ENGINE-010), which
// forces its task instance too.
TEST_F(NeededTest, ENGINE007_AnOutputRequestResolvedAfterItsTaskInstanceWasReachedIsForced) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto delayed = std::make_shared<std::atomic<bool>>(false);
    delay("lib", "", "succeeded " + appLink + " (", delayed);
    auto r = run({"lib:lib.a", "app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(delayed->load());
    auto ran = jobsOf(r, "job");
    std::sort(ran.begin(), ran.end());
    EXPECT_EQ(ran, (std::vector<std::string>{appLink, libCompile}));
}

// A bare jolt build forces default's direct requires (rule 2), also one
// that another of them reached first.
TEST_F(NeededTest, ENGINE007_ABareBuildForcesADirectRequireThatAnotherReachedFirst) {
    write("default/jolt.build", "task default {\n  requires = [app, lib]\n}\n");
    ASSERT_EQ(run({}).exit_code, 0);
    auto delayed = std::make_shared<std::atomic<bool>>(false);
    delay("lib", "default@linux-amd64-gcc", "succeeded " + appLink + " (", delayed);
    auto r = run({}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(delayed->load());
    auto ran = jobsOf(r, "job");
    std::sort(ran.begin(), ran.end());
    EXPECT_EQ(ran, (std::vector<std::string>{appLink, libCompile}));
}

// An alias task on the command line passes the request, and with it the
// force, on to what it requires (ENGINE-004 rule 1), also when another
// request reached it, and what it requires, first.
TEST_F(NeededTest, ENGINE007_AnAliasRequestResolvedLastPassesTheForceOn) {
    write("group/jolt.build", "task group {\n  requires = [lib]\n}\n");
    write("app/jolt.build", "task app {\n  requires = [group]\n  use rule.link\n}\n");
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto delayed = std::make_shared<std::atomic<bool>>(false);
    delay("group", "", "succeeded " + appLink + " (", delayed);
    auto r = run({"app", "group"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(delayed->load());
    auto ran = jobsOf(r, "job");
    std::sort(ran.begin(), ran.end());
    EXPECT_EQ(ran, (std::vector<std::string>{appLink, libCompile}));
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a")), "lib\n");
}

// Without --force too: lib's archive is requested through group, though
// app reached group, and lib, before the request group was resolved.
TEST_F(NeededTest, ENGINE004_AnAliasRequestResolvedLastPassesTheRequestOn) {
    write("group/jolt.build", "task group {\n  requires = [lib]\n}\n");
    write("app/jolt.build", "task app {\n  requires = [group]\n  use rule.link\n}\n");
    auto delayed = std::make_shared<std::atomic<bool>>(false);
    delay("group", "", "succeeded " + appLink + " (", delayed);
    auto r = run({"app", "group"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(delayed->load());
    EXPECT_EQ(outDirs(), (std::vector<std::string>{"linux-amd64-gcc/app/bin", "linux-amd64-gcc/lib/archive"}));
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a")), "lib\n");
}

TEST_F(NeededTest, ENGINE008_S01_ANewSaltRunsEveryJobOfTheBuildAgain) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto r = run({"app"}, false, "2026-11");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "job"), (std::vector<std::string>{appLink, libCompile}));
}

TEST_F(NeededTest, ENGINE008_S02_TheSameSaltHitsTheArtifactsOfTheEarlierSaltedBuild) {
    auto salted = run({"app"}, false, "2026-11");
    ASSERT_EQ(salted.exit_code, 0);
    auto r = run({"app"}, false, "2026-11");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    EXPECT_EQ(fingerprint(r, "app@linux-amd64-gcc"), fingerprint(salted, "app@linux-amd64-gcc"));
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE008_S03_ABuildWithoutTheSaltDoesntUseSaltedArtifacts) {
    auto before = run({"app"});
    ASSERT_EQ(run({"app"}, false, "2026-11").exit_code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    EXPECT_EQ(fingerprint(r, "app@linux-amd64-gcc"), fingerprint(before, "app@linux-amd64-gcc"));
    EXPECT_EQ(fingerprint(r, "lib@linux-amd64-gcc"), fingerprint(before, "lib@linux-amd64-gcc"));
}

TEST_F(NeededTest, ENGINE008_S05_SaltAndForceTogether) {
    ASSERT_EQ(run({"app"}, false, "2026-11").exit_code, 0);
    auto r = run({"app"}, true, "2026-11");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{appLink});
}

TEST_F(NeededTest, DSL008_S13_AJobOutputsAWholeDirectory) {
    // A tarball whose entries are below sdk/, unpacked by the test program
    // (sandbox/helper.hpp).
    {
        namespace tar = gopp::tar;
        auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
        auto tw = tar::NewWriter(buf);
        for (auto [name, text] : {std::pair{"sdk/", ""}, std::pair{"sdk/a.txt", "alpha\n"}, std::pair{"sdk/sub/", ""},
                                  std::pair{"sdk/sub/b.txt", "beta\n"}}) {
            tar::Header h;
            h.Name = gopp::string(name);
            h.Typeflag = std::string_view(name).ends_with('/') ? tar::TypeDir : tar::TypeReg;
            h.Mode = h.Typeflag == tar::TypeDir ? 0755 : 0644;
            h.Size = static_cast<gopp::int64>(std::strlen(text));
            ASSERT_FALSE(tw->WriteHeader(h));
            ASSERT_FALSE(gopp::io::WriteString(*tw, text).second);
        }
        ASSERT_FALSE(tw->Close());
        MkdirAll(Join(ws, "sdk"));
        WriteFile(Join(ws, "sdk/sdk.tar"), gopp::asStringView(buf->Bytes()));
    }
    jolt::testing::HelperOnPath();  // host jolttest
    write("build/rules/unpack.rules", R"(host sh
host jolttest

rule unpack {
  param tarball: path
  use host.jolttest
  use host.sh
  job {
    inputs  = [tarball]
    outputs = ["sdk/"]
    run     = ["${host.jolttest}", "__jolt-test", "untar", tarball, "${out}"]
  }
  job {
    inputs  = outputs("/")
    outputs = ["both.txt"]
    run     = ["${host.sh}", "-c", "read a < \"$0/a.txt\"; read b < \"$0/sub/b.txt\"; echo \"$a $b\" > ${out}/both.txt"] + outputs("/")
  }
  export out { files = outputs(".txt") }
  export sdk { files = outputs("/") }
}
)");
    write("build/rules/test.rules", std::string(rules).substr(std::string("host sh\n\n").size()));
    write("sdk/jolt.build", "task sdk {\n  use rule.unpack\n  unpack.tarball = \"sdk.tar\"\n}\n");
    auto r = run({"sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/sdk/out/both.txt")), "alpha beta\n");
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/sdk/sdk/sdk/sub/b.txt")), "beta\n");
    // From the cache, the same.
    auto again = run({"sdk"});
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_TRUE(jobsOf(again, "job").empty());
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/sdk/sdk/sdk/a.txt")), "alpha\n");
}

TEST_F(NeededTest, DSL008_AMissingOutputDirectoryFailsTheJob) {
    write("build/rules/nodir.rules", R"(rule nodir {
  use host.sh
  job {
    outputs = ["d/"]
    run     = ["${host.sh}", "-c", "true"]
  }
  export out { files = outputs("/") }
}
)");
    write("nodir/jolt.build", "task nodir {\n  use rule.nodir\n}\n");
    auto r = run({"nodir"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the declared output directory \"d/\" is missing"), std::string::npos) << errors(r);
}

TEST_F(NeededTest, ENGINE010_S02_TheJobsItReadsRunFirst) {
    auto r = run({"app@linux-amd64-gcc:app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const JobInfo* lib = nullptr;
    const JobInfo* app = nullptr;
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.name == libCompile) lib = &j;
        if (j.kind == "job" && j.name == appLink) app = &j;
    }
    ASSERT_TRUE(lib && app) << printed;
    EXPECT_LT(lib->finished, app->started);
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/app")));
}

TEST_F(NeededTest, ENGINE010_S03_ACachedJobSaysSo) {
    ASSERT_EQ(run({"app:app"}).exit_code, 0);
    auto r = run({"app:app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    EXPECT_NE(printed.find("found in the cache: " + appLink), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE007_ASingleJobRequestIsForced) {
    // app:app names the task instance app on the command line (ENGINE-007,
    // ENGINE-010): its job runs again, the jobs it reads don't.
    ASSERT_EQ(run({"app:app"}).exit_code, 0);
    auto r = run({"app:app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{appLink});
}

namespace {

struct Cleaned {
    int code;
    std::string out;
};

Cleaned clean(const std::string& ws, const std::string& cache, std::vector<std::string> requests, bool yes, bool terminal = false,
              bool confirm = false) {
    jolt::cli::CleanOptions o;
    o.requests = std::move(requests);
    o.yes = yes;
    o.cache_dir = cache;
    o.terminal = terminal;
    o.confirm = [confirm] { return confirm; };
    gopp::bytes::Buffer out, err;
    int code = jolt::cli::Clean(o, ws, out, err);
    return {code, out.String().str() + err.String().str()};
}

bool cached(const std::string& cache, const std::string& fp) { return Exists(Join(cache, "artifacts", fp.substr(0, 2), fp)); }

}  // namespace

TEST_F(NeededTest, ENGINE012_S01_OneTasksResultsAreRemoved) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    std::string appFp = fingerprint(b, "app@linux-amd64-gcc"), libFp = fingerprint(b, "lib@linux-amd64-gcc");
    auto c = clean(ws, cache, {"app"}, false);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(cached(cache, appFp));
    EXPECT_TRUE(cached(cache, libFp));
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/app")));
    EXPECT_NE(c.out.find("freed "), std::string::npos) << c.out;
}

TEST_F(NeededTest, ENGINE012_S02_TheNextBuildRebuildsOnlyWhatWasRemoved) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    ASSERT_EQ(clean(ws, cache, {"app"}, false).code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{appLink});
}

TEST_F(NeededTest, ENGINE012_S03_EverythingIsRemovedAfterConfirmation) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    auto c = clean(ws, cache, {}, false, /*terminal=*/true, /*confirm=*/true);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_FALSE(cached(cache, fingerprint(b, "lib@linux-amd64-gcc")));
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out")));
    EXPECT_NE(c.out.find("freed "), std::string::npos) << c.out;
}

TEST_F(NeededTest, ENGINE012_S04_WithoutATerminalRemovingEverythingNeedsYes) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    auto c = clean(ws, cache, {}, false, /*terminal=*/false);
    EXPECT_EQ(c.code, 2);
    EXPECT_TRUE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out")));
}

TEST_F(NeededTest, ENGINE012_S06_YesRemovesEverythingWithoutAsking) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    auto c = clean(ws, cache, {}, /*yes=*/true);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log")));
}

TEST_F(NeededTest, ENGINE012_S05_AnArtifactARunningBuildHoldsIsKept) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    std::string libFp = fingerprint(b, "lib@linux-amd64-gcc");
    {
        auto lc = jolt::cache::LocalCache::Open(cache);
        std::get<std::unique_ptr<jolt::cache::LocalCache>>(lc)->Hold(libFp, "other-build");
    }
    auto c = clean(ws, cache, {}, true);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_TRUE(cached(cache, libFp));
    EXPECT_FALSE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_NE(c.out.find("kept " + libFp), std::string::npos) << c.out;
}

TEST_F(NeededTest, ENGINE012_S09_StagingDirectoriesLeftByKilledBuildsAreRemoved) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    // Another build is running a job, whose staging directory it holds.
    auto lc = jolt::cache::LocalCache::Open(cache);
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(lc)) << std::get<std::string>(lc);
    const std::string running = Join(cache, "jobs", "fedcba9876543210-fedcba9876543210");
    auto made = std::get<std::unique_ptr<jolt::cache::LocalCache>>(lc)->NewStage(running, {"out", "tmp"});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::Stage>>(made)) << std::get<std::string>(made);
    WriteFile(Join(running, "out", "app.o"), "running\n");
    // A build killed while a job of lib was staged left its staging
    // directory, held by no process.
    const std::string left = Join(cache, "jobs", "0123456789abcdef-0123456789abcdef");
    WriteFile(Join(left, "out", "lib.o"), std::string(3000, 'x'));
    auto c = clean(ws, cache, {"app"}, false);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(Exists(left));
    EXPECT_EQ(ReadFile(Join(running, "out", "app.o")), "running\n");
    EXPECT_EQ(c.out.find("freed 0 B"), std::string::npos) << c.out;
}

namespace {

std::vector<std::string> logDirs(const std::string& ws) {
    std::vector<std::string> out;
    for (const auto& name : ReadDirNames(Join(ws, ".jolt/log"))) {
        if (IsDir(Join(ws, ".jolt/log", name))) out.push_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string slurp(const std::string& p) {
    return ReadFile(p);
}

}  // namespace

TEST_F(NeededTest, ENGINE006_S12_TheVerboseLevelShowsTheJobsThatDontExecuteCommands) {
    verbosity = 1;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("succeeded parse lib/jolt.build ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded instantiate lib@linux-amd64-gcc ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded lookup " + appLink + ": miss ("), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S13_TheDefaultLevelDoesntShowThem) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed.find(" parse "), std::string::npos) << printed;
    EXPECT_EQ(printed.find(" lookup "), std::string::npos) << printed;
    EXPECT_EQ(printed.find("instantiate"), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S14_TheDebugLevelShowsFingerprintsAndLookupResults) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("lookup " + appLink + ": fingerprint " + fingerprint(r, "app@linux-amd64-gcc") + ": hit"), std::string::npos) << printed;
}

namespace {

// A library whose compile of a.cpp reads a.h and b.h (ENGINE-006 S14, S26).
const char* hdrBuild = "task hdr {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\", \"b.h\"]\n}\n";
const char* hdrA = "#pragma once\nint a();\n";
const char* hdrB = "#pragma once\nint b();\n";

// The hash that identifies the include record of that compile: a.h and
// b.h with their contents.
std::string hdrRecordId() {
    return jolt::ident::Hex(jolt::cache::IncludeRecordId(
        {jolt::ident::ReadHeader{"hdr/a.h", jolt::ident::HashBytes(hdrA)}, jolt::ident::ReadHeader{"hdr/b.h", jolt::ident::HashBytes(hdrB)}}));
}

}  // namespace

TEST_F(NeededTest, ENGINE006_S14_ForACompileThatHitTheIncludeRecordThatMatched) {
    write("hdr/jolt.build", hdrBuild);
    write("hdr/a.h", hdrA);
    write("hdr/b.h", hdrB);
    write("hdr/a.cpp", "#include \"a.h\"\n#include \"b.h\"\nint a() { return b(); }\n");
    ASSERT_EQ(run({"hdr"}).exit_code, 0) << printed;
    verbosity = 2;
    auto r = run({"hdr"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::smatch m;
    ASSERT_TRUE(std::regex_search(printed, m, std::regex("lookup (hdr@linux-amd64-gcc cxx\\.compile [^:\\n]+): fingerprint ([0-9a-f]{64}): hit\\n")))
        << printed;
    const std::string compile = m[1];
    EXPECT_NE(printed.find("lookup " + compile + ": include record " + hdrRecordId() + " matched: 2 headers\n"), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S26_JoltLogNamesACompilesMatchedIncludeRecordWithoutListingItsHeaders) {
    write("hdr/jolt.build", "task hdr {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"a.h\", \"b.h\", \"c.h\"]\n}\n");
    write("hdr/a.h", hdrA);
    write("hdr/b.h", hdrB);
    write("hdr/c.h", "#pragma once\nint c();\n");
    write("hdr/a.cpp", "#include \"a.h\"\n#include \"b.h\"\nint a() { return b(); }\n");
    // Through the command line, whose jolt inspect shows the records of
    // the default local cache: a salt of its own makes the compile run once.
    std::string salt = std::format("s26-{}-{}", gopp::os::Getpid(), gopp::time::Now().UnixNano());
    auto cli = [&](std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return std::pair<int, std::string>{code, out.String().str() + err.String().str()};
    };
    auto [first, firstOut] = cli({"build", "--salt", salt, "hdr"});
    ASSERT_EQ(first, 0) << firstOut;
    // The build kept the compile's fingerprint under a key that counts every
    // candidate header (IDENT-004 rule 2), and a lookup that uses a kept
    // fingerprint reads no include record (rule 4). A header that a.cpp
    // doesn't include changes: another key, the same include record.
    write("hdr/c.h", "#pragma once\nint c();\nint c2();\n");
    auto [again, againOut] = cli({"build", "--salt", salt, "hdr"});
    ASSERT_EQ(again, 0) << againOut;
    std::string id = slurp(Join(ws, ".jolt/log/latest"));
    id.erase(id.find_last_not_of('\n') + 1);
    std::string log = slurp(Join(ws, ".jolt/log", id, "jolt.log"));
    std::smatch m;
    ASSERT_TRUE(std::regex_search(log, m, std::regex("lookup (hdr@linux-amd64-gcc cxx\\.compile [^:\\n]+): fingerprint [0-9a-f]{64}: hit\\n"))) << log;
    const std::string compile = m[1];
    EXPECT_NE(log.find("lookup " + compile + ": no fingerprint is kept under its key\n"), std::string::npos) << log;
    EXPECT_NE(log.find("lookup " + compile + ": include record " + hdrRecordId() + " matched: 2 headers\n"), std::string::npos) << log;
    std::istringstream lines(log);
    for (std::string line; std::getline(lines, line);) {
        if (!line.starts_with("lookup " + compile)) continue;
        EXPECT_EQ(line.find("a.h"), std::string::npos) << line;
        EXPECT_EQ(line.find("b.h"), std::string::npos) << line;
    }
    // jolt inspect -vv shows them (ENGINE-009).
    auto [code, text] = cli({"inspect", "-vv", "-s", salt, "hdr"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("read            hdr/a.h " + jolt::ident::Hex(jolt::ident::HashBytes(hdrA))), std::string::npos) << text;
    EXPECT_NE(text.find("read            hdr/b.h " + jolt::ident::Hex(jolt::ident::HashBytes(hdrB))), std::string::npos) << text;
}

TEST_F(NeededTest, ENGINE006_S15_TheDebugLevelShowsCommandsAndTheirSandbox) {
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto at = printed.find("run " + appLink + "\ncommand: ");
    ASSERT_NE(at, std::string::npos) << printed;
    EXPECT_LT(at, printed.find("succeeded " + appLink)) << printed;
    std::string block = printed.substr(at, printed.find("succeeded " + appLink) - at);
    EXPECT_NE(block.find("working directory: " + Join(ws, "app")), std::string::npos) << block;
    EXPECT_NE(block.find("\nenvironment:\n  PATH="), std::string::npos) << block;
    EXPECT_NE(block.find("\nreads:"), std::string::npos) << block;
    EXPECT_NE(block.find("\nwrites:"), std::string::npos) << block;
}

TEST_F(NeededTest, ENGINE006_S16_JoltLogAlwaysHasTheDebugLevel) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed.find("fingerprint "), std::string::npos) << printed;
    std::string id = slurp(Join(ws, ".jolt/log/latest"));
    id.erase(id.find_last_not_of('\n') + 1);
    std::string log = slurp(Join(ws, ".jolt/log", id, "jolt.log"));
    EXPECT_NE(log.find("lookup " + appLink + ": fingerprint "), std::string::npos) << log;
    EXPECT_NE(log.find("run " + appLink + "\ncommand: "), std::string::npos) << log;
    EXPECT_NE(log.find("succeeded " + appLink), std::string::npos) << log;
}

TEST_F(NeededTest, ENGINE006_S39_AJobsNameShowsOnlyTheParametersBoundToValuesOtherThanTheirDefault) {
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param opt: int = 2\n  use rule.compile\n}\n");
    auto r = run({"lib:debug=true,opt=2"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib:debug=true@linux-amd64-gcc job lib.a ("), std::string::npos) << printed;
    std::string id = slurp(Join(ws, ".jolt/log/latest"));
    id.erase(id.find_last_not_of('\n') + 1);
    std::string log = slurp(Join(ws, ".jolt/log", id, "jolt.log"));
    EXPECT_NE(log.find("lib:debug=true@linux-amd64-gcc job lib.a"), std::string::npos) << log;
    // The request job is named after the request as the user typed it; no
    // other line, of the output or of jolt.log, names opt=2.
    EXPECT_NE(log.find("request lib:debug=true,opt=2"), std::string::npos) << log;
    auto others = [](const std::string& text) {
        std::string rest;
        for (std::size_t at = 0; at < text.size();) {
            std::size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            std::string line = text.substr(at, end - at);
            if (line.find("request lib:debug=true,opt=2") == std::string::npos) rest += line + "\n";
            at = end + 1;
        }
        return rest;
    };
    EXPECT_EQ(others(printed).find("opt=2"), std::string::npos) << printed;
    EXPECT_EQ(others(log).find("opt=2"), std::string::npos) << log;
}

TEST_F(NeededTest, ENGINE006_S40_TwoInstancesOfATaskKeepTheirJobLogsApart) {
    write("tool/jolt.build", "task tool {\n  requires = [lib { debug = true }]\n  use rule.link\n}\n");
    auto r = run({"app", "tool"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto dirs = logDirs(ws);
    ASSERT_EQ(dirs.size(), 1u);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/log", dirs[0], "linux-amd64-gcc/lib/job-lib.a.log")));
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/log", dirs[0], "linux-amd64-gcc/lib+debug=true/job-lib.a.log")));
}

// ---- jolt build -d (DSL-004)

TEST_F(NeededTest, DSL004_S15_AValueFromDGivesTheSameTaskInstanceAndFingerprintsAsABinding) {
    auto first = run({"lib:debug=true"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    defaults = {{"--default lib:debug=true", "lib:debug=true"}};
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobsOf(r, "job").empty()) << printed;
    EXPECT_FALSE(fingerprint(first, "lib:debug=true@linux-amd64-gcc").empty());
    EXPECT_EQ(fingerprint(r, "lib:debug=true@linux-amd64-gcc"), fingerprint(first, "lib:debug=true@linux-amd64-gcc"));
}

TEST_F(NeededTest, DSL004_S17_AValueFromDIsShownWhereValuesOtherThanTheDefaultAre) {
    defaults = {{"-d lib:debug=true", "lib:debug=true"}};
    auto r = run({"lib:name=x"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsDir(Join(ws, ".jolt/out/linux-amd64-gcc/lib+debug=true+name=x/archive")));
    EXPECT_NE(printed.find("succeeded lib:debug=true,name=x@linux-amd64-gcc job lib.a ("), std::string::npos) << printed;
}

TEST_F(NeededTest, DSL004_S24_TheJobThatChecksDIsNamedAfterTheOptions) {
    write("net/jolt.build", "task net {\n  param opt: int = 0\n  use rule.compile\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib, net]\n  use rule.link\n}\n");
    defaults = {{"-d lib:debug=true", "lib:debug=true"}, {"-d net:opt=2", "net:opt=2"}};
    verbosity = 1;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded check -d lib:debug=true,net:opt=2 ("), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S08_ABuildsLogsAreKeptUnderJoltLog) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto dirs = logDirs(ws);
    ASSERT_EQ(dirs.size(), 1u);
    EXPECT_EQ(dirs[0].size(), 16u) << dirs[0];  // YYYYMMDDTHHMMSSZ
    EXPECT_EQ(slurp(Join(ws, ".jolt/log/latest")), dirs[0] + "\n");
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/log", dirs[0], "linux-amd64-gcc/app/job-app.log")));
}

TEST_F(NeededTest, ENGINE006_S09_TwoBuildsInTheSameSecondGetSeparateLogDirectories) {
    // Builds a second apart can't be forced; pre-create every name of the
    // next few seconds, so the build has to take the next free -N.
    gopp::int64 now = gopp::time::Now().Unix();
    for (int k = 0; k < 5; ++k) {
        gopp::string stamp = gopp::time::Unix(now + k, 0).UTC().Format("20060102T150405Z");
        MkdirAll(Join(ws, ".jolt/log", stamp));
    }
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string id = slurp(Join(ws, ".jolt/log/latest"));
    EXPECT_NE(id.find("-2"), std::string::npos) << id;
}

TEST_F(NeededTest, ENGINE006_S10_OnlyThe10MostRecentBuildsLogsAreKept) {
    for (int k = 0; k < 10; ++k) MkdirAll(Join(ws, ".jolt/log", std::format("20200101T0000{:02}Z", k)));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto dirs = logDirs(ws);
    EXPECT_EQ(dirs.size(), 10u);
    EXPECT_EQ(std::find(dirs.begin(), dirs.end(), "20200101T000000Z"), dirs.end());
    EXPECT_NE(std::find(dirs.begin(), dirs.end(), "20200101T000001Z"), dirs.end());
}

namespace {

std::string cliBuild(const std::string& ws, std::size_t columns) {
    gopp::bytes::Buffer out, err;
    // The command line uses the default local cache: a salt of its own makes
    // the jobs run.
    std::string salt = std::format("status-{}-{}-{}", gopp::os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name(), gopp::time::Now().Unix());
    jolt::cli::Main({"build", "--salt", salt, "app"}, ws, out, err, columns);
    return out.String().str();
}

}  // namespace

TEST_F(NeededTest, ENGINE006_S05_ATerminalGetsAStatusLine) {
    std::string out = cliBuild(ws, 80);
    EXPECT_NE(out.find("\x1b[?2026h"), std::string::npos) << out;  // frames in synchronized output
    EXPECT_NE(out.find(" succeeded, "), std::string::npos) << out;
    EXPECT_NE(out.find(" cached, "), std::string::npos) << out;
    EXPECT_NE(out.find("succeeded " + appLink), std::string::npos) << out;
}

TEST_F(NeededTest, ENGINE006_S06_OutputThatIsntATerminalHasNoStatusLineAndNoEscapeCodes) {
    std::string out = cliBuild(ws, 0);
    EXPECT_EQ(out.find('\x1b'), std::string::npos) << out;
    EXPECT_EQ(out.find(" waiting, "), std::string::npos) << out;
    EXPECT_NE(out.find("succeeded " + appLink), std::string::npos) << out;
}

TEST_F(NeededTest, ENGINE006_AJobWaitingForCpusIsWaitingNotRunning) {
    // Three independent jobs that keep a CPU busy, on one CPU: one runs at a time
    // (ENGINE-005), and the others are ready, so waiting (ENGINE-003).
    write("build/rules/test.rules", std::string(rules) +
                                        "\nrule slow {\n  use host.sh\n  job {\n    outputs = [\"x\"]\n    run     = [\"${host.sh}\", \"-c\", \"i=0; while [ $i -lt 300000 ]; do i=$((i+1)); done; echo > ${out}/x\"]\n  }\n  export out { files = outputs(\"\") }\n}\n");
    write("s/jolt.build", "task s1 {\n  use rule.slow\n}\n\ntask s2 {\n  use rule.slow\n}\n\ntask s3 {\n  use rule.slow\n}\n");
    std::vector<BuildStatus> seen;
    gopp::sync::Mutex mu;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"s1", "s2", "s3"};
    o.cache_dir = cache;
    o.salt = std::format("cpus-{}-{}", gopp::os::Getpid(), gopp::time::Now().Unix());
    o.cpus = 1;
    o.cpu_slots_dir = Join(Dir(ws), "slots");
    o.status = [&](const BuildStatus& s) {
        std::lock_guard lock(mu);
        seen.push_back(s);
    };
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    bool waited = false;
    for (const auto& s : seen) {
        EXPECT_LE(s.running, 1u);
        if (s.running == 1 && s.waiting >= 1) waited = true;
    }
    std::string all;
    for (const auto& s : seen) all += std::format("[{} run {} wait {} ok] ", s.running, s.waiting, s.succeeded);
    EXPECT_TRUE(waited) << all;
}

// Rule 14: a job whose commands succeeded and that gave its CPUs back is
// succeeded, not running, while it goes on (storing, uploading, recording
// its fingerprint): the next job runs on its CPU meanwhile, and the status
// line never counts more running jobs than there are CPUs. The first job to
// give its CPU back is held there (SessionOptions::cpus_given_back) until a
// status shows it succeeded and another job running.
TEST_F(NeededTest, ENGINE006_Rule14_AJobThatGaveItsCpusBackCountsAsSucceededNotRunning) {
    write("build/rules/test.rules", std::string(rules) +
                                        "\nrule slow {\n  use host.sh\n  job {\n    outputs = [\"x\"]\n    run     = [\"${host.sh}\", \"-c\", \"i=0; while [ $i -lt 300000 ]; do i=$((i+1)); done; echo > ${out}/x\"]\n  }\n  export out { files = outputs(\"\") }\n}\n");
    write("s/jolt.build", "task s1 {\n  use rule.slow\n}\n\ntask s2 {\n  use rule.slow\n}\n\ntask s3 {\n  use rule.slow\n}\n");
    std::vector<BuildStatus> seen;
    std::vector<BuildStatus> held;  // while the first job is held after giving its CPU back
    bool holding = false;
    bool shown = false;  // a status showed it succeeded and another job running
    std::string first;
    gopp::sync::Mutex mu;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"s1", "s2", "s3"};
    o.cache_dir = cache;
    o.salt = std::format("gave-back-{}-{}", gopp::os::Getpid(), gopp::time::Now().Unix());
    o.cpus = 1;
    o.cpu_slots_dir = Join(Dir(ws), "slots");
    o.status = [&](const BuildStatus& s) {
        std::lock_guard lock(mu);
        seen.push_back(s);
        if (!holding) return;
        held.push_back(s);
        if (s.succeeded >= 1 && s.running == 1 && s.longest != first) shown = true;
    };
    o.cpus_given_back = [&](const std::string& job, bool) {
        {
            std::lock_guard lock(mu);
            if (!first.empty()) return;
            first = job;
            holding = true;
        }
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;) {
            {
                std::lock_guard lock(mu);
                if (shown) break;
            }
            if (std::chrono::steady_clock::now() > deadline) break;
            gopp::time::Sleep(gopp::time::Millisecond * 20);
        }
        std::lock_guard lock(mu);
        holding = false;
    };
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string all;
    for (const auto& s : seen) all += std::format("[{} run {} wait {} ok {}] ", s.running, s.waiting, s.succeeded, s.longest);
    for (const auto& s : seen) EXPECT_LE(s.running, 1u) << all;
    EXPECT_FALSE(first.empty());
    EXPECT_TRUE(shown) << "while " << first << " was held after giving its CPU back: " << all;
    for (const auto& s : held) EXPECT_NE(s.longest, first) << "counted as running after giving its CPU back: " << all;
}

// The last line of the latest build's jolt.log.
static std::string lastLogLine(const std::string& ws) {
    std::istringstream latest(ReadFile(Join(ws, ".jolt/log/latest")));
    std::string id;
    latest >> id;
    auto lines = ReadLines(Join(ws, ".jolt/log", id, "jolt.log"));
    return lines.empty() ? std::string() : lines.back();
}

TEST_F(NeededTest, ENGINE006_S17_ABuildThatExecutedAJobEndsWithItsTotalTime) {
    started = std::chrono::steady_clock::now() - std::chrono::milliseconds(80400);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // 80.4 s before the build, and the build's own time, a fraction of a
    // second, or up to half a minute on a loaded machine.
    EXPECT_TRUE(std::regex_match(r.summary, std::regex("build succeeded in 1 min ([2-4][0-9]|50) s"))) << r.summary;
    EXPECT_EQ(lastLogLine(ws), r.summary);
}

TEST_F(NeededTest, ENGINE006_S18_ABuildOfCacheHitsPrintsNoTotalTime) {
    ASSERT_EQ(run({"app"}).exit_code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(r.summary, "");
    EXPECT_EQ(printed.find("build succeeded in"), std::string::npos) << printed;
    EXPECT_EQ(lastLogLine(ws).find("build succeeded in"), std::string::npos);
}

TEST_F(NeededTest, ENGINE006_S19_AFailedBuildsSummaryHasTheTotalTime) {
    write("build/rules/fail.rules", R"(rule fail {
  use host.sh
  job {
    outputs = ["x"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  export archive { files = outputs("") }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.fail\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 1);
    EXPECT_TRUE(std::regex_match(r.summary, std::regex("build failed in [0-9.]+ s: [0-9]+ succeeded, 1 failed, [0-9]+ cancelled"))) << r.summary;
    EXPECT_EQ(lastLogLine(ws), r.summary);
}

TEST_F(NeededTest, ENGINE006_S20_AFailedBuildInWhichNoJobExecutedHasNoTotalTime) {
    write("lib/jolt.build", "task lib {\n  use rule.compile\n  x = config.board\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 1);
    EXPECT_TRUE(std::regex_match(r.summary, std::regex("build failed: [0-9]+ succeeded, [0-9]+ failed, [0-9]+ cancelled"))) << r.summary;
}

// ---- checking the local cache's files once (CACHE-001), dependency
// artifacts as read-only views (SANDBOX-001, ADR-0020), and naming the
// client's work (ENGINE-006)

namespace {

// The bytes this process has read with read system calls (/proc/self/io).
// Reads through io_uring, which go++'s file calls use where the fiber's
// processor has other fibers to run, aren't counted: see Reads.
[[maybe_unused]] std::uint64_t bytesRead() {
    std::istringstream in(ReadFile("/proc/self/io"));
    std::string key;
    std::uint64_t value = 0;
    while (in >> key >> value) {
        if (key == "rchar:") return value;
    }
    return 0;
}

// lib's archive is 16 MiB; app's job reads it as an input without reading
// its content.
const char* bigRules = R"(rule big {
  use host.sh
  job {
    outputs = ["big.a"]
    run     = ["${host.sh}", "-c", "s=0123456789abcdef; i=0; while [ $i -lt 20 ]; do s=$s$s; i=$((i+1)); done; printf %s \"$s\" > ${out}/big.a"]
  }
  export archive { files = outputs(".a") }
}

rule seen {
  use host.sh
  job {
    inputs  = deps.archive.files
    outputs = ["app"]
    run     = ["${host.sh}", "-c", "for f in \"$0\" \"$@\"; do [ -f \"$f\" ] || exit 3; done; echo app > ${out}/app"] + deps.archive.files
  }
  export bin { files = outputs("app") }
}

rule tamper {
  use host.sh
  job {
    inputs  = deps.archive.files
    outputs = ["app"]
    run     = ["${host.sh}", "-c", "echo x >> \"$0\" && echo app > ${out}/app"] + deps.archive.files
  }
  export bin { files = outputs("app") }
}
)";

// The reads of the files of a directory, however they are made: inotify's
// IN_ACCESS events, which read(2) and io_uring's reads both raise (only
// for the directory's own files: for a file below a subdirectory, the
// subdirectory needs a watch of its own).
#if !defined(_WIN32)
class Reads {
public:
    explicit Reads(const std::string& dir) {
        auto [fd, err] = gopp::unix::InotifyInit1(gopp::unix::IN_CLOEXEC_ | gopp::unix::IN_NONBLOCK_);
        if (err) {
            ADD_FAILURE() << "inotify: " << err.Error().view();
            return;
        }
        fd_ = fd;
        if (auto [wd, werr] = gopp::unix::InotifyAddWatch(fd_, dir, gopp::unix::IN_ACCESS_); werr) ADD_FAILURE() << dir << ": " << werr.Error().view();
    }
    ~Reads() {
        if (fd_ >= 0) (void)gopp::unix::Close(fd_);
    }
    Reads(const Reads&) = delete;
    Reads& operator=(const Reads&) = delete;

    // The names of the files read since the last call, each once.
    std::set<std::string> Since() {
        std::set<std::string> out;
        std::array<gopp::byte, 4096> buf;
        for (;;) {
            auto [n, err] = gopp::unix::Read(fd_, buf);
            if (err || n <= 0) return out;
            for (int k = 0; k + gopp::unix::SizeofInotifyEvent <= n;) {
                gopp::unix::InotifyEvent e;
                std::memcpy(&e, buf.data() + k, sizeof e);
                const char* name = reinterpret_cast<const char*>(buf.data() + k + gopp::unix::SizeofInotifyEvent);
                // A file of the directory; listing the directory (no name)
                // or one below it (IN_ISDIR_) reads no file.
                if ((e.Mask & gopp::unix::IN_ACCESS_) && !(e.Mask & gopp::unix::IN_ISDIR_) && e.Len > 0) {
                    out.insert(std::string(name, strnlen(name, e.Len)));
                }
                k += gopp::unix::SizeofInotifyEvent + static_cast<int>(e.Len);
            }
        }
    }

private:
    int fd_ = -1;
};
#endif

}  // namespace

TEST_F(NeededTest, CACHE001_S11_StagingAnUnchangedArtifactAgainReadsNoneOfItsFiles) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    write("build/rules/big.rules", bigRules);
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.big\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.seen\n}\n");
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string fp = fingerprint(first, "lib@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const std::string files = Join(cache, "artifacts", fp.substr(0, 2), fp, "files");
    ASSERT_TRUE(Exists(Join(files, "big.a")));
    // app's job again, staged with lib's unchanged artifact.
    Reads reads(files);
    reads.Since();
    const std::uint64_t before = bytesRead();
    auto r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + appLink), std::string::npos) << printed;
    EXPECT_LT(bytesRead() - before, std::uint64_t(4) << 20);
    const auto read = reads.Since();
    EXPECT_TRUE(read.empty()) << "read again: " << *read.begin();
#endif
}

TEST_F(NeededTest, CACHE001_S12_AStagedFileChangedInPlaceIsFoundTheNextTimeItIsStaged) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string fp = fingerprint(first, "lib@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const std::string lib = Join(cache, "artifacts", fp.substr(0, 2), fp, "files", "lib.a");
    ASSERT_EQ(read(lib), "lib\n");
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    {
        // Changed in place: the same inode, its first bytes overwritten,
        // once it is given the write permission it hasn't (CACHE-001 rule 17).
        EXPECT_EQ(Perm(lib) & 0222, 0u);
        ASSERT_TRUE(Chmod(lib, 0644));
        auto [f, err] = gopp::os::OpenFile(lib, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err.Error().view();
        f->WriteAt(gopp::as_bytes(std::string_view("LIB")), 0);
        f->Close();
    }
    auto r = run({"app"}, /*force=*/true);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE((printed + errors(r)).find(fp), std::string::npos) << printed << errors(r);
    EXPECT_NE((printed + errors(r)).find("corrupt"), std::string::npos) << printed << errors(r);
    EXPECT_FALSE(Exists(Join(cache, "artifacts", fp.substr(0, 2), fp)));
}

// ---- how a requested artifact's files are placed in .jolt/out: a clone, a
// read-only hard link to the local cache's file, or a copy (ENGINE-004
// rule 15, CACHE-001 rules 11 and 17)

namespace {

// app's job copies its executable tool.sh to its bin artifact's app.
const char* exeRules = R"(host jolttest

rule exe {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["app"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/app"]
  }
  export bin { files = outputs("app") }
}
)";

struct Inode {
    std::uint64_t dev = 0, ino = 0, nlink = 0;
    unsigned perm = 0;
};

#if !defined(_WIN32)
std::optional<Inode> inodeOf(const std::string& p) {
    gopp::syscall::Stat_t st;
    if (gopp::syscall::Stat(p, &st)) return std::nullopt;
    return Inode{static_cast<std::uint64_t>(st.Dev), static_cast<std::uint64_t>(st.Ino), static_cast<std::uint64_t>(st.Nlink), st.Mode & 07777u};
}

// Whether dir's file system clones files (FICLONE): a reflink of a file of
// its own.
bool clones(const std::string& dir) {
    MkdirAll(dir);
    const std::string a = Join(dir, ".clone-a"), b = Join(dir, ".clone-b");
    WriteFile(a, "x");
    bool ok = false;
    {
        auto [in, err] = gopp::os::Open(a);
        auto [out, cerr] = gopp::os::Create(b);
        if (!err && !cerr) ok = !gopp::unix::IoctlFileClone(static_cast<int>(out->Fd()), static_cast<int>(in->Fd()));
        if (!err) (void)in->Close();
        if (!cerr) (void)out->Close();
    }
    Remove(a);
    Remove(b);
    return ok;
}
#endif

class PlaceTest : public NeededTest {
protected:
    const std::string placed = ".jolt/out/linux-amd64-gcc/app/bin/app";

    void SetUp() override {
        NeededTest::SetUp();
        if (IsSkipped()) return;
        HelperOnPath();  // host jolttest
        write("build/rules/test.rules", exeRules);
        write("app/jolt.build", "task app {\n  use rule.exe { src = \"tool.sh\" }\n}\n");
        ASSERT_TRUE(WriteFile(Join(ws, "app/tool.sh"), "#!/bin/sh\necho tool\n", 0755));
    }
    // The file of app's bin artifact in the local cache, after a build r.
    std::string cached(const SessionResult& r) {
        const std::string fp = fingerprint(r, "app@linux-amd64-gcc");
        return fp.size() == 64 ? Join(cache, "artifacts", fp.substr(0, 2), fp, "files", "app") : std::string();
    }
};

}  // namespace

TEST_F(PlaceTest, ENGINE004_S14_ARequestedArtifactsFilesAreHardLinksWhereTheFileSystemCantCloneThem) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    if (clones(Dir(ws))) GTEST_SKIP() << Dir(ws) << "'s file system clones files";
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobsOf(r, "job").empty());
    auto out = inodeOf(Join(ws, placed));
    auto in = inodeOf(cached(r));
    ASSERT_TRUE(out && in);
    if (out->dev != in->dev) GTEST_SKIP() << "the workspace and the local cache are on two file systems";
    EXPECT_EQ(out->ino, in->ino);
    EXPECT_EQ(out->perm & 0222, 0u) << std::oct << out->perm;
    EXPECT_NE(out->perm & 0100, 0u) << std::oct << out->perm;
    EXPECT_EQ(read(Join(ws, placed)), "#!/bin/sh\necho tool\n");
#endif
}

TEST_F(PlaceTest, ENGINE004_S15_ARequestedArtifactsFilesAreClonesWhereTheFileSystemSupportsReflinks) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    // A file system that clones files: JOLT_TEST_REFLINK_DIR's, or the
    // tests' own if it does (Btrfs, XFS).
    std::string base(gopp::os::Getenv("JOLT_TEST_REFLINK_DIR").view());
    if (base.empty()) base = Dir(ws);
    else base = Join(base, "jolt-place-" + std::to_string(gopp::os::Getpid()));
    if (!clones(base)) GTEST_SKIP() << "no file system that clones files (FICLONE): " << base << "'s can't; set JOLT_TEST_REFLINK_DIR to a directory on Btrfs or XFS";
    if (base != Dir(ws)) {
        RemoveAll(Join(base, "ws"));
        ASSERT_EQ(gopp::os::Rename(ws, Join(base, "ws")), nullptr);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
    }
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto out = inodeOf(Join(ws, placed));
    auto in = inodeOf(cached(r));
    ASSERT_TRUE(out && in);
    EXPECT_NE(out->ino, in->ino);
    EXPECT_EQ(in->nlink, 1u);
    EXPECT_NE(out->perm & 0100, 0u) << std::oct << out->perm;
    EXPECT_EQ(read(Join(ws, placed)), "#!/bin/sh\necho tool\n");
#endif
}

TEST_F(PlaceTest, ENGINE004_S16_ARequestedArtifactsFilesAreCopiesWhereTheLocalCacheIsOnAnotherFileSystem) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    // The local cache in the temporary directory (a tmpfs here), the
    // workspace in the home directory.
    cache = Join(TempDir(), "jolt-place-cache-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(cache);
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto out = inodeOf(Join(ws, placed));
    auto in = inodeOf(cached(r));
    RemoveAll(cache);
    ASSERT_TRUE(out && in);
    if (out->dev == in->dev) GTEST_SKIP() << TempDir() << " and " << ws << " are on one file system";
    EXPECT_NE(out->ino, in->ino);
    EXPECT_NE(out->perm & 0100, 0u) << std::oct << out->perm;
    EXPECT_EQ(read(Join(ws, placed)), "#!/bin/sh\necho tool\n");
#endif
}

TEST_F(PlaceTest, ENGINE004_S17_WritingToAHardLinkedFileOfJoltOutMakesTheNextBuildBuildItAgain) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    if (clones(Dir(ws))) GTEST_SKIP() << Dir(ws) << "'s file system clones files";
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string fp = fingerprint(first, "app@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    auto out = inodeOf(Join(ws, placed));
    auto in = inodeOf(cached(first));
    ASSERT_TRUE(out && in);
    if (out->dev != in->dev) GTEST_SKIP() << "the workspace and the local cache are on two file systems";
    ASSERT_EQ(out->ino, in->ino);
    // The user gives the file write permission and appends a byte to it.
    gopp::time::Sleep(20 * gopp::time::Millisecond);
    ASSERT_TRUE(Chmod(Join(ws, placed), 0755));
    ASSERT_TRUE(AppendFile(Join(ws, placed), "x"));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("warning: "), std::string::npos) << printed;
    EXPECT_NE(printed.find(fp), std::string::npos) << printed;
    EXPECT_NE(printed.find("corrupt"), std::string::npos) << printed;
    EXPECT_EQ(jobsOf(r, "job"), std::vector<std::string>{"app@linux-amd64-gcc job app"});
    EXPECT_EQ(read(Join(ws, placed)), "#!/bin/sh\necho tool\n");
#endif
}

TEST_F(NeededTest, CACHE001_S17_AnArtifactsFilesHaveNoWritePermissionAndPlacingThemByHardLinkDoesntHashThemAgain) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    if (clones(Dir(ws))) GTEST_SKIP() << Dir(ws) << "'s file system clones files";
    auto first = run({"lib"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string fp = fingerprint(first, "lib@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const std::string files = Join(cache, "artifacts", fp.substr(0, 2), fp, "files");
    auto out = inodeOf(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a"));
    auto in = inodeOf(Join(files, "lib.a"));
    ASSERT_TRUE(out && in);
    if (out->dev != in->dev) GTEST_SKIP() << "the workspace and the local cache are on two file systems";
    Reads reads(files);
    reads.Since();
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jobsOf(r, "job").empty());
    const auto read = reads.Since();
    EXPECT_TRUE(read.empty()) << "read again: " << *read.begin();
    for (const auto& f : WalkTree(files)) {
        EXPECT_EQ(Perm(Join(files, f)) & 0222, 0u) << f << " " << std::oct << Perm(Join(files, f));
    }
    EXPECT_EQ(inodeOf(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/lib.a"))->ino, in->ino);
#endif
}

TEST_F(NeededTest, SANDBOX001_S16_AJobCantChangeADependencyArtifact) {
    write("build/rules/big.rules", bigRules);
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.tamper\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    // Its files have no write permission (CACHE-001 rule 17), and their
    // directory is mounted read-only: either refuses the write.
    EXPECT_TRUE(printed.find("Read-only file system") != std::string::npos || printed.find("Permission denied") != std::string::npos) << printed;
    std::string fp;
    for (const auto& i : r.instances) {
        if (i.name == "lib@linux-amd64-gcc" && !i.fingerprints.empty()) fp = i.fingerprints[0];
    }
    ASSERT_EQ(fp.size(), 64u);
    EXPECT_EQ(read(Join(cache, "artifacts", fp.substr(0, 2), fp, "files", "lib.a")), "lib\n");
}

TEST_F(NeededTest, SANDBOX001_S17_ALargeDependencyArtifactIsStagedWithoutAFilePerJob) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inotify, inode numbers, reflinks (docs/windows-port.md)";
#else
    std::string outputs;
    std::string make = "i=0; while [ $i -lt 2000 ]; do echo $i > ${out}/f$i.a; i=$((i+1)); done";
    for (int k = 0; k < 2000; ++k) outputs += std::format("{}\"f{}.a\"", k ? ", " : "", k);
    write("build/rules/big.rules", bigRules);
    write("build/rules/many.rules", std::format(R"(rule many {{
  use host.sh
  job {{
    outputs = [{}]
    run     = ["${{host.sh}}", "-c", "{}"]
  }}
  export archive {{ files = outputs(".a") }}
}}
)",
                                                 outputs, make));
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.many\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.seen\n}\n");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed.substr(0, 4000);
    const std::string fp = fingerprint(r, "lib@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const std::string files = Join(cache, "artifacts", fp.substr(0, 2), fp, "files");
    // The job read the cache's directory of lib's files, shown where it
    // reads them, rather than links of its own.
    auto at = printed.find("run " + appLink + "\ncommand: ");
    ASSERT_NE(at, std::string::npos);
    std::string block = printed.substr(at, printed.find("succeeded " + appLink) - at);
    EXPECT_NE(block.find("\n  " + files + "\n"), std::string::npos) << block.substr(0, 4000);
    EXPECT_EQ(block.find("\n  " + files + "/f"), std::string::npos);
    for (int k : {0, 999, 1999}) {
        auto [fi, err] = gopp::os::Stat(Join(files, std::format("f{}.a", k)));
        ASSERT_FALSE(err) << err.Error().view();
        EXPECT_EQ(static_cast<const gopp::syscall::Stat_t*>(fi->Sys())->Nlink, 1u);
    }
#endif
}

// Indexing the workspace is reported as the job index <workspace root>
// (ENGINE-006 rule 23): at the default level when it hashed a file, as the
// first build of a workspace does, before the jobs' lines and in jolt.log.
TEST_F(NeededTest, ENGINE006_IndexingTheWorkspaceIsReportedAsAJob) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::smatch m;
    ASSERT_TRUE(std::regex_search(printed, m, std::regex("(^|\n)succeeded index \\. \\([0-9]+\\.[0-9] s\\)\n"))) << printed;
    EXPECT_LT(static_cast<std::size_t>(m.position(0)), printed.find("succeeded " + libCompile)) << printed;
    EXPECT_EQ(printed.find("...\n"), std::string::npos) << printed;
    std::string id = slurp(Join(ws, ".jolt/log/latest"));
    id.erase(id.find_last_not_of('\n') + 1);
    EXPECT_NE(slurp(Join(ws, ".jolt/log", id, "jolt.log")).find("succeeded index . ("), std::string::npos);
    // Named relative to the current directory; at the verbose level it has
    // a line whether or not it hashed a file.
    cwd = Join(ws, "app");
    verbosity = 1;
    r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(std::regex_search(printed, std::regex("(^|\n)succeeded index \\.\\. \\([0-9.]+ s\\)\n"))) << printed;
}

TEST_F(NeededTest, ENGINE006_S24_StagingAJobForLongerThanASecondIsReportedAsAJob) {
    // Every stage takes at least no time: each is printed at the default level.
    stageAfter = std::chrono::milliseconds(0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::smatch m;
    ASSERT_TRUE(std::regex_search(printed, m, std::regex("(^|\n)succeeded stage app@linux-amd64-gcc job app \\([0-9]+\\.[0-9] s\\)\n"))) << printed;
    EXPECT_LT(static_cast<std::size_t>(m.position(0)), printed.find("succeeded " + appLink + " (")) << printed;
    EXPECT_EQ(printed.find("...\n"), std::string::npos) << printed;
    // A stage shorter than the threshold has a line at the verbose level
    // only.
    stageAfter = std::chrono::hours(1);
    r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed.find("stage "), std::string::npos) << printed;
    verbosity = 1;
    r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("succeeded stage " + appLink + " ("), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S25_AtTheVerboseLevelAJobsLineHasItsStagingTime) {
    verbosity = 1;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(std::regex_search(printed, std::regex("succeeded app@linux-amd64-gcc job app \\([0-9.]+ s, staged in [0-9.]+ s\\)\n"))) << printed;
    verbosity = 0;
    r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(std::regex_search(printed, std::regex("succeeded app@linux-amd64-gcc job app \\([0-9.]+ s\\)\n"))) << printed;
    EXPECT_EQ(printed.find("staged in"), std::string::npos) << printed;
}

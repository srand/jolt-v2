// End-to-end tests of which jobs a build looks up and runs, and where it
// places requested artifacts (ENGINE-004), with the local cache.
#include "cache/local.hpp"
#include "cli/clean.hpp"
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/io.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>

using namespace jolt::engine;
namespace fs = std::filesystem;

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
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("needed-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.compile\n}\n");
        write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.link\n}\n");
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
    int verbosity = 0;
    std::optional<std::chrono::milliseconds> activityAfter;  // ENGINE-006; 1 s if unset
    std::optional<std::chrono::steady_clock::time_point> started;  // when jolt build started, if not now
    SessionResult run(std::vector<std::string> requests, bool force = false, std::string salt = {}) {
        printed.clear();
        SessionOptions o;
        o.started = started;
        o.verbosity = verbosity;
        o.activity_after = activityAfter;
        o.force = force;
        o.salt = std::move(salt);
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
    void evict(const std::string& fp) { fs::remove_all(cache / "artifacts" / fp.substr(0, 2) / fp); }
    // The entries of .jolt/out, as paths relative to it, directories only.
    std::vector<std::string> outDirs() {
        std::vector<std::string> out;
        fs::path base = ws / ".jolt" / "out";
        for (auto it = fs::recursive_directory_iterator(base); it != fs::recursive_directory_iterator(); ++it) {
            if (it->is_directory() && it.depth() == 2) out.push_back(fs::relative(it->path(), base).generic_string());
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

const std::string libCompile = "lib:debug=false:name=@linux-amd64-gcc job lib.a";
const std::string appLink = "app@linux-amd64-gcc job app";

}  // namespace

TEST_F(NeededTest, ENGINE004_S01_EveryNeededJobRunsAndTheRequestedArtifactIsPlaced) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobsOf(r, "job"), (std::vector<std::string>{appLink, libCompile}));
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app/bin/app"), "lib\napp\n");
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
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app/bin/app"), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE004_S03_AHitPrunesTheJobsThatOnlyFeedIt) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0);
    evict(fingerprint(first, "lib:debug=false:name=@linux-amd64-gcc"));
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
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app/bin/app"), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE004_S08_TheOutputPathIncludesParametersBoundToNonDefaultValues) {
    ASSERT_EQ(run({"lib"}).exit_code, 0);
    EXPECT_TRUE(fs::is_regular_file(ws / ".jolt/out/linux-amd64-gcc/lib/archive/lib.a"));
    ASSERT_EQ(run({"lib:debug=false"}).exit_code, 0);
    EXPECT_TRUE(fs::is_regular_file(ws / ".jolt/out/linux-amd64-gcc/lib/archive/lib.a"));
    ASSERT_EQ(run({"lib:debug=true@linux-amd64-gcc"}).exit_code, 0);
    EXPECT_TRUE(fs::is_regular_file(ws / ".jolt/out/linux-amd64-gcc/lib+debug=true/archive/lib.a"));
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
    EXPECT_TRUE(fs::is_regular_file(ws / ".jolt/out/linux-amd64-gcc/lib+name=a%2Bb%2Fc_d/archive/lib.a"));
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
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app/bin/app"), "lib\napp\n");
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
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/app/bin/app"), "lib\napp\n");
}

TEST_F(NeededTest, ENGINE008_S03_ABuildWithoutTheSaltDoesntUseSaltedArtifacts) {
    auto before = run({"app"});
    ASSERT_EQ(run({"app"}, false, "2026-11").exit_code, 0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(jobsOf(r, "job").empty());
    EXPECT_EQ(fingerprint(r, "app@linux-amd64-gcc"), fingerprint(before, "app@linux-amd64-gcc"));
    EXPECT_EQ(fingerprint(r, "lib:debug=false:name=@linux-amd64-gcc"), fingerprint(before, "lib:debug=false:name=@linux-amd64-gcc"));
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
        fs::create_directories(ws / "sdk");
        std::ofstream(ws / "sdk/sdk.tar", std::ios::binary) << gopp::asStringView(buf->Bytes());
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
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/sdk/out/both.txt"), "alpha beta\n");
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/sdk/sdk/sdk/sub/b.txt"), "beta\n");
    // From the cache, the same.
    auto again = run({"sdk"});
    ASSERT_EQ(again.exit_code, 0) << errors(again);
    EXPECT_TRUE(jobsOf(again, "job").empty());
    EXPECT_EQ(read(ws / ".jolt/out/linux-amd64-gcc/sdk/sdk/sdk/a.txt"), "alpha\n");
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
    EXPECT_FALSE(fs::exists(ws / ".jolt/out/linux-amd64-gcc/app"));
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

Cleaned clean(const fs::path& ws, const fs::path& cache, std::vector<std::string> requests, bool yes, bool terminal = false,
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

bool cached(const fs::path& cache, const std::string& fp) { return fs::exists(cache / "artifacts" / fp.substr(0, 2) / fp); }

}  // namespace

TEST_F(NeededTest, ENGINE012_S01_OneTasksResultsAreRemoved) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    std::string appFp = fingerprint(b, "app@linux-amd64-gcc"), libFp = fingerprint(b, "lib:debug=false:name=@linux-amd64-gcc");
    auto c = clean(ws, cache, {"app"}, false);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(cached(cache, appFp));
    EXPECT_TRUE(cached(cache, libFp));
    EXPECT_FALSE(fs::exists(ws / ".jolt/out/linux-amd64-gcc/app"));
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
    EXPECT_FALSE(cached(cache, fingerprint(b, "lib:debug=false:name=@linux-amd64-gcc")));
    EXPECT_FALSE(fs::exists(ws / ".jolt/out"));
    EXPECT_NE(c.out.find("freed "), std::string::npos) << c.out;
}

TEST_F(NeededTest, ENGINE012_S04_WithoutATerminalRemovingEverythingNeedsYes) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    auto c = clean(ws, cache, {}, false, /*terminal=*/false);
    EXPECT_EQ(c.code, 2);
    EXPECT_TRUE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_TRUE(fs::exists(ws / ".jolt/out"));
}

TEST_F(NeededTest, ENGINE012_S06_YesRemovesEverythingWithoutAsking) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    auto c = clean(ws, cache, {}, /*yes=*/true);
    ASSERT_EQ(c.code, 0) << c.out;
    EXPECT_FALSE(cached(cache, fingerprint(b, "app@linux-amd64-gcc")));
    EXPECT_FALSE(fs::exists(ws / ".jolt/log"));
}

TEST_F(NeededTest, ENGINE012_S05_AnArtifactARunningBuildHoldsIsKept) {
    auto b = run({"app"});
    ASSERT_EQ(b.exit_code, 0);
    std::string libFp = fingerprint(b, "lib:debug=false:name=@linux-amd64-gcc");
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

namespace {

std::vector<std::string> logDirs(const fs::path& ws) {
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(ws / ".jolt/log", ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_directory()) out.push_back(it->path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

}  // namespace

TEST_F(NeededTest, ENGINE006_S12_TheVerboseLevelShowsTheJobsThatDontExecuteCommands) {
    verbosity = 1;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(printed.find("succeeded parse lib/jolt.build ("), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded instantiate lib:debug=false:name=@linux-amd64-gcc ("), std::string::npos) << printed;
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

TEST_F(NeededTest, ENGINE006_S15_TheDebugLevelShowsCommandsAndTheirSandbox) {
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto at = printed.find("run " + appLink + "\ncommand: ");
    ASSERT_NE(at, std::string::npos) << printed;
    EXPECT_LT(at, printed.find("succeeded " + appLink)) << printed;
    std::string block = printed.substr(at, printed.find("succeeded " + appLink) - at);
    EXPECT_NE(block.find("working directory: " + (ws / "app").string()), std::string::npos) << block;
    EXPECT_NE(block.find("\nenvironment:\n  PATH="), std::string::npos) << block;
    EXPECT_NE(block.find("\nreads:"), std::string::npos) << block;
    EXPECT_NE(block.find("\nwrites:"), std::string::npos) << block;
}

TEST_F(NeededTest, ENGINE006_S16_JoltLogAlwaysHasTheDebugLevel) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed.find("fingerprint "), std::string::npos) << printed;
    std::string id = slurp(ws / ".jolt/log/latest");
    id.erase(id.find_last_not_of('\n') + 1);
    std::string log = slurp(ws / ".jolt/log" / id / "jolt.log");
    EXPECT_NE(log.find("lookup " + appLink + ": fingerprint "), std::string::npos) << log;
    EXPECT_NE(log.find("run " + appLink + "\ncommand: "), std::string::npos) << log;
    EXPECT_NE(log.find("succeeded " + appLink), std::string::npos) << log;
}

TEST_F(NeededTest, ENGINE006_S08_ABuildsLogsAreKeptUnderJoltLog) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto dirs = logDirs(ws);
    ASSERT_EQ(dirs.size(), 1u);
    EXPECT_EQ(dirs[0].size(), 16u) << dirs[0];  // YYYYMMDDTHHMMSSZ
    EXPECT_EQ(slurp(ws / ".jolt/log/latest"), dirs[0] + "\n");
    EXPECT_TRUE(fs::is_regular_file(ws / ".jolt/log" / dirs[0] / "linux-amd64-gcc/app/job-app.log"));
}

TEST_F(NeededTest, ENGINE006_S09_TwoBuildsInTheSameSecondGetSeparateLogDirectories) {
    // Builds a second apart can't be forced; pre-create every name of the
    // next few seconds, so the build has to take the next free -N.
    std::time_t now = std::time(nullptr);
    for (int k = 0; k < 5; ++k) {
        std::time_t t = now + k;
        std::tm utc{};
        ::gmtime_r(&t, &utc);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%SZ", &utc);
        fs::create_directories(ws / ".jolt/log" / stamp);
    }
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string id = slurp(ws / ".jolt/log/latest");
    EXPECT_NE(id.find("-2"), std::string::npos) << id;
}

TEST_F(NeededTest, ENGINE006_S10_OnlyThe10MostRecentBuildsLogsAreKept) {
    for (int k = 0; k < 10; ++k) fs::create_directories(ws / ".jolt/log" / std::format("20200101T0000{:02}Z", k));
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto dirs = logDirs(ws);
    EXPECT_EQ(dirs.size(), 10u);
    EXPECT_EQ(std::find(dirs.begin(), dirs.end(), "20200101T000000Z"), dirs.end());
    EXPECT_NE(std::find(dirs.begin(), dirs.end(), "20200101T000001Z"), dirs.end());
}

namespace {

std::string cliBuild(const fs::path& ws, std::size_t columns) {
    gopp::bytes::Buffer out, err;
    // The command line uses the default local cache: a salt of its own makes
    // the jobs run.
    std::string salt = std::format("status-{}-{}-{}", ::getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name(), std::time(nullptr));
    jolt::cli::Main({"build", "--salt", salt, "app"}, ws, out, err, columns);
    return out.String().str();
}

}  // namespace

TEST_F(NeededTest, ENGINE006_S05_ATerminalGetsAStatusLine) {
    std::string out = cliBuild(ws, 80);
    EXPECT_NE(out.find("\x1b[K"), std::string::npos) << out;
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
    std::mutex mu;
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"s1", "s2", "s3"};
    o.cache_dir = cache;
    o.salt = std::format("cpus-{}-{}", ::getpid(), std::time(nullptr));
    o.cpus = 1;
    o.cpu_slots_dir = ws.parent_path() / "slots";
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

// The last line of the latest build's jolt.log.
static std::string lastLogLine(const fs::path& ws) {
    std::ifstream latest(ws / ".jolt/log/latest");
    std::string id;
    latest >> id;
    std::ifstream log(ws / ".jolt/log" / id / "jolt.log");
    std::string line, last;
    while (std::getline(log, line)) last = line;
    return last;
}

TEST_F(NeededTest, ENGINE006_S17_ABuildThatExecutedAJobEndsWithItsTotalTime) {
    started = std::chrono::steady_clock::now() - std::chrono::milliseconds(80400);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // 80.4 s before the build, and the build's own fraction of a second.
    EXPECT_TRUE(std::regex_match(r.summary, std::regex("build succeeded in 1 min 2[01] s"))) << r.summary;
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
std::uint64_t bytesRead() {
    std::ifstream in("/proc/self/io");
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

}  // namespace

TEST_F(NeededTest, CACHE001_S11_StagingAnUnchangedArtifactAgainReadsNoneOfItsFiles) {
    write("build/rules/big.rules", bigRules);
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param name: string = \"\"\n  use rule.big\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.seen\n}\n");
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // app's job again, staged with lib's unchanged artifact.
    const std::uint64_t before = bytesRead();
    auto r = run({"app"}, /*force=*/true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + appLink), std::string::npos) << printed;
    EXPECT_LT(bytesRead() - before, std::uint64_t(4) << 20);
}

TEST_F(NeededTest, CACHE001_S12_AStagedFileChangedInPlaceIsFoundTheNextTimeItIsStaged) {
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const std::string fp = fingerprint(first, "lib:debug=false:name=@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const fs::path lib = cache / "artifacts" / fp.substr(0, 2) / fp / "files" / "lib.a";
    ASSERT_EQ(read(lib), "lib\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::fstream f(lib, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(0);
        f << "LIB";
    }
    auto r = run({"app"}, /*force=*/true);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE((printed + errors(r)).find(fp), std::string::npos) << printed << errors(r);
    EXPECT_NE((printed + errors(r)).find("corrupt"), std::string::npos) << printed << errors(r);
    EXPECT_FALSE(fs::exists(cache / "artifacts" / fp.substr(0, 2) / fp));
}

TEST_F(NeededTest, SANDBOX001_S15_AJobCantChangeADependencyArtifact) {
    write("build/rules/big.rules", bigRules);
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.tamper\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(printed.find("Read-only file system"), std::string::npos) << printed;
    std::string fp;
    for (const auto& i : r.instances) {
        if (i.name == "lib:debug=false:name=@linux-amd64-gcc" && !i.fingerprints.empty()) fp = i.fingerprints[0];
    }
    ASSERT_EQ(fp.size(), 64u);
    EXPECT_EQ(read(cache / "artifacts" / fp.substr(0, 2) / fp / "files" / "lib.a"), "lib\n");
}

TEST_F(NeededTest, SANDBOX001_S16_ALargeDependencyArtifactIsStagedWithoutAFilePerJob) {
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
    const std::string fp = fingerprint(r, "lib:debug=false:name=@linux-amd64-gcc");
    ASSERT_EQ(fp.size(), 64u);
    const fs::path files = cache / "artifacts" / fp.substr(0, 2) / fp / "files";
    // The job read the cache's directory of lib's files, shown where it
    // reads them, rather than links of its own.
    auto at = printed.find("run " + appLink + "\ncommand: ");
    ASSERT_NE(at, std::string::npos);
    std::string block = printed.substr(at, printed.find("succeeded " + appLink) - at);
    EXPECT_NE(block.find("\n  " + files.string() + "\n"), std::string::npos) << block.substr(0, 4000);
    EXPECT_EQ(block.find("\n  " + files.string() + "/f"), std::string::npos);
    for (int k : {0, 999, 1999}) EXPECT_EQ(fs::hard_link_count(files / std::format("f{}.a", k)), 1u);
}

TEST_F(NeededTest, ENGINE006_S22_WorkOfTheClientThatTakesLongerThanTheThresholdIsNamedWhileItRuns) {
    activityAfter = std::chrono::milliseconds(0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto named = printed.find("indexing the workspace...\n");
    ASSERT_NE(named, std::string::npos) << printed;
    EXPECT_LT(named, printed.find("succeeded " + libCompile)) << printed;
    EXPECT_TRUE(std::regex_search(printed, std::regex("\nindexing the workspace: done in [0-9.]+ s\n"))) << printed;
    std::string id = slurp(ws / ".jolt/log/latest");
    id.erase(id.find_last_not_of('\n') + 1);
    EXPECT_NE(slurp(ws / ".jolt/log" / id / "jolt.log").find("indexing the workspace..."), std::string::npos);
}

TEST_F(NeededTest, ENGINE006_S23_WorkOfTheClientThatTakesLessThanASecondIsntNamed) {
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(printed.find("...\n"), std::string::npos) << printed;
}

TEST_F(NeededTest, ENGINE006_S24_StagingAJobForLongerThanASecondIsNamed) {
    activityAfter = std::chrono::milliseconds(0);
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto named = printed.find("staging " + appLink + "...\n");
    ASSERT_NE(named, std::string::npos) << printed;
    auto done = printed.find("staging " + appLink + ": done in ");
    ASSERT_NE(done, std::string::npos) << printed;
    EXPECT_LT(named, done);
    EXPECT_LT(done, printed.find("succeeded " + appLink)) << printed;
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

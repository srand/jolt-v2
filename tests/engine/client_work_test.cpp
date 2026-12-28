// Tests of how the client reports its own work as jobs of their own kinds
// (ENGINE-006 rules 23 and 24).
#include "engine/client_work.hpp"

#include <gopp/sync.hpp>
#include <gopp/time.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

using namespace jolt::engine;

namespace {

struct Line {
    std::string kind;
    int level;
    std::string text;
};

struct Lines {
    gopp::sync::Mutex mu;
    std::vector<Line> lines;
    void add(const std::string& kind, int level, const std::string& text) {
        std::lock_guard lock(mu);
        lines.push_back({kind, level, text});
    }
    std::vector<Line> get() {
        std::lock_guard lock(mu);
        return lines;
    }
};

}  // namespace

// A job's line has its duration in the format of the total time and of the
// running lines (rule 12), rounded down.
TEST(ENGINE006, S52_AJobsDurationIsWrittenAsTheTotalTime) {
    using std::chrono::milliseconds;
    EXPECT_EQ(JobTime(milliseconds(1250)), "1.2 s");
    EXPECT_EQ(JobTime(milliseconds(42700)), "42 s");
    EXPECT_EQ(JobTime(milliseconds(59900)), "59 s");
    EXPECT_EQ(JobTime(milliseconds(69400)), "1 min 9 s");
    EXPECT_EQ(JobTime(milliseconds(3725000)), "1 h 2 min");
}

// Work that did more than check what it kept prints its line at the default
// level, in the format of a job's line, when it ends; nothing while it runs.
TEST(ENGINE006, S22_WorkThatDidSomethingPrintsAJobLineAtTheDefaultLevel) {
    Lines out;
    ClientWork work([&](const std::string& k, int l, const std::string& t) { out.add(k, l, t); });
    auto w = work.Start("nix.prepare", "shell.nix");
    w->Did();
    EXPECT_TRUE(out.get().empty());
    w.reset();
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].kind, "nix.prepare");
    EXPECT_EQ(lines[0].level, 0);
    EXPECT_TRUE(std::regex_match(lines[0].text, std::regex("succeeded nix\\.prepare shell\\.nix \\([0-9]+\\.[0-9] s\\)\n"))) << lines[0].text;
    EXPECT_FALSE(lines[0].text.ends_with("...\n"));
}

// Work that only used what it kept prints at the verbose level, and
// nix.prepare and toolchain.discover say ": kept"; the others don't.
TEST(ENGINE006, S23_WorkThatOnlyCheckedWhatItKeptPrintsAtTheVerboseLevel) {
    Lines out;
    ClientWork work([&](const std::string& k, int l, const std::string& t) { out.add(k, l, t); });
    work.Start("nix.prepare", "shell.nix");
    work.Start("toolchain.discover", "linux-amd64-gcc");
    work.Start("index", ".");
    work.Start("download", "lib@linux-amd64-gcc cxx.compile a.o");
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 4u);
    for (const auto& l : lines) EXPECT_EQ(l.level, 1) << l.text;
    EXPECT_TRUE(lines[0].text.starts_with("succeeded nix.prepare shell.nix: kept (")) << lines[0].text;
    EXPECT_TRUE(lines[1].text.starts_with("succeeded toolchain.discover linux-amd64-gcc: kept (")) << lines[1].text;
    EXPECT_TRUE(lines[2].text.starts_with("succeeded index . (")) << lines[2].text;
    EXPECT_TRUE(lines[3].text.starts_with("succeeded download lib@linux-amd64-gcc cxx.compile a.o (")) << lines[3].text;
}

// A stage prints at the default level once it took the threshold; its time
// leaves out the time it was paused, waiting for its CPUs.
TEST(ENGINE006, S24_AStagePrintsAtTheDefaultLevelOnceItTookTheThreshold) {
    Lines out;
    ClientWork work([&](const std::string& k, int l, const std::string& t) { out.add(k, l, t); }, std::chrono::milliseconds(100));
    work.Start("stage", "quick");
    {
        auto w = work.Start("stage", "slow");
        gopp::time::Sleep(gopp::time::Millisecond * 150);
    }
    {
        // Paused for longer than the threshold, but staging for less.
        auto w = work.Start("stage", "paused");
        w->Pause();
        gopp::time::Sleep(gopp::time::Millisecond * 150);
        w->Resume();
    }
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(lines[0].level, 1) << lines[0].text;
    EXPECT_EQ(lines[1].level, 0) << lines[1].text;
    EXPECT_TRUE(std::regex_match(lines[1].text, std::regex("succeeded stage slow \\(0\\.[1-9] s\\)\n|succeeded stage slow \\([1-9][0-9.]* s\\)\n"))) << lines[1].text;
    EXPECT_EQ(lines[2].level, 1) << lines[2].text;
    EXPECT_TRUE(lines[2].text.starts_with("succeeded stage paused (0.0 s)")) << lines[2].text;
}

// Failed work prints at every level, with the error it was given after its
// line; ": kept" is never on a failed line.
TEST(ENGINE006, S27_FailedWorkPrintsItsLineAtEveryLevelFollowedByItsError) {
    Lines out;
    ClientWork work([&](const std::string& k, int l, const std::string& t) { out.add(k, l, t); });
    work.Start("nix.prepare", "shell.nix")->Fail();
    work.Start("download", "lib@linux-amd64-gcc cxx.compile a.o")->Fail("lib@linux-amd64-gcc cxx.compile a.o: downloading failed: gone");
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0].level, 0);
    EXPECT_TRUE(std::regex_match(lines[0].text, std::regex("failed nix\\.prepare shell\\.nix \\([0-9.]+ s\\)\n"))) << lines[0].text;
    EXPECT_EQ(lines[1].level, 0);
    EXPECT_TRUE(std::regex_match(lines[1].text, std::regex("failed download lib@linux-amd64-gcc cxx\\.compile a\\.o \\([0-9.]+ s\\)\n"
                                                           "lib@linux-amd64-gcc cxx\\.compile a\\.o: downloading failed: gone\n")))
        << lines[1].text;
}

// nix.prepare, index, toolchain.discover and image.unpack count as jobs:
// running, succeeded or failed; stage, download and upload don't, but any work
// running longest is named.
TEST(ENGINE006, S28_OncePerBuildStepsCountAsJobsAndStagingDoesnt) {
    ClientWork work(nullptr);
    work.Start("nix.prepare", "shell.nix");
    work.Start("index", ".");
    work.Start("image.unpack", "sha256:ab of base")->Fail();
    work.Start("upload", "lib");
    auto discovering = work.Start("toolchain.discover", "linux-amd64-gcc");
    gopp::time::Sleep(gopp::time::Millisecond * 20);
    auto staging = work.Start("stage", "app");
    auto c = work.Count();
    EXPECT_EQ(c.succeeded, 2u);
    EXPECT_EQ(c.failed, 1u);
    EXPECT_EQ(c.running, 1u);
    EXPECT_EQ(c.longest, "toolchain.discover linux-amd64-gcc");
    // Paused work isn't named.
    discovering.reset();
    staging->Pause();
    c = work.Count();
    EXPECT_EQ(c.succeeded, 3u);
    EXPECT_EQ(c.running, 0u);
    EXPECT_EQ(c.longest, "");
    staging->Resume();
    EXPECT_EQ(work.Count().longest, "stage app");
    EXPECT_TRUE(ClientWork::CountsAsJob("image.unpack"));
    for (const char* k : {"stage", "download", "upload"}) EXPECT_FALSE(ClientWork::CountsAsJob(k)) << k;
}

// A Work made without a ClientWork reports nothing (a worker's executor).
TEST(ENGINE006, WorkWithoutAClientWorkReportsNothing) {
    auto w = std::make_shared<Work>();
    w->Did();
    w->Pause();
    w->Resume();
    w->Fail("error");
}

TEST(ENGINE006, JobTimesAreWrittenAsJobLinesAre) {
    EXPECT_EQ(JobTime(std::chrono::milliseconds(3200)), "3.2 s");
    EXPECT_EQ(JobTime(std::chrono::milliseconds(42400)), "42 s");
}

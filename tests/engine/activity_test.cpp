// Tests of how the client names its work that isn't a job (ENGINE-006).
#include "engine/activity.hpp"

#include <gopp/sync.hpp>
#include <gopp/time.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <mutex>
#include <string>
#include <vector>

using namespace jolt::engine;

namespace {

struct Lines {
    gopp::sync::Mutex mu;
    std::vector<std::string> lines;
    void add(const std::string& s) {
        std::lock_guard lock(mu);
        lines.push_back(s);
    }
    std::vector<std::string> get() {
        std::lock_guard lock(mu);
        return lines;
    }
};

}  // namespace

// Work that runs past the threshold is named while it runs, and again with
// its time when it ends. The test waits for the name rather than for a
// fixed time, and the time is at least how long the work ran: a busy
// machine only makes both later.
TEST(ENGINE006, S22_WorkThatTakesLongerThanTheThresholdIsNamedWhileItRuns) {
    Lines out;
    Activities a([&](const std::string& s) { out.add(s); }, std::chrono::milliseconds(50));
    const auto started = std::chrono::steady_clock::now();
    auto token = a.Start("indexing the workspace");
    gopp::time::Sleep(std::chrono::milliseconds(300));
    for (int k = 0; k < 1000 && out.get().empty(); ++k) gopp::time::Sleep(std::chrono::milliseconds(10));
    ASSERT_EQ(out.get(), std::vector<std::string>{"indexing the workspace...\n"});
    token.reset();
    const double ran = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 2u);
    const std::string prefix = "indexing the workspace: done in ";
    ASSERT_TRUE(lines[1].starts_with(prefix) && lines[1].ends_with(" s\n")) << lines[1];
    const double reported = std::stod(lines[1].substr(prefix.size()));
    EXPECT_GE(reported, 0.3) << lines[1];
    EXPECT_LE(reported, ran + 0.05) << lines[1];
}

// The threshold here is the test's own, generous so that a busy machine
// doesn't reach it; ENGINE-006's second is the default (Activities).
TEST(ENGINE006, S23_WorkThatEndsWithinTheThresholdIsntNamed) {
    Lines out;
    {
        Activities a([&](const std::string& s) { out.add(s); }, std::chrono::seconds(10));
        auto token = a.Start("discovering the toolchain of linux-amd64-gcc");
        gopp::time::Sleep(std::chrono::milliseconds(20));
        token.reset();
        gopp::time::Sleep(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(out.get().empty());
}

// Several pieces of work at once are each named on their own.
TEST(ENGINE006, ActivitiesAreNamedEachOnTheirOwn) {
    Lines out;
    Activities a([&](const std::string& s) { out.add(s); }, std::chrono::milliseconds(0));
    auto one = a.Start("one");
    auto two = a.Start("two");
    two.reset();
    one.reset();
    auto lines = out.get();
    ASSERT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0], "one...\n");
    EXPECT_EQ(lines[1], "two...\n");
    EXPECT_TRUE(lines[2].starts_with("two: done in ")) << lines[2];
    EXPECT_TRUE(lines[3].starts_with("one: done in ")) << lines[3];
}

TEST(ENGINE006, ActivityTimesAreWrittenAsJobLinesAre) {
    EXPECT_EQ(ActivityTime(std::chrono::milliseconds(3200)), "3.2 s");
    EXPECT_EQ(ActivityTime(std::chrono::milliseconds(42400)), "42 s");
}

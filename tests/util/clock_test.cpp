// The clock durations are measured with.

#include "util/clock.hpp"

#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <chrono>

using jolt::util::SteadyClock;

TEST(SteadyClock, IsGoppsMonotonicClock) {
    const auto before = gopp::runtime::nanotime();
    const auto now = SteadyClock::now().time_since_epoch().count();
    EXPECT_LE(before, now);
    EXPECT_LE(now, gopp::runtime::nanotime());
}

TEST(SteadyClock, MeasuresASleep) {
    const auto start = SteadyClock::now();
    gopp::time::Sleep(std::chrono::milliseconds(20));
    EXPECT_GE(SteadyClock::now() - start, std::chrono::milliseconds(20));
}

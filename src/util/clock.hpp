// The clock to measure time with, such as how long a job took.
#pragma once

#include <gopp/runtime.hpp>

#include <chrono>

namespace jolt::util {

// go++'s monotonic clock, in place of std::chrono::steady_clock, for which
// Homebrew's GCC has the wall clock: that is set while a build runs. Its
// times are the same for every process of the machine until it restarts.
struct SteadyClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<SteadyClock>;
    static constexpr bool is_steady = true;
    static time_point now() noexcept { return time_point(duration(gopp::runtime::nanotime())); }
};

}  // namespace jolt::util

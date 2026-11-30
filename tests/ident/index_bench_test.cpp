// A benchmark of indexing a whole tree with DigestIndex (DIST-001 rule 3,
// ADR-0019), not a test: disabled, and run by hand with
//
//   JOLT_INDEX_BENCH_ROOT=<dir> JOLT_INDEX_BENCH_INDEX=<file>
//   JOLT_INDEX_BENCH_THREADS=<n> jolt.tests
//     --gtest_also_run_disabled_tests --gtest_filter='DIST001Bench.*'
//
// (one command line).
//
// It walks the tree as recipe discovery does (no directories starting with
// '.', symbolic links not followed), hashes every regular file through one
// DigestIndex, from n threads (1 by default), in the order the walk finds
// them or, with JOLT_INDEX_BENCH_SORT=1, in path order, and saves the index.
// It prints
// one line with the number of files, the files hashed, the time of each
// phase, and the wall and CPU time of the whole.
#include "ident/hash.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>

namespace fs = std::filesystem;

namespace {

double cpuSeconds() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    auto sec = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6; };
    return sec(ru.ru_utime) + sec(ru.ru_stime);
}

double since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

}  // namespace

TEST(DIST001Bench, DISABLED_IndexWholeTree) {
    const char* root = std::getenv("JOLT_INDEX_BENCH_ROOT");
    const char* file = std::getenv("JOLT_INDEX_BENCH_INDEX");
    if (!root || !file) GTEST_SKIP() << "JOLT_INDEX_BENCH_ROOT and JOLT_INDEX_BENCH_INDEX aren't set";
    const char* nthreads = std::getenv("JOLT_INDEX_BENCH_THREADS");
    unsigned threads = nthreads ? static_cast<unsigned>(std::atoi(nthreads)) : 1;
    if (threads == 0) threads = 1;

    auto start = std::chrono::steady_clock::now();
    double cpu0 = cpuSeconds();

    auto t = std::chrono::steady_clock::now();
    jolt::ident::DigestIndex index{fs::path(file)};
    double load = since(t);

    t = std::chrono::steady_clock::now();
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        const auto& e = *it;
        if (e.is_symlink()) continue;
        if (e.is_directory()) {
            if (e.path().filename().string().starts_with('.')) it.disable_recursion_pending();
            continue;
        }
        if (e.is_regular_file()) files.push_back(e.path());
    }
    // JOLT_INDEX_BENCH_SORT=1 hashes in path order rather than in the
    // order the directories list their entries.
    if (const char* s = std::getenv("JOLT_INDEX_BENCH_SORT"); s && *s == '1') std::sort(files.begin(), files.end());
    double walk = since(t);

    t = std::chrono::steady_clock::now();
    std::atomic<std::size_t> next{0}, failed{0};
    auto work = [&] {
        for (std::size_t k; (k = next.fetch_add(1)) < files.size();) {
            if (!index.Hash(files[k])) ++failed;
        }
    };
    if (threads == 1) {
        work();
    } else {
        std::vector<std::jthread> pool;
        for (unsigned k = 0; k < threads; ++k) pool.emplace_back(work);
    }
    double hash = since(t);

    t = std::chrono::steady_clock::now();
    index.Save();
    double save = since(t);

    std::printf("BENCH threads=%u files=%zu hashed=%zu failed=%zu load=%.3f walk=%.3f hash=%.3f save=%.3f wall=%.3f cpu=%.3f\n",
                threads, files.size(), index.Hashed(), failed.load(), load, walk, hash, save, since(start), cpuSeconds() - cpu0);
    EXPECT_EQ(failed.load(), 0u);
}

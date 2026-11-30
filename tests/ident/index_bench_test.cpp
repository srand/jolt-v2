// A benchmark of the workspace index (DIST-001 rule 3, ADR-0019), not a
// test: disabled, and run by hand. ADR-0019's targets, on its machine, are
// at most 4 s at 1M files and 0.35 s at 100k files with nothing changed,
// 16 threads.
//
// DIST001Bench.DISABLED_MakeTree makes a synthetic tree like ADR-0019's:
//
//   JOLT_INDEX_BENCH_MAKE=<new dir> JOLT_INDEX_BENCH_FILES=<n> jolt.tests
//     --gtest_also_run_disabled_tests --gtest_filter='DIST001Bench.DISABLED_MakeTree'
//
// with log-normal file sizes (median 2 KiB), 5% executable files, 0.2%
// symbolic links, 1% empty directories, and directories up to 2000 files
// wide and 14 levels deep. JOLT_INDEX_BENCH_CHANGE=touch or change instead
// sets the modification time of 1% of the files of the existing tree, or
// rewrites them with new bytes.
//
// DIST001Bench.DISABLED_IndexWholeTree indexes a tree:
//
//   JOLT_INDEX_BENCH_ROOT=<dir> JOLT_INDEX_BENCH_INDEX=<file>
//   JOLT_INDEX_BENCH_THREADS=<n> jolt.tests
//     --gtest_also_run_disabled_tests --gtest_filter='DIST001Bench.DISABLED_IndexWholeTree'
//
// (one command line each). It walks the tree as recipe discovery does (the
// same jobs, in parallel), completes the index with at most n hashing
// threads (1 by default), and saves it, as a build does. With
// JOLT_INDEX_BENCH_DROP=1 it first drops the page cache of every file
// (posix_fadvise DONTNEED), for a cold run. It prints one line with the
// number of entries, the files hashed, the time of each phase, and the wall
// and CPU time of the whole.
#include "engine/discover.hpp"
#include "ident/index.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

double cpuSeconds() {
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    auto sec = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6; };
    return sec(ru.ru_utime) + sec(ru.ru_stime);
}

double since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }

// n CPUs for hashing threads, none of them shared.
class Threads : public jolt::ident::IndexCpus {
public:
    explicit Threads(int n) : free_(n) {}
    bool TryTake() override {
        std::lock_guard lock(mu_);
        if (free_ == 0) return false;
        --free_;
        ++taken_;
        return true;
    }
    void GiveBack() override {
        std::lock_guard lock(mu_);
        free_ += taken_;
        taken_ = 0;
    }

private:
    std::mutex mu_;
    int free_;
    int taken_ = 0;
};

std::vector<fs::path> regularFiles(const fs::path& root) {
    std::vector<fs::path> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        if (it->is_symlink()) continue;
        if (it->is_directory()) {
            if (it->path().filename().string().starts_with('.')) it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file()) out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

TEST(DIST001Bench, DISABLED_MakeTree) {
    const char* dir = std::getenv("JOLT_INDEX_BENCH_MAKE");
    if (!dir) GTEST_SKIP() << "JOLT_INDEX_BENCH_MAKE isn't set";
    fs::path root(dir);
    std::mt19937_64 rng(42);
    if (const char* change = std::getenv("JOLT_INDEX_BENCH_CHANGE")) {
        // 1% of the existing files: a new time, or new bytes.
        auto files = regularFiles(root);
        std::shuffle(files.begin(), files.end(), rng);
        files.resize(files.size() / 100);
        for (const auto& f : files) {
            if (std::string(change) == "change") {
                std::ofstream(f, std::ios::binary | std::ios::app) << "changed\n";
            }
            fs::last_write_time(f, fs::file_time_type::clock::now() - std::chrono::minutes(1));
        }
        std::printf("BENCH %s %zu files\n", change, files.size());
        return;
    }
    const char* count = std::getenv("JOLT_INDEX_BENCH_FILES");
    std::size_t n = count ? std::strtoull(count, nullptr, 10) : 10000;
    ASSERT_FALSE(fs::exists(root)) << root << " exists";
    std::lognormal_distribution<double> sizes(std::log(2048.0), 1.5);
    std::uniform_real_distribution<double> u(0, 1);
    std::vector<char> bytes(1 << 20);
    for (auto& b : bytes) b = static_cast<char>(rng());
    // Directories: some wide, some deep; each takes files until it is full.
    std::vector<fs::path> dirs{root};
    fs::create_directories(root);
    std::size_t made = 0, inDir = 0, width = 50;
    fs::path cur = root;
    while (made < n) {
        if (inDir >= width) {
            double r = u(rng);
            fs::path parent = dirs[static_cast<std::size_t>(u(rng) * static_cast<double>(dirs.size()))];
            int depth = static_cast<int>(std::distance(parent.begin(), parent.end()) - std::distance(root.begin(), root.end()));
            if (depth >= 14) parent = root;
            cur = parent / std::format("d{}", dirs.size());
            fs::create_directories(cur);
            dirs.push_back(cur);
            if (u(rng) < 0.01) fs::create_directories(cur / "empty");
            width = r < 0.01 ? 2000 : r < 0.2 ? 200 : 20;
            inDir = 0;
        }
        fs::path f = cur / std::format("f{}.c", made);
        if (u(rng) < 0.002 && inDir > 0) {  // a link to the file before it, in the same directory
            fs::create_symlink(std::format("f{}.c", made - 1), f);
        } else {
            std::size_t size = std::min<std::size_t>(static_cast<std::size_t>(sizes(rng)), (64u << 20));
            std::ofstream out(f, std::ios::binary);
            std::size_t off = static_cast<std::size_t>(rng()) % bytes.size();
            for (std::size_t left = size; left > 0;) {
                std::size_t k = std::min(left, bytes.size() - off);
                out.write(bytes.data() + off, static_cast<std::streamsize>(k));
                left -= k;
                off = 0;
            }
            out << made;
            out.close();
            if (u(rng) < 0.05) fs::permissions(f, fs::perms::owner_exec, fs::perm_options::add);
        }
        // Old enough to be trusted (DIST-001's 2 s rule).
        if (!fs::is_symlink(f)) fs::last_write_time(f, fs::file_time_type::clock::now() - std::chrono::hours(1));
        ++made;
        ++inDir;
    }
    std::printf("BENCH made %zu files in %zu directories under %s\n", made, dirs.size(), dir);
}

TEST(DIST001Bench, DISABLED_IndexWholeTree) {
    const char* root = std::getenv("JOLT_INDEX_BENCH_ROOT");
    const char* file = std::getenv("JOLT_INDEX_BENCH_INDEX");
    if (!root || !file) GTEST_SKIP() << "JOLT_INDEX_BENCH_ROOT and JOLT_INDEX_BENCH_INDEX aren't set";
    const char* nthreads = std::getenv("JOLT_INDEX_BENCH_THREADS");
    int threads = nthreads ? std::atoi(nthreads) : 1;
    if (threads < 1) threads = 1;
    if (const char* drop = std::getenv("JOLT_INDEX_BENCH_DROP"); drop && *drop == '1') {
        for (const auto& f : regularFiles(root)) {
            int fd = ::open(f.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            ::close(fd);
        }
    }

    auto start = std::chrono::steady_clock::now();
    double cpu0 = cpuSeconds();
    jolt::ident::WorkspaceIndex index{fs::path(root), fs::path(file)};

    auto t = std::chrono::steady_clock::now();
    index.ExpectWalk();
    jolt::engine::Build b;
    jolt::engine::DiscoverOptions o;
    o.root = root;
    o.on_recipe = [](jolt::engine::JobContext&, const std::string&) {};
    o.on_listing = [&](std::optional<jolt::ident::IndexEntry> dir, std::vector<jolt::ident::IndexEntry> entries) {
        index.AddListing(std::move(dir), std::move(entries));
    };
    jolt::engine::AddDiscovery(b, o);
    bool walked = b.Run().succeeded;
    double walk = since(t);

    // The first thread hashes without a CPU only when none is free; here
    // each of the n threads has one.
    t = std::chrono::steady_clock::now();
    Threads cpus(threads);
    auto stats = index.Complete(&cpus);
    double complete = since(t);

    t = std::chrono::steady_clock::now();
    index.Save();
    double save = since(t);

    std::printf("BENCH threads=%d entries=%zu hashed=%zu max_threads=%d walk=%.3f complete=%.3f save=%.3f wall=%.3f cpu=%.3f\n", threads,
                stats.entries, stats.hashed, stats.max_threads, walk, complete, save, since(start), cpuSeconds() - cpu0);
    EXPECT_TRUE(walked);
}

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
#include "files/paths.hpp"
#include "ident/index.hpp"
#include "util/clock.hpp"

#include <gtest/gtest.h>

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/sys/unix.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)


namespace {

double cpuSeconds() {
    gopp::syscall::Rusage ru{};
    (void)gopp::syscall::Getrusage(gopp::syscall::RUSAGE_SELF_, &ru);
    return static_cast<double>(ru.Utime.Nano() + ru.Stime.Nano()) / 1e9;
}

double since(jolt::util::SteadyClock::time_point t) { return std::chrono::duration<double>(jolt::util::SteadyClock::now() - t).count(); }

// The variable's value, or nothing if it isn't set.
std::optional<std::string> env(std::string_view name) {
    auto [v, ok] = os::LookupEnv(name);
    if (!ok) return std::nullopt;
    return v.str();
}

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
    gopp::sync::Mutex mu_;
    int free_;
    int taken_ = 0;
};

// The regular files below root, not through links, nor into directories
// whose names start with a dot.
std::vector<std::string> regularFiles(const std::string& root) {
    std::vector<std::string> out;
    (void)filepath::WalkDir(root, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (d->IsDir()) {
            if (path != root && d->Name().starts_with(".")) return gopp::fs::SkipDir;
            return nullptr;
        }
        if (d->Type().IsRegular()) out.emplace_back(path);
        return nullptr;
    });
    std::sort(out.begin(), out.end());
    return out;
}

// The number of elements of path below root.
int depthBelow(const std::string& path, const std::string& root) {
    return static_cast<int>(std::count(path.begin() + static_cast<std::ptrdiff_t>(root.size()), path.end(), '/'));
}

}  // namespace

TEST(DIST001Bench, DISABLED_MakeTree) {
    auto dir = env("JOLT_INDEX_BENCH_MAKE");
    if (!dir) GTEST_SKIP() << "JOLT_INDEX_BENCH_MAKE isn't set";
    const std::string root = *dir;
    std::mt19937_64 rng(42);
    const auto hourAgo = [] { return gopp::time::Now().Add(-gopp::time::Hour); };
    if (auto change = env("JOLT_INDEX_BENCH_CHANGE")) {
        // 1% of the existing files: a new time, or new bytes.
        auto files = regularFiles(root);
        std::shuffle(files.begin(), files.end(), rng);
        files.resize(files.size() / 100);
        for (const auto& f : files) {
            if (*change == "change") {
                if (auto [out, err] = os::OpenFile(f, os::O_WRONLY_ | os::O_APPEND_, 0); !err) {
                    (void)out->WriteString("changed\n");
                    (void)out->Close();
                }
            }
            (void)os::Chtimes(f, gopp::time::Time{}, gopp::time::Now().Add(-gopp::time::Minute));
        }
        gopp::fmt::Println("BENCH {} {} files", *change, files.size());
        return;
    }
    auto count = env("JOLT_INDEX_BENCH_FILES");
    std::size_t n = count ? std::strtoull(count->c_str(), nullptr, 10) : 10000;
    ASSERT_TRUE(os::Stat(root).second) << root << " exists";
    std::lognormal_distribution<double> sizes(std::log(2048.0), 1.5);
    std::uniform_real_distribution<double> u(0, 1);
    std::vector<char> bytes(1 << 20);
    for (auto& b : bytes) b = static_cast<char>(rng());
    // Directories: some wide, some deep; each takes files until it is full.
    std::vector<std::string> dirs{root};
    ASSERT_FALSE(os::MkdirAll(root, 0777));
    std::size_t made = 0, inDir = 0, width = 50;
    std::string cur = root;
    while (made < n) {
        if (inDir >= width) {
            double r = u(rng);
            std::string parent = dirs[static_cast<std::size_t>(u(rng) * static_cast<double>(dirs.size()))];
            int depth = depthBelow(parent, root);
            if (depth >= 14) parent = root;
            cur = parent + std::format("/d{}", dirs.size());
            ASSERT_FALSE(os::MkdirAll(cur, 0777));
            dirs.push_back(cur);
            if (u(rng) < 0.01) {
                ASSERT_FALSE(os::MkdirAll(cur + "/empty", 0777));
            }
            width = r < 0.01 ? 2000 : r < 0.2 ? 200 : 20;
            inDir = 0;
        }
        std::string f = cur + std::format("/f{}.c", made);
        bool link = false;
        if (u(rng) < 0.002 && inDir > 0) {  // a link to the file before it, in the same directory
            ASSERT_FALSE(os::Symlink(std::format("f{}.c", made - 1), f));
            link = true;
        } else {
            std::size_t size = std::min<std::size_t>(static_cast<std::size_t>(sizes(rng)), (64u << 20));
            auto [out, err] = os::Create(f);
            ASSERT_FALSE(err);
            std::size_t off = static_cast<std::size_t>(rng()) % bytes.size();
            for (std::size_t left = size; left > 0;) {
                std::size_t k = std::min(left, bytes.size() - off);
                (void)out->WriteString(std::string_view(bytes.data() + off, k));
                left -= k;
                off = 0;
            }
            (void)out->WriteString(std::to_string(made));
            (void)out->Close();
            if (u(rng) < 0.05) {
                auto [fi, serr] = os::Stat(f);
                ASSERT_FALSE(serr);
                ASSERT_FALSE(os::Chmod(f, fi->Mode() | 0100));
            }
        }
        // Old enough to be trusted (DIST-001's 2 s rule).
        if (!link) (void)os::Chtimes(f, gopp::time::Time{}, hourAgo());
        ++made;
        ++inDir;
    }
    gopp::fmt::Println("BENCH made {} files in {} directories under {}", made, dirs.size(), root);
}

TEST(DIST001Bench, DISABLED_IndexWholeTree) {
    auto rootVar = env("JOLT_INDEX_BENCH_ROOT");
    auto fileVar = env("JOLT_INDEX_BENCH_INDEX");
    if (!rootVar || !fileVar) GTEST_SKIP() << "JOLT_INDEX_BENCH_ROOT and JOLT_INDEX_BENCH_INDEX aren't set";
    const std::string root = *rootVar, file = *fileVar;
    auto nthreads = env("JOLT_INDEX_BENCH_THREADS");
    int threads = nthreads ? std::atoi(nthreads->c_str()) : 1;
    if (threads < 1) threads = 1;
    if (auto drop = env("JOLT_INDEX_BENCH_DROP"); drop && drop->starts_with('1')) {
        for (const auto& f : regularFiles(root)) {
            auto [fd, err] = gopp::syscall::Open(f, gopp::syscall::O_RDONLY_ | gopp::syscall::O_CLOEXEC_, 0);
            if (err) continue;
            (void)gopp::unix::Fadvise(fd, 0, 0, gopp::unix::FADV_DONTNEED_);
            (void)gopp::syscall::Close(fd);
        }
    }

    auto start = jolt::util::SteadyClock::now();
    double cpu0 = cpuSeconds();
    jolt::ident::WorkspaceIndex index{root, file};

    auto t = jolt::util::SteadyClock::now();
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
    t = jolt::util::SteadyClock::now();
    Threads cpus(threads);
    auto stats = index.Complete(&cpus);
    double complete = since(t);

    t = jolt::util::SteadyClock::now();
    index.Save();
    double save = since(t);

    gopp::fmt::Println("BENCH threads={} entries={} hashed={} max_threads={} walk={:.3f} complete={:.3f} save={:.3f} wall={:.3f} cpu={:.3f}", threads,
                       stats.entries, stats.hashed, stats.max_threads, walk, complete, save, since(start), cpuSeconds() - cpu0);
    EXPECT_TRUE(walked);
}

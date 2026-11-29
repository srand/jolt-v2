// A worker's Nix store and the roots it keeps (DIST-005): preparing an
// environment once, keeping its store paths across builds, evicting the
// least recently used over the Nix store size limit, and a store path that
// can't be realised. NixRoots runs on a store the test controls; the
// system store, through nix-store, is tried against this machine's
// /nix/store.
#include "dist/fake_nix_store.hpp"
#include "dist/nix_store.hpp"
#include "ident/run.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>

#include <unistd.h>

using namespace jolt::dist;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t GiB = 1ULL << 30;

using FakeStore = jolt::testing::FakeNixStore;

// An environment of n store paths of size bytes each, named <prefix><k>.
jolt::ident::NixEnvironment env(const std::string& prefix, int n, std::uint64_t size) {
    jolt::ident::NixEnvironment e;
    for (int k = 0; k < n; ++k) e.closure.push_back({std::format("{}{:02}", prefix, k), size});
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    return e;
}

struct Dir {
    fs::path p;
    Dir() {
        p = fs::temp_directory_path() / std::format("jolt-nix-store-{}-{}", ::getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(p);
        fs::create_directories(p);
    }
    ~Dir() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

}  // namespace

TEST(DIST005, S02_AnEnvironmentIsPreparedOncePerWorkerNotOncePerJob) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    NixRoots roots(store, d.p / "state", 100 * GiB);
    auto e = env("aaaa-cmake-", 3, GiB);
    // 200 jobs that need it: the first prepares it, the others find it held.
    int prepared = 0;
    for (int job = 0; job < 200; ++job) {
        roots.Acquire(e);
        if (!roots.Holds(e)) {
            auto r = roots.Prepare(e);
            ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r));
            ++prepared;
        }
        roots.Release(e);
    }
    EXPECT_EQ(prepared, 1);
    EXPECT_EQ(store->realisations, 1);
    EXPECT_EQ(store->realised.size(), 3u);
    EXPECT_EQ(store->rooted.size(), 3u);
}

TEST(DIST005, S09_ALaterBuildReusesTheStorePathsAWorkerKept) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    auto e = env("aaaa-cmake-", 3, GiB);
    {
        NixRoots roots(store, d.p / "state", 100 * GiB);
        roots.Acquire(e);
        ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(e)));
        roots.Release(e);
    }
    // The worker restarts: the roots and their records are still there.
    NixRoots again(store, d.p / "state", 100 * GiB);
    EXPECT_TRUE(again.Holds(e));
    EXPECT_EQ(again.Total(), 3 * GiB);
    EXPECT_EQ(store->realisations, 1);
    // An environment that shares store paths with it realises only the others.
    auto f = e;
    f.closure.push_back({"bbbb-extra-00", GiB});
    f.identity = jolt::ident::NixEnvironmentIdentity(f);
    auto r = again.Prepare(f);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r));
    EXPECT_EQ(std::get<NixRoots::Realised>(r).objects, 1u);
    EXPECT_EQ(std::get<NixRoots::Realised>(r).bytes, GiB);
}

TEST(DIST005, StorePathsTheStoreAlreadyHoldsAreRootedWithoutBeingRealised) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    auto e = env("aaaa-cmake-", 3, GiB);
    for (const auto& p : e.closure) store->valid.insert(p.name);
    NixRoots roots(store, d.p / "state", 100 * GiB);
    auto r = roots.Prepare(e);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r));
    EXPECT_EQ(std::get<NixRoots::Realised>(r).objects, 0u);
    EXPECT_EQ(store->realisations, 0);
    EXPECT_EQ(store->rooted.size(), 3u);
}

TEST(DIST005, S10_StorePathsOverTheSizeLimitAreEvictedLeastRecentlyUsed) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    auto now = std::chrono::system_clock::now();
    auto clock = now;
    NixRoots roots(store, d.p / "state", 20 * GiB, [&] { return clock; });
    auto a = env("aaaa-a-", 1, 12 * GiB);  // 12 GiB, one store path
    auto b = env("bbbb-b-", 2, 3 * GiB);   // 6 GiB
    auto c = env("cccc-c-", 4, 2 * GiB);   // 8 GiB
    clock = now - 24h;  // yesterday
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(a)));
    clock = now - 1h;  // an hour ago
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(b)));
    EXPECT_EQ(roots.Total(), 18 * GiB);
    clock = now;
    roots.Acquire(c);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(c)));
    roots.Release(c);
    EXPECT_FALSE(roots.Holds(a));
    EXPECT_TRUE(roots.Holds(b));
    EXPECT_TRUE(roots.Holds(c));
    EXPECT_EQ(roots.Total(), 14 * GiB);
    for (const auto& p : a.closure) {
        EXPECT_FALSE(store->rooted.contains(p.name)) << p.name;
        EXPECT_TRUE(store->deleted.contains(p.name)) << p.name << ": Nix deletes it unless another root keeps it";
    }
}

TEST(DIST005, AStorePathAJobOnTheWorkerNeedsIsNeverEvicted) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    auto clock = std::chrono::system_clock::now() - 48h;
    NixRoots roots(store, d.p / "state", 10 * GiB, [&] { return clock; });
    auto a = env("aaaa-a-", 8, GiB);
    auto b = env("bbbb-b-", 8, GiB);
    roots.Acquire(a);  // a job that needs a is running
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(a)));
    clock += 24h;
    roots.Acquire(b);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(b)));
    // Over the limit, but both are in use.
    EXPECT_TRUE(roots.Holds(a));
    EXPECT_TRUE(roots.Holds(b));
    roots.Release(a);
    roots.Release(b);
    // The next preparation evicts a, the least recently used.
    auto c = env("cccc-c-", 1, GiB);
    clock += 1h;
    roots.Acquire(c);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(c)));
    EXPECT_FALSE(roots.Holds(a));
    EXPECT_TRUE(roots.Holds(b));
}

TEST(DIST005, S05_AStorePathThatCantBeRealisedIsNamed) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    auto e = env("aaaa-cmake-", 3, GiB);
    store->unrealisable.insert(e.closure[1].name);
    NixRoots roots(store, d.p / "state", 100 * GiB);
    auto r = roots.Prepare(e);
    ASSERT_TRUE(std::holds_alternative<NixStore::Failure>(r));
    EXPECT_EQ(std::get<NixStore::Failure>(r).store_path, e.closure[1].name);
    EXPECT_FALSE(roots.Holds(e));
    EXPECT_TRUE(roots.Names().empty());
}

// ---- the system store, against this machine's /nix/store

namespace {

// A store path this machine's store holds: the one sh resolves to.
std::optional<std::string> heldStorePath() {
    std::error_code ec;
    if (!fs::is_directory("/nix/store", ec) || !jolt::ident::Output({"nix-store", "--version"})) return std::nullopt;
    const char* path = std::getenv("PATH");
    auto sh = jolt::ident::FindOnPath("sh", path ? path : "");
    if (!sh) return std::nullopt;
    std::string real = fs::canonical(*sh, ec).string();
    if (!real.starts_with("/nix/store/")) return std::nullopt;
    return real.substr(11, real.find('/', 11) - 11);
}

}  // namespace

TEST(DIST005, TheSystemStoreRootsAndRealisesThroughNixStore) {
    auto held = heldStorePath();
    if (!held) GTEST_SKIP() << "no Nix store with sh in it on this machine";
    Dir d;
    auto store = SystemNixStore(d.p / "roots", {});
    const std::string bogus = "00000000000000000000000000000000-jolt-not-a-store-path";
    auto missing = store->Missing({*held, bogus});
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(missing)) << std::get<std::string>(missing);
    EXPECT_EQ(std::get<std::vector<std::string>>(missing), std::vector<std::string>{bogus});
    // A store path the store holds realises at once; one no substituter has
    // fails, naming it.
    EXPECT_FALSE(store->Realise({*held}));
    auto f = store->Realise({bogus});
    ASSERT_TRUE(f);
    EXPECT_EQ(f->store_path, bogus);
    // Roots, as Nix's indirect roots in the worker's directory.
    EXPECT_FALSE(store->AddRoots({*held}));
    EXPECT_EQ(store->Rooted(), std::vector<std::string>{*held});
    store->RemoveRoot(*held);
    EXPECT_TRUE(store->Rooted().empty());
    // Delete isn't tried here: it would delete a store path of this machine
    // that nothing else roots.
}

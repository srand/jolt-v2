// A worker's Nix store and the roots it keeps (DIST-005): preparing an
// environment once, keeping its store paths across builds, evicting the
// least recently used over the Nix store size limit, and a store path that
// can't be realised. NixRoots runs on a store the test controls; the
// system store, through nix-store, is tried against this machine's
// /nix/store.
#include "dist/fake_nix_store.hpp"
#include "files/paths.hpp"
#include "dist/nix_store.hpp"
#include "ident/run.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <format>
#include <map>
#include <set>
#include <sstream>

using namespace jolt::dist;
using namespace std::chrono_literals;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }
bool isDir(std::string_view p) {
    auto [fi, err] = os::Stat(p);
    return !err && fi->IsDir();
}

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
    std::string p;
    Dir() {
        p = filepath::Join(os::TempDir().str(), std::format("jolt-nix-store-{}-{}", os::Getpid(), ::testing::UnitTest::GetInstance()->current_test_info()->name())).str();
        os::RemoveAll(p);
        os::MkdirAll(p, 0777);
    }
    ~Dir() { os::RemoveAll(p); }
};

}  // namespace

TEST(DIST005, S02_AnEnvironmentIsPreparedOncePerWorkerNotOncePerJob) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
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
        NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
        roots.Acquire(e);
        ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(e)));
        roots.Release(e);
    }
    // The worker restarts: the roots and their records are still there.
    NixRoots again(store, filepath::Join(d.p, "state").str(), 100 * GiB);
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
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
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
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 20 * GiB, [&] { return clock; });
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
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 10 * GiB, [&] { return clock; });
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
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e);
    ASSERT_TRUE(std::holds_alternative<NixStore::Failure>(r));
    EXPECT_EQ(std::get<NixStore::Failure>(r).store_path, e.closure[1].name);
    EXPECT_FALSE(roots.Holds(e));
    EXPECT_TRUE(roots.Names().empty());
}

// ---- local store paths (DIST-005 rules 18-22): from the shared cache, or
// built from their derivations

namespace {

std::string narHash(const std::string& nar) {
    jolt::ident::NarHasher h;
    h.Write(nar);
    return h.Final();
}

// The shared cache, as the test says: records and their NARs, which may
// not match.
struct FakeSource : NixPathSource {
    std::map<std::string, std::pair<jolt::cache::NixPathRecord, std::string>> paths;  // by name: record, NAR
    std::vector<std::string> fetched;
    // NARs the client pushed to the object store under the build id, by
    // object digest (DIST-005 rule 24): not records of the shared cache.
    std::map<jolt::ident::Digest, std::string> objects;
    void add(const std::string& name, const std::string& nar, std::vector<std::string> refs = {}) {
        paths[name] = {jolt::cache::NixPathRecord{name, jolt::ident::HashBytes(nar), narHash(nar), nar.size(), std::move(refs)}, nar};
    }
    std::variant<std::vector<jolt::cache::NixPathRecord>, std::string> Records(const std::vector<std::string>& names) override {
        std::vector<jolt::cache::NixPathRecord> out;
        for (const auto& n : names) {
            if (auto it = paths.find(n); it != paths.end()) out.push_back(it->second.first);
        }
        return out;
    }
    std::optional<std::string> Fetch(const jolt::cache::NixPathRecord& r, const std::string& file) override {
        fetched.push_back(r.name);
        if (auto it = objects.find(r.nar_object); it != objects.end()) {
            writeFile(file, it->second);
            return std::nullopt;
        }
        if (!paths.contains(r.name)) return std::string("not found");
        writeFile(file, paths.at(r.name).second);
        return std::nullopt;
    }
};

jolt::ident::NixEnvironment::StorePath local(const std::string& name, std::uint64_t size, const std::string& deriver = "") {
    return {name, size, true, deriver};
}

}  // namespace

TEST(DIST005, S18_AStorePathTheSharedCacheHoldsIsImportedAfterThoseItReferences) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;
    // host-tools references zlib (from a Nix binary cache) and its own lib
    // (also uploaded), and itself.
    jolt::ident::NixEnvironment e;
    e.closure = {local("aaaa-host-tools", 100), local("bbbb-host-tools-lib", 50), {"cccc-zlib", 70}};
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    cache.add("aaaa-host-tools", "nar of host-tools", {"aaaa-host-tools", "bbbb-host-tools-lib", "cccc-zlib"});
    cache.add("bbbb-host-tools-lib", "nar of lib");
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r)) << std::get<NixStore::Failure>(r).error;
    const auto& got = std::get<NixRoots::Realised>(r);
    // Imported from the shared cache, not realised from the binary caches,
    // which realised only zlib (the measured throughput counts only it).
    EXPECT_EQ(store->realised, std::vector<std::string>{"cccc-zlib"});
    EXPECT_EQ(got.objects, 1u);
    EXPECT_EQ(got.bytes, 70u);
    EXPECT_EQ(got.imported, 2u);
    EXPECT_EQ(store->imported.at("aaaa-host-tools"), "nar of host-tools");
    EXPECT_EQ(store->imported.at("bbbb-host-tools-lib"), "nar of lib");
    EXPECT_TRUE(roots.Holds(e));
    // Once: a second preparation imports nothing.
    store->imported.clear();
    roots.Acquire(e);
    EXPECT_TRUE(roots.Holds(e));
    roots.Release(e);
    EXPECT_TRUE(store->imported.empty());
}

TEST(DIST005, S21_ANarInTheSharedCacheThatDoesntMatchItsRecordIsntImported) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;
    jolt::ident::NixEnvironment e;
    e.closure = {local("aaaa-host-tools", 100), {"cccc-zlib", 70}};
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    cache.add("aaaa-host-tools", "nar of host-tools");
    cache.paths["aaaa-host-tools"].second = "another NAR";  // what the cache serves isn't what its record says
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixStore::Failure>(r));
    const auto& f = std::get<NixStore::Failure>(r);
    EXPECT_EQ(f.store_path, "aaaa-host-tools");  // a store path the worker can't realise (rule 12)
    EXPECT_NE(f.error.find("doesn't match the NAR hash of its record"), std::string::npos) << f.error;
    EXPECT_TRUE(store->imported.empty());
    EXPECT_FALSE(store->valid.contains("aaaa-host-tools"));
    EXPECT_FALSE(roots.Holds(e));
}

TEST(DIST005, S20_ALocalStorePathTheSharedCacheDoesntHoldIsBuiltFromItsDerivation) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;  // holds nothing
    jolt::ident::NixEnvironment e;
    e.closure = {local("aaaa-host-tools", 100, "dddd-host-tools.drv"), {"cccc-zlib", 70}};
    e.derivations = {{"dddd-host-tools.drv", "Derive([...])"}, {"eeee-host-tools-src.drv", "Derive([...])"}};
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    store->outputs["dddd-host-tools.drv"] = {"aaaa-host-tools"};
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r)) << std::get<NixStore::Failure>(r).error;
    EXPECT_EQ(std::get<NixRoots::Realised>(r).built, 1u);
    // Every exported derivation is added; the one that produces it is built.
    EXPECT_EQ(store->derivations.size(), 2u);
    EXPECT_EQ(store->built, std::vector<std::string>{"dddd-host-tools.drv"});
    EXPECT_EQ(store->realised, std::vector<std::string>{"cccc-zlib"});  // not the local one
    EXPECT_TRUE(roots.Holds(e));
    // Built once while it stays rooted.
    EXPECT_TRUE(std::holds_alternative<NixRoots::Realised>(roots.Prepare(e, &cache)));
    EXPECT_EQ(store->built.size(), 1u);
}

TEST(DIST005, S20_ADerivationThatDoesntProduceTheStorePathIsAStorePathTheWorkerCantRealise) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    jolt::ident::NixEnvironment e;
    e.closure = {local("aaaa-host-tools", 100, "dddd-host-tools.drv")};
    e.derivations = {{"dddd-host-tools.drv", "Derive([...])"}};
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e);
    ASSERT_TRUE(std::holds_alternative<NixStore::Failure>(r));
    EXPECT_EQ(std::get<NixStore::Failure>(r).store_path, "aaaa-host-tools");
    EXPECT_FALSE(roots.Holds(e));
}

namespace {

// shell.nix's src = ./tools: "7f2kq-tools", an input source of the
// derivation of "abc123-joltpkgs-host-tools", which no cache has.
constexpr std::string_view hostToolsDrv =
    R"(Derive([("out","/nix/store/abc123-joltpkgs-host-tools","","")],[("/nix/store/eeee-bash.drv",["out"])],)"
    R"(["/nix/store/7f2kq-tools","/nix/store/dddd-builder.sh"],"x86_64-linux","/nix/store/ffff-bash/bin/bash",["-e","/nix/store/dddd-builder.sh"],)"
    R"([("out","/nix/store/abc123-joltpkgs-host-tools"),("src","/nix/store/7f2kq-tools")]))";

// The environment of a developer build: the local store path with its
// derivation, and the input source's record, whose NAR the client pushed
// (objects of source).
jolt::ident::NixEnvironment hostToolsEnvironment(FakeSource& source, const std::string& pushed, const std::string& recorded) {
    jolt::ident::NixEnvironment e;
    e.closure = {local("abc123-joltpkgs-host-tools", 100, "4a8k2-joltpkgs-host-tools.drv"), {"cccc-zlib", 70}};
    e.derivations = {{"4a8k2-joltpkgs-host-tools.drv", std::string(hostToolsDrv)},
                     {"eeee-bash.drv", R"(Derive([("out","/nix/store/ffff-bash","","")],[],["/nix/store/gggg-bash-builder.sh"],"x86_64-linux","/bin/sh",[],[]))"}};
    jolt::ident::NixSource src{"7f2kq-tools", jolt::ident::HashBytes(recorded), narHash(recorded), recorded.size(), {}};
    e.sources = {src};
    source.objects[src.nar_object] = pushed;
    e.identity = jolt::ident::NixEnvironmentIdentity(e);
    return e;
}

}  // namespace

TEST(DIST005, S24_AWorkerImportsAnInputSourceTheClientPushedBeforeItBuildsTheDerivation) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;  // the shared cache holds no store path
    auto e = hostToolsEnvironment(cache, "nar of tools", "nar of tools");
    store->valid.insert("dddd-builder.sh");  // the store holds the other input sources
    store->valid.insert("gggg-bash-builder.sh");
    store->outputs["4a8k2-joltpkgs-host-tools.drv"] = {"abc123-joltpkgs-host-tools"};
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r)) << std::get<NixStore::Failure>(r).error;
    // Imported from the NAR the client pushed, then the derivation built.
    EXPECT_EQ(store->imported.at("7f2kq-tools"), "nar of tools");
    EXPECT_EQ(std::get<NixRoots::Realised>(r).imported, 1u);
    EXPECT_EQ(std::get<NixRoots::Realised>(r).built, 1u);
    EXPECT_EQ(store->built, std::vector<std::string>{"4a8k2-joltpkgs-host-tools.drv"});
    EXPECT_TRUE(roots.Holds(e));
}

TEST(DIST005, S24_AnInputSourceTheSharedCacheHoldsIsImportedFromIt) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;
    auto e = hostToolsEnvironment(cache, "pushed nar", "pushed nar");
    // A ci build uploaded it: the shared cache comes first.
    cache.add("7f2kq-tools", "uploaded nar");
    store->valid.insert("dddd-builder.sh");
    store->valid.insert("gggg-bash-builder.sh");
    store->outputs["4a8k2-joltpkgs-host-tools.drv"] = {"abc123-joltpkgs-host-tools"};
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(r)) << std::get<NixStore::Failure>(r).error;
    EXPECT_EQ(store->imported.at("7f2kq-tools"), "uploaded nar");
    // One the store already holds isn't imported again.
    auto again = std::make_shared<FakeStore>();
    again->valid = {"7f2kq-tools", "dddd-builder.sh", "gggg-bash-builder.sh"};
    again->outputs = store->outputs;
    NixRoots other(again, filepath::Join(d.p, "state2").str(), 100 * GiB);
    ASSERT_TRUE(std::holds_alternative<NixRoots::Realised>(other.Prepare(e, &cache)));
    EXPECT_TRUE(again->imported.empty());
}

TEST(DIST005, S26_AnInputSourceWhoseNarDoesntMatchItsRecordIsntImported) {
    Dir d;
    auto store = std::make_shared<FakeStore>();
    FakeSource cache;
    auto e = hostToolsEnvironment(cache, "another NAR", "nar of tools");  // the pushed NAR isn't what the record says
    store->valid.insert("dddd-builder.sh");
    store->valid.insert("gggg-bash-builder.sh");
    store->outputs["4a8k2-joltpkgs-host-tools.drv"] = {"abc123-joltpkgs-host-tools"};
    NixRoots roots(store, filepath::Join(d.p, "state").str(), 100 * GiB);
    auto r = roots.Prepare(e, &cache);
    ASSERT_TRUE(std::holds_alternative<NixStore::Failure>(r));
    const auto& f = std::get<NixStore::Failure>(r);
    // The store path the derivation produces is one the worker can't
    // realise (rule 12); the error names the input source.
    EXPECT_EQ(f.store_path, "abc123-joltpkgs-host-tools");
    EXPECT_NE(f.error.find("/nix/store/7f2kq-tools"), std::string::npos) << f.error;
    EXPECT_NE(f.error.find("doesn't match the NAR hash of its record"), std::string::npos) << f.error;
    EXPECT_TRUE(store->imported.empty());
    EXPECT_FALSE(store->valid.contains("7f2kq-tools"));
    EXPECT_TRUE(store->built.empty());
    EXPECT_FALSE(roots.Holds(e));
}

TEST(DIST005, S24_ADerivationsInputSourcesAreThoseItNamesApartFromItsInputDerivations) {
    auto srcs = DerivationInputSources(hostToolsDrv);
    ASSERT_TRUE(srcs);
    EXPECT_EQ(*srcs, (std::vector<std::string>{"7f2kq-tools", "dddd-builder.sh"}));
    EXPECT_FALSE(DerivationInputSources("not a derivation"));
}

TEST(DIST005, ADerivationsReferencesAreItsInputDerivationsAndSources) {
    const std::string drv =
        R"(Derive([("out","/nix/store/aaaa-host-tools","","")],[("/nix/store/cccc-gcc.drv",["out"]),("/nix/store/bbbb-zlib.drv",["dev","out"])],)"
        R"(["/nix/store/dddd-builder.sh"],"x86_64-linux","/nix/store/eeee-bash/bin/bash",["-e","/nix/store/dddd-builder.sh"],)"
        R"([("name","a \"quoted\" \\ name"),("out","/nix/store/aaaa-host-tools")]))";
    auto refs = DerivationReferences(drv);
    ASSERT_TRUE(refs);
    EXPECT_EQ(*refs, (std::vector<std::string>{"bbbb-zlib.drv", "cccc-gcc.drv", "dddd-builder.sh"}));
    EXPECT_FALSE(DerivationReferences("not a derivation"));
    EXPECT_FALSE(DerivationReferences(R"(Derive([],[("/tmp/x.drv",["out"])],[],"","",[],[]))"));
}

TEST(DIST005, S22_WhetherTheDaemonTrustsTheUserIsReadFromNixStoreInfo) {
    EXPECT_EQ(TrustedIn("Store URL: daemon\nVersion: 2.20.5\nTrusted: 1\n"), std::optional<bool>(true));
    EXPECT_EQ(TrustedIn("Store URL: daemon\nVersion: 2.20.5\nTrusted: 0\n"), std::optional<bool>(false));
    EXPECT_EQ(TrustedIn("Store URL: local\nVersion: 2.20.5\n"), std::nullopt);
}

// ---- the system store, against this machine's /nix/store

namespace {

// A store path this machine's store holds: the one sh resolves to.
std::optional<std::string> heldStorePath() {
    if (!isDir("/nix/store") || !jolt::ident::Output({"nix-store", "--version"})) return std::nullopt;
    auto sh = jolt::ident::FindOnPath("sh", os::Getenv("PATH").str());
    if (!sh) return std::nullopt;
    auto [abs, aerr] = gopp::filepath::Abs(*sh);
    auto [resolved, rerr] = gopp::filepath::EvalSymlinks(abs);
    std::string real = aerr || rerr ? std::string() : resolved.str();
    if (!real.starts_with("/nix/store/")) return std::nullopt;
    return real.substr(11, real.find('/', 11) - 11);
}

}  // namespace

TEST(DIST005, TheSystemStoreRootsAndRealisesThroughNixStore) {
    auto held = heldStorePath();
    if (!held) GTEST_SKIP() << "no Nix store with sh in it on this machine";
    Dir d;
    auto store = SystemNixStore(filepath::Join(d.p, "roots").str(), {});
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

TEST(DIST005, S20_TheExportOfADerivationIsWhatNixStoreExportWrites) {
    // A derivation of this machine's store, exported by nix-store and by
    // the worker's own export (which it imports exported derivations with).
    if (!isDir("/nix/store") || !jolt::ident::Output({"nix-store", "--version"})) GTEST_SKIP() << "there is no Nix on this machine";
    // The first in directory order, without listing the whole store.
    std::optional<std::string> drv;
    if (auto [dir, oerr] = os::Open("/nix/store"); !oerr) {
        while (!drv) {
            auto [entries, rerr] = dir->ReadDir(256);
            for (const auto& e : entries) {
                std::string n = e->Name().str();
                if (!n.ends_with(".drv")) continue;
                auto [fi, serr] = os::Stat("/nix/store/" + n);
                if (!serr && fi->Mode().IsRegular()) {
                    drv = n;
                    break;
                }
            }
            if (rerr) break;
        }
    }
    if (!drv) GTEST_SKIP() << "there is no derivation in this machine's store";
    auto [content, cerr] = os::ReadFile("/nix/store/" + *drv);
    std::string text(gopp::asStringView(content));
    auto refs = DerivationReferences(text);
    ASSERT_TRUE(refs) << *drv;
    jolt::ident::OutputOptions o;
    o.with_stderr = false;
    auto real = jolt::ident::Output({"nix-store", "--export", "/nix/store/" + *drv}, o);
    if (!real) GTEST_SKIP() << "nix-store --export can't read this machine's store";
    EXPECT_EQ(ExportStart() + RegularFileNar(text) + ExportClose(*drv, *refs) + ExportEnd(), *real) << *drv;
    // Its references as Nix records them.
    auto listed = jolt::ident::Output({"nix-store", "--query", "--references", "/nix/store/" + *drv}, o);
    ASSERT_TRUE(listed);
    std::set<std::string> want;
    std::stringstream ls(*listed);
    for (std::string l; std::getline(ls, l);) {
        if (l.starts_with("/nix/store/")) want.insert(l.substr(11));
    }
    EXPECT_EQ(std::set<std::string>(refs->begin(), refs->end()), want);
}

// Tests of the local cache (CACHE-001), on real directories.
#include "cache/local.hpp"
#include "files/paths.hpp"
#include "files/sys.hpp"

#include "cache/links.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bufio.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <format>

using namespace jolt::cache;

namespace {

// Paths are strings (ADR-0021): b below a, as filepath::Join joins them.
template <typename... S>
std::string join(const S&... parts) {
    return jolt::paths::Join(std::string_view(parts)...).str();
}

[[maybe_unused]] std::string readFile(const std::string& p) {
    auto [data, err] = gopp::os::ReadFile(p);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

[[maybe_unused]] void writeFile(const std::string& p, std::string_view content) {
    (void)gopp::os::MkdirAll(jolt::paths::Dir(p), 0777);
    (void)gopp::os::WriteFile(p, content, 0666);
}

// Changes a file of an artifact in the cache, which first needs the write
// permission it hasn't (CACHE-001 rule 17).
[[maybe_unused]] void tamper(const std::string& p) {
    (void)gopp::os::Chmod(p, 0644);
    writeFile(p, "tampered");
}

[[maybe_unused]] void mkdirs(const std::string& p) { (void)gopp::os::MkdirAll(p, 0777); }
[[maybe_unused]] void removeAll(const std::string& p) { (void)gopp::os::RemoveAll(p); }
[[maybe_unused]] void createLink(const std::string& target, const std::string& link) { ASSERT_FALSE(gopp::os::Symlink(target, link)) << link; }
[[maybe_unused]] bool exists(const std::string& p) { return !gopp::os::Stat(p).second; }
[[maybe_unused]] bool isDir(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return !err && fi->IsDir();
}
[[maybe_unused]] bool isRegular(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return !err && fi->Mode().IsRegular();
}
[[maybe_unused]] bool isSymlink(const std::string& p) {
    auto [fi, err] = gopp::os::Lstat(p);
    return !err && (fi->Mode() & gopp::os::ModeSymlink);
}
[[maybe_unused]] std::string readLink(const std::string& p) { return jolt::paths::Readlink(p).first.str(); }
// A directory with no entries.
[[maybe_unused]] bool isEmptyDir(const std::string& p) {
    auto [entries, err] = gopp::os::ReadDir(p);
    return !err && entries.empty();
}
// The permission bits of the file, following links.
[[maybe_unused]] gopp::uint32 permOf(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return err ? 0 : static_cast<gopp::uint32>(fi->Mode().Perm());
}
// Whether both name the same file (std::filesystem::equivalent).
[[maybe_unused]] bool sameFile(const std::string& a, const std::string& b) {
    auto [fa, ea] = gopp::os::Stat(a);
    auto [fb, eb] = gopp::os::Stat(b);
    return !ea && !eb && gopp::os::SameFile(fa, fb);
}
[[maybe_unused]] void removeFile(const std::string& p) { (void)gopp::os::Remove(p); }
[[maybe_unused]] std::uint64_t fileSize(const std::string& p) {
    auto [fi, err] = gopp::os::Stat(p);
    return err ? static_cast<std::uint64_t>(-1) : static_cast<std::uint64_t>(fi->Size());
}

// Sleeps the fiber for ms milliseconds.
void sleepMs(int ms) { gopp::time::Sleep(ms * gopp::time::Millisecond); }

class LocalCacheTest : public ::testing::Test {
protected:
    std::string dir, cacheDir, out;

    void SetUp() override {
        dir = join(gopp::os::TempDir(), "jolt-cache-" + std::to_string(gopp::os::Getpid()) + "-" +
                                             ::testing::UnitTest::GetInstance()->current_test_info()->name());
        removeAll(dir);
        cacheDir = join(dir, "cache");
        out = join(dir, "out");
        mkdirs(out);
    }
    void TearDown() override { removeAll(dir); }

    std::unique_ptr<LocalCache> open(std::optional<std::uint64_t> limit = std::nullopt) {
        auto r = LocalCache::Open(cacheDir, limit);
        if (auto* e = std::get_if<std::string>(&r)) {
            ADD_FAILURE() << *e;
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<LocalCache>>(r));
    }
    void write(const std::string& rel, const std::string& text) {
        writeFile(join(out, rel), text);
    }
    static std::string fp(char c) { return std::string(64, c); }
    static std::string read(const std::string& p) { return readFile(p); }
};

}  // namespace

TEST_F(LocalCacheTest, S01_DefaultLocationIsPerUserAndPrivate) {
#if defined(_WIN32)
    // %LOCALAPPDATA%\jolt, in Jolt's form (DSL-002 rule 10).
    auto [local, hasLocal] = gopp::os::LookupEnv("LOCALAPPDATA");
    ASSERT_TRUE(hasLocal);
    EXPECT_EQ(DefaultDirectory(), jolt::paths::FromOS(local.view()).str() + "/jolt");
    return;
#endif
#if defined(__APPLE__)
    auto [home, hasHome] = gopp::os::LookupEnv("HOME");
    ASSERT_TRUE(hasHome);
    EXPECT_EQ(DefaultDirectory(), home.str() + "/Library/Caches/jolt");
#else
    auto [saved, old] = gopp::os::LookupEnv("XDG_CACHE_HOME");
    (void)gopp::os::Setenv("XDG_CACHE_HOME", join(dir, "xdg"));
    EXPECT_EQ(DefaultDirectory(), join(dir, "xdg", "jolt"));
    if (old) (void)gopp::os::Setenv("XDG_CACHE_HOME", saved);
    else (void)gopp::os::Unsetenv("XDG_CACHE_HOME");
#endif

    auto c = open();
    EXPECT_EQ(permOf(cacheDir), 0700u);
}

TEST_F(LocalCacheTest, StoreThenExtract) {
    auto c = open();
    write("lib.a", "archive");
    write("include/x.h", "header");
    ASSERT_FALSE(c->Store(fp('a'), out, {"lib.a", "include/x.h"}, "warning: x\n"));
    EXPECT_TRUE(c->Has(fp('a')));
    auto a = std::get<Artifact>(c->Read(fp('a')));
    EXPECT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.output, "warning: x\n");
    ASSERT_FALSE(c->Extract(fp('a'), join(dir, "staged")));
    EXPECT_EQ(read(join(dir, "staged/include/x.h")), "header");
}

TEST_F(LocalCacheTest, S02_ArtifactsAreSharedAcrossBuildsOfTheUser) {
    write("lib.a", "archive");
    ASSERT_FALSE(open()->Store(fp('b'), out, {"lib.a"}, ""));
    // Another build, from another checkout, opens the same cache.
    EXPECT_TRUE(open()->Has(fp('b')));
}

TEST_F(LocalCacheTest, S03_CrashWhileStoringLeavesNoPartialArtifact) {
    auto c = open();
    // A partial store by a process that no longer runs.
    mkdirs(join(cacheDir, "tmp", "999999999-dead", "files"));
    EXPECT_FALSE(c->Has(fp('c')));
    open();
    EXPECT_FALSE(exists(join(cacheDir, "tmp", "999999999-dead")));
}

TEST_F(LocalCacheTest, S04_TwoStoresOfTheSameArtifactKeepOneCopy) {
    auto c = open();
    write("lib.a", "archive");
    std::optional<std::string> e1, e2;
    gopp::sync::WaitGroup wg;
    wg.Add(2);
    gopp::go([&] {
        e1 = c->Store(fp('d'), out, {"lib.a"}, "");
        wg.Done();
    });
    gopp::go([&] {
        e2 = c->Store(fp('d'), out, {"lib.a"}, "");
        wg.Done();
    });
    wg.Wait();
    EXPECT_FALSE(e1);
    EXPECT_FALSE(e2);
    EXPECT_TRUE(c->Has(fp('d')));
    std::size_t copies = 0;
    for (const auto& e : gopp::os::ReadDir(join(cacheDir, "artifacts", "dd")).first) copies += e->Name() == fp('d');
    EXPECT_EQ(copies, 1u);
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "tmp")));
}

TEST_F(LocalCacheTest, StoredArtifactIsNeverReplaced) {
    auto c = open();
    write("lib.a", "first");
    ASSERT_FALSE(c->Store(fp('e'), out, {"lib.a"}, ""));
    write("lib.a", "second");
    ASSERT_FALSE(c->Store(fp('e'), out, {"lib.a"}, ""));
    ASSERT_FALSE(c->Extract(fp('e'), join(dir, "x")));
    EXPECT_EQ(read(join(dir, "x/lib.a")), "first");
}

TEST_F(LocalCacheTest, S05_DefaultLimitIs10PercentAtMost100GiB) {
    EXPECT_EQ(LimitFor(500ULL << 30), 50ULL << 30);
    EXPECT_EQ(LimitFor(2ULL << 40), 100ULL << 30);
}

TEST_F(LocalCacheTest, S06_LeastRecentlyUsedArtifactsAreEvictedFirst) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    sleepMs(20);
    EXPECT_TRUE(c->Has(fp('1')));  // a use: now 2 is the least recently used
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('3'), out, {"big"}, ""));
    EXPECT_TRUE(c->Has(fp('1')));
    EXPECT_FALSE(c->Has(fp('2')));
    EXPECT_TRUE(c->Has(fp('3')));
    EXPECT_LE(c->Size(), 10000u);
}

TEST_F(LocalCacheTest, S07_HeldArtifactIsNeverEvicted) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('4'), out, {"big"}, ""));
    c->Hold(fp('4'), "build-1");
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('5'), out, {"big"}, ""));
    ASSERT_FALSE(c->Store(fp('6'), out, {"big"}, ""));
    EXPECT_TRUE(c->Has(fp('4')));
    c->Release(fp('4'), "build-1");
}

// ---- the counted size (CACHE-001 rules 8 and 9): kept in the file size
// beside artifacts/, so that a store doesn't walk the cache; a walk replaces
// it when it is missing, old, or says that the limit may be crossed.

namespace {

struct Counted {
    std::uint64_t bytes = 0;
    std::int64_t walked = 0;
};

// The cache's counted size, if it has one.
std::optional<Counted> counted(const std::string& cacheDir) {
    std::string text = readFile(join(cacheDir, "size"));
    if (text.size() != 42) return std::nullopt;
    return Counted{std::stoull(text.substr(0, 20)), std::stoll(text.substr(21, 20))};
}

void setCounted(const std::string& cacheDir, Counted c) {
    writeFile(join(cacheDir, "size"), std::format("{:>20} {:>20}\n", c.bytes, c.walked));
}

std::string fpOf(int k) { return std::format("{:064x}", k); }

}  // namespace

TEST_F(LocalCacheTest, CACHE001_TheCountedSizeIsTheCachesSize) {
    auto c = open(1'000'000);
    write("big", std::string(4000, 'x'));
    write("small", "s");
    ASSERT_FALSE(c->Store(fp('1'), out, {"big", "small"}, "output"));
    ASSERT_TRUE(counted(cacheDir));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));  // already there: unchanged
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    c->AddIncludeRecord(fp('b'), {{"a.h", {}}, {"b.h", {}}});
    c->AddIncludeRecord(fp('b'), {{"c.h", {}}});
    c->MatchedIncludeRecord(fp('b'), {{"a.h", {}}, {"b.h", {}}});
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    ASSERT_FALSE(c->Extract(fp('1'), join(dir, "staged")));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    c->RemoveIncludeRecords(fp('b'));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    const std::uint64_t before = c->Size();
    EXPECT_EQ(c->Remove(fp('1')), std::optional<std::uint64_t>(before));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    EXPECT_EQ(c->Size(), 0u);
}

TEST_F(LocalCacheTest, CACHE001_AStoreUnderTheLimitDoesntWalkTheCache) {
    auto c = open(1'000'000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    auto first = counted(cacheDir);
    ASSERT_TRUE(first);
    sleepMs(5);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    auto second = counted(cacheDir);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->walked, first->walked) << "counted, not walked";
    EXPECT_GT(second->bytes, first->bytes + 4000);
    EXPECT_EQ(second->bytes, c->Size());
}

TEST_F(LocalCacheTest, CACHE001_ConcurrentStoresOfTwoProcessesKeepTheCountExact) {
    // Two caches on one directory, as two processes have: each its own
    // descriptors and locks.
    auto a = open(100'000'000);
    auto b = open(100'000'000);
    write("f", std::string(1000, 'x'));
    gopp::sync::WaitGroup wg;
    for (int k = 0; k < 64; ++k) {
        wg.Go([&, k] {
            // Some fingerprints both store: one copy is kept and counted.
            LocalCache& c = k % 2 ? *a : *b;
            ASSERT_FALSE(c.Store(fpOf(k / 2 * 2 + (k % 3 == 0)), out, {"f"}, std::string(static_cast<std::size_t>(k), 'o')));
            c.AddIncludeRecord(fpOf(1000 + k % 8), {{std::format("h{}.h", k), {}}});
        });
    }
    wg.Wait();
    ASSERT_TRUE(counted(cacheDir));
    EXPECT_EQ(counted(cacheDir)->bytes, a->Size());
}

TEST_F(LocalCacheTest, CACHE001_ACountAboveTheSizeIsCorrectedBeforeAnythingIsEvicted) {
    // As a process that died between counting a store and making it
    // visible leaves it.
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    auto was = counted(cacheDir);
    ASSERT_TRUE(was);
    setCounted(cacheDir, {was->bytes + 5000, was->walked});
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_TRUE(c->Has(fp('1'))) << "the walk found room for both";
    EXPECT_TRUE(c->Has(fp('2')));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
}

TEST_F(LocalCacheTest, CACHE001_AMissingOrDamagedCountIsCountedAgain) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    writeFile(join(cacheDir, "size"), "damaged");
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('3'), out, {"big"}, ""));  // over the limit: 1 goes
    EXPECT_FALSE(c->Contains(fp('1')));
    EXPECT_TRUE(c->Contains(fp('2')));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    removeFile(join(cacheDir, "size"));
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('4'), out, {"big"}, ""));  // 2 goes
    EXPECT_FALSE(c->Contains(fp('2')));
    EXPECT_TRUE(c->Contains(fp('3')));
    EXPECT_LE(c->Size(), 10000u);
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
}

TEST_F(LocalCacheTest, CACHE001_AnOldCountIsCountedAgain) {
    // A count below the cache's size, as content that no count saw leaves
    // it (another program's files, an older Jolt), walked more than an hour
    // ago: walked again before the next store.
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    const std::int64_t twoHoursAgo = gopp::time::Now().UnixNano() - 7'200'000'000'000LL;
    setCounted(cacheDir, {0, twoHoursAgo});
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('3'), out, {"big"}, ""));
    EXPECT_FALSE(c->Has(fp('1')));
    EXPECT_LE(c->Size(), 10000u);
    EXPECT_GT(counted(cacheDir)->walked, twoHoursAgo);
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
}

TEST_F(LocalCacheTest, CACHE001_TheCountFollowsRootsAndCleaning) {
    auto c = open(1'000'000);
    const std::string from = join(cacheDir, "tmp", std::format("{}-root", gopp::os::Getpid()));
    writeFile(join(from, "rootfs", "bin", "tool"), std::string(3000, 'r'));
    ASSERT_FALSE(c->PlaceRoot(fp('a'), from));
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
    c->RemoveAll();
    EXPECT_EQ(counted(cacheDir)->bytes, 0u);
    EXPECT_EQ(c->Size(), 0u);
}

// ---- include records (IDENT-002), which are evicted with artifacts, least
// recently used first (CACHE-001 rule 9)

namespace {

// An include record of about n bytes on disk: one header with a long path.
LocalCache::IncludeRecord bigRecord(std::size_t n, char c = 'h') {
    jolt::ident::ReadHeader h;
    h.path = std::string(n, c) + ".h";
    return {h};
}

}  // namespace

TEST_F(LocalCacheTest, CACHE001_IncludeRecordsCountTowardTheSizeLimit) {
    auto c = open(100000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    const std::uint64_t before = c->Size();
    c->AddIncludeRecord(fp('b'), bigRecord(3000));
    EXPECT_GE(c->Size(), before + 3000);
    EXPECT_LT(c->Size(), before + 3200);
}

TEST_F(LocalCacheTest, CACHE001_S06_TheLeastRecentlyUsedIncludeRecordsAreEvictedWithArtifacts) {
    auto c = open(10000);
    c->AddIncludeRecord(fp('b'), bigRecord(3000));
    sleepMs(20);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    // Over the limit with the records, not without them.
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_TRUE(c->IncludeRecords(fp('b')).empty());
    EXPECT_TRUE(c->Has(fp('1')));
    EXPECT_TRUE(c->Has(fp('2')));
    EXPECT_LE(c->Size(), 10000u);
}

// IDENT-004 rule 6: a kept fingerprint's use marks its include records used
// without reading them, while their file is the one that held its record
// first; once a record is added or moved first, it isn't, and the caller
// finds the record again.
TEST_F(LocalCacheTest, IDENT004_IncludeRecordsAreMarkedUsedWhileTheirFileIsTheSame) {
    auto c = open();
    const jolt::cache::LocalCache::IncludeRecord one = {{"a.h", {}}}, two = {{"b.h", {}}};
    EXPECT_FALSE(c->IncludeRecordsMark(fp('b')).has_value());
    c->AddIncludeRecord(fp('b'), one);
    auto mark = c->IncludeRecordsMark(fp('b'));
    ASSERT_TRUE(mark.has_value());
    EXPECT_TRUE(c->UseIncludeRecords(fp('b'), *mark));
    EXPECT_TRUE(c->UseIncludeRecords(fp('b'), *mark));  // marking it used changes neither
    EXPECT_EQ(c->IncludeRecordsMark(fp('b')), mark);
    c->AddIncludeRecord(fp('b'), two);  // now two is first
    EXPECT_FALSE(c->UseIncludeRecords(fp('b'), *mark));
    c->MatchedIncludeRecord(fp('b'), one);  // and one again, in another file
    EXPECT_FALSE(c->UseIncludeRecords(fp('b'), *mark));
    auto now = c->IncludeRecordsMark(fp('b'));
    ASSERT_TRUE(now.has_value());
    EXPECT_TRUE(c->UseIncludeRecords(fp('b'), *now));
    ASSERT_EQ(c->IncludeRecords(fp('b')).size(), 2u);
    EXPECT_EQ(c->IncludeRecords(fp('b')).front(), one);
    c->RemoveIncludeRecords(fp('b'));
    EXPECT_FALSE(c->UseIncludeRecords(fp('b'), *now));
}

TEST_F(LocalCacheTest, CACHE001_S06_AMatchedIncludeRecordIsUsed) {
    auto c = open(10000);
    const auto record = bigRecord(3000);
    c->AddIncludeRecord(fp('b'), record);
    sleepMs(20);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    c->MatchedIncludeRecord(fp('b'), record);  // a use: now 1 is the least recently used
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_EQ(c->IncludeRecords(fp('b')), std::vector<LocalCache::IncludeRecord>{record});
    EXPECT_FALSE(c->Has(fp('1')));
    EXPECT_TRUE(c->Has(fp('2')));
    EXPECT_LE(c->Size(), 10000u);
}

// A match of the record that is already first (IDENT-002: most recently
// matched first) changes nothing in the file but its time, a use (CACHE-001
// rule 9): the file isn't written again. A match of another moves it first,
// which writes the file; and so does a match after another process changed
// the file, which this process then reads again.
TEST_F(LocalCacheTest, CACHE001_MatchingTheFirstIncludeRecordOnlyMarksItUsed) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inode numbers and change times (docs/windows-port.md)";
#else
    auto c = open();
    const auto a = bigRecord(10, 'a'), b = bigRecord(10, 'b');
    c->AddIncludeRecord(fp('b'), a);
    c->AddIncludeRecord(fp('b'), b);  // b first
    const std::string file = join(cacheDir, "includes", fp('b').substr(0, 2), fp('b'));
    auto statOf = [&] {
        gopp::syscall::Stat_t st{};
        EXPECT_FALSE(gopp::syscall::Stat(file, &st));
        return st;
    };
    ASSERT_EQ(c->IncludeRecords(fp('b')), (std::vector<LocalCache::IncludeRecord>{b, a}));
    const auto before = statOf();
    sleepMs(20);
    c->MatchedIncludeRecord(fp('b'), b);
    const auto used = statOf();
    EXPECT_EQ(used.Ino, before.Ino) << "written again";
    EXPECT_GT(jolt::files::ModTimeNs(used), jolt::files::ModTimeNs(before)) << "not marked used";
    EXPECT_EQ(c->IncludeRecords(fp('b')), (std::vector<LocalCache::IncludeRecord>{b, a}));
    c->MatchedIncludeRecord(fp('b'), a);
    EXPECT_NE(statOf().Ino, before.Ino);
    EXPECT_EQ(c->IncludeRecords(fp('b')), (std::vector<LocalCache::IncludeRecord>{a, b}));
    // Another process puts b first; a match of a here reads that.
    open()->MatchedIncludeRecord(fp('b'), b);
    c->MatchedIncludeRecord(fp('b'), a);
    EXPECT_EQ(open()->IncludeRecords(fp('b')), (std::vector<LocalCache::IncludeRecord>{a, b}));
#endif
}

TEST_F(LocalCacheTest, S08_CorruptArtifactIsRemoved) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('7'), out, {"lib.a"}, ""));
    tamper(join(cacheDir, "artifacts", "77", fp('7'), "files", "lib.a"));
    auto err = c->Extract(fp('7'), join(dir, "staged"));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find(fp('7')), std::string::npos) << *err;
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('7')));
}

// ---- the roots of images (SANDBOX-008), which are local cache content as
// artifacts are (CACHE-001, ENGINE-012)

namespace {

// Places a root named after c, with a file of n bytes, as a job's unpacking
// does; the root's directory.
std::string placeRoot(LocalCache& c, const std::string& name, std::size_t n) {
    const std::string from = join(c.Dir(), "tmp", "unpacked-" + name.substr(0, 4));
    writeFile(join(from, "rootfs", "usr", "bin", "tool"), std::string(n, 'r'));
    writeFile(join(from, "config.json"), "{}");
    EXPECT_FALSE(c.PlaceRoot(name, from));
    return c.RootDir(name);
}

}  // namespace

TEST_F(LocalCacheTest, CACHE001_ARootCountsTowardTheSizeLimit) {
    auto c = open(100000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    const std::uint64_t before = c->Size();
    const std::string root = placeRoot(*c, fp('a'), 3000);
    EXPECT_EQ(root, join(cacheDir, "roots", fp('a')));
    EXPECT_TRUE(isRegular(join(root, "rootfs", "usr", "bin", "tool")));
    EXPECT_GE(c->Size(), before + 3000);
    EXPECT_LT(c->Size(), before + 3100);
}

TEST_F(LocalCacheTest, CACHE001_TheLeastRecentlyUsedRootIsEvictedAsAnArtifact) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    const std::string root = placeRoot(*c, fp('a'), 4000);
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    // A third 4000 bytes: the root, the least recently used, goes.
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_FALSE(exists(root));
    EXPECT_TRUE(c->Has(fp('1')));
    EXPECT_TRUE(c->Has(fp('2')));
    EXPECT_LE(c->Size(), 10000u);
    // Nothing of it is left behind.
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "tmp")));
    EXPECT_FALSE(c->UseRoot(fp('a')));
}

TEST_F(LocalCacheTest, CACHE001_AUsedRootIsntTheLeastRecentlyUsed) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    const std::string root = placeRoot(*c, fp('a'), 4000);
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    ASSERT_TRUE(c->UseRoot(fp('a')));  // a use, released at once: now 1 is the least recently used
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_TRUE(exists(root));
    EXPECT_FALSE(c->Has(fp('1')));
}

TEST_F(LocalCacheTest, CACHE001_ARootAJobUsesIsNeverEvicted) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    const std::string root = placeRoot(*c, fp('a'), 4000);
    auto use = c->UseRoot(fp('a'));
    ASSERT_TRUE(use);
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    ASSERT_FALSE(c->Store(fp('3'), out, {"big"}, ""));
    EXPECT_TRUE(isRegular(join(root, "rootfs", "usr", "bin", "tool")));
    EXPECT_FALSE(c->Has(fp('1')));
    // With a lower limit, as another build's, only the root would be left:
    // it stays over the limit while a job uses it (the lock is on the
    // directory, whoever opens it).
    auto other = open(3000);
    other->EvictToLimit();
    EXPECT_TRUE(exists(root));
    EXPECT_FALSE(other->Has(fp('3')));
    EXPECT_GT(other->Size(), 3000u);
    // Once no job uses it, it is evicted as any other content.
    use.reset();
    other->EvictToLimit();
    EXPECT_FALSE(exists(root));
    EXPECT_EQ(other->Size(), 0u);
}

// Rule 15 and S13: an image root that no job has used for longest is
// evicted before the artifacts used after it, when a new artifact needs
// the space; a root that a running job uses is kept, however long ago it
// was unpacked.
TEST_F(LocalCacheTest, CACHE001_S13_AnUnusedImageRootIsEvictedLikeAnArtifact) {
    auto c = open(12500);
    write("big", std::string(3000, 'x'));
    const std::string unused = placeRoot(*c, fp('a'), 3000);
    const std::string running = placeRoot(*c, fp('b'), 3000);
    auto use = c->UseRoot(fp('b'));  // a job of a running build is staged in it
    ASSERT_TRUE(use);
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    sleepMs(20);
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    sleepMs(20);
    // Over the limit: the unused root goes, the artifacts used after it
    // and the root in use stay.
    ASSERT_FALSE(c->Store(fp('3'), out, {"big"}, ""));
    EXPECT_FALSE(exists(unused));
    EXPECT_TRUE(isRegular(join(running, "rootfs", "usr", "bin", "tool")));
    for (char k : {'1', '2', '3'}) EXPECT_TRUE(c->Has(fp(k))) << k;
    EXPECT_LE(c->Size(), 12500u);
}

TEST_F(LocalCacheTest, ENGINE012_RemoveAllRemovesRootsButNotOneAJobUses) {
    auto c = open();
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    const std::string unused = placeRoot(*c, fp('a'), 3000);
    const std::string used = placeRoot(*c, fp('b'), 2000);
    auto use = c->UseRoot(fp('b'));
    ASSERT_TRUE(use);
    auto removed = c->RemoveAll();
    EXPECT_FALSE(c->Has(fp('1')));
    EXPECT_FALSE(exists(unused));
    EXPECT_TRUE(isRegular(join(used, "rootfs", "usr", "bin", "tool")));
    EXPECT_EQ(removed.in_use, std::vector<std::string>{used});
    EXPECT_TRUE(removed.held.empty());
    EXPECT_GE(removed.freed, 7000u);
    EXPECT_LT(removed.freed, 9000u);
    use.reset();
    removed = c->RemoveAll();
    EXPECT_FALSE(exists(used));
    EXPECT_TRUE(removed.in_use.empty());
    EXPECT_EQ(c->Size(), 0u);
}

// ---- staging directories (CACHE-001 rule 16, ENGINE-012)

namespace {

// A staging directory as a killed build leaves it: in jobs/, with files,
// and held by no process.
std::string leftover(const std::string& cacheDir, const std::string& where, const std::string& name, std::size_t bytes) {
    const std::string at = join(cacheDir, where, name);
    writeFile(join(at, "out", "obj.o"), std::string(bytes, 'x'));
    mkdirs(join(at, "tmp"));
    return at;
}

}  // namespace

TEST_F(LocalCacheTest, CACHE001_S14_ALeftoverStagingDirectoryIsRemovedWhenTheCacheIsOpened) {
    open();
    const std::string job = leftover(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef", 3000);
    const std::string root = leftover(cacheDir, "jobs", "root-0123456789abcdef", 1000);
    // A directory a job left without write permission is removed too.
    const std::string locked = leftover(cacheDir, "jobs", "fedcba9876543210-fedcba9876543210", 500);
    writeFile(join(locked, "out", "mod", "go.mod"), "module x\n");
    ASSERT_FALSE(gopp::os::Chmod(join(locked, "out", "mod"), 0555));
    // A file a job reads through is no staging directory: left alone.
    writeFile(join(cacheDir, "jobs", "0123456789abcdef-1-2.read"), "x");
    auto c = open();
    EXPECT_FALSE(exists(job));
    EXPECT_FALSE(exists(root));
    EXPECT_FALSE(exists(locked));
    EXPECT_TRUE(exists(join(cacheDir, "jobs", "0123456789abcdef-1-2.read")));
    EXPECT_GE(c->Reclaimed(), 4500u);
    EXPECT_LT(c->Reclaimed(), 5000u);
    // Nothing is left to reclaim.
    EXPECT_EQ(open()->Reclaimed(), 0u);
}

#if defined(__linux__)
TEST_F(LocalCacheTest, CACHE001_S14_ALeftoverStagingDirectoryWithAnImagesFilesIsRemovedWhenTheCacheIsOpened) {
    auto ids = jolt::sandbox::MachineImageIds();
    if (const auto* why = std::get_if<std::string>(&ids)) GTEST_SKIP() << "this machine can't map subordinate ids: " << *why;
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    open();
    // A Dockerfile RUN step's directory as its killed sandbox leaves it: the
    // image's files, of the image's root, the user's first subordinate id
    // (ADR-0022), which the user can't remove.
    const std::string job = leftover(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef", 1000);
    const std::string lower = join(job, "step", "lower");
    writeFile(join(lower, "etc", "passwd"), "root:x:0:0::/root:/bin/sh\n");
    ASSERT_EQ(jolt::sandbox::RunWithImageIds({"__jolt-test", "chown", "1", join(lower, "etc", "passwd"), join(lower, "etc"), lower},
                                             std::get<jolt::sandbox::ImageIds>(ids)),
              std::nullopt);
    ASSERT_TRUE(gopp::os::Remove(join(lower, "etc", "passwd")));
    auto c = open();
    EXPECT_FALSE(exists(job));
    EXPECT_EQ(open()->Reclaimed(), 0u);
}
#endif

TEST_F(LocalCacheTest, CACHE001_S16_AWorkersLeftoverStagingDirectoryIsRemovedWhenTheCacheIsOpened) {
    open();
    const std::string job = leftover(cacheDir, join("worker", "jobs"), "0123456789abcdef-0123456789abcdef", 2000);
    auto c = open();
    EXPECT_FALSE(exists(job));
    EXPECT_TRUE(isDir(join(cacheDir, "worker", "jobs")));
    EXPECT_GE(c->Reclaimed(), 2000u);
}

TEST_F(LocalCacheTest, CACHE001_S15_AStagingDirectoryThisProcessHoldsIsKept) {
    auto c = open();
    const std::string at = join(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef");
    auto made = c->NewStage(at, {"out", "tmp"});
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Stage>>(made)) << std::get<std::string>(made);
    auto stage = std::move(std::get<std::unique_ptr<Stage>>(made));
    EXPECT_EQ(stage->Path(), at);
    EXPECT_TRUE(isDir(join(at, "out")));
    EXPECT_TRUE(isDir(join(at, "tmp")));
    // Made in tmp/ and moved out held: nothing of it is left there.
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "tmp")));
    writeFile(join(at, "out", "obj.o"), std::string(4000, 'x'));
    // Neither opening the cache, nor eviction, nor removing everything
    // removes it while it is held (another LocalCache has its own lock).
    auto other = open(100);
    EXPECT_EQ(other->Reclaimed(), 0u);
    write("big", std::string(1000, 'y'));
    ASSERT_FALSE(other->Store(fp('1'), out, {"big"}, ""));
    other->EvictToLimit();
    auto removed = other->RemoveAll();
    EXPECT_LT(removed.freed, 4000u);
    EXPECT_TRUE(isRegular(join(at, "out", "obj.o")));
    // Destroying it removes it.
    stage.reset();
    EXPECT_FALSE(exists(at));
}

TEST_F(LocalCacheTest, CACHE001_S15_AStagingDirectoryAnotherProcessHoldsIsKeptUntilItIsKilled) {
    open();
    const std::string at = join(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef");
    // A running job of another build: the test program's stage, which
    // makes it as a build does and prints "staged".
    auto holder = gopp::os::exec::Command(jolt::testing::HelperProgram(), jolt::testing::helperArg, "stage", cacheDir, at, "60");
    auto [pipe, perr] = holder->StdoutPipe();
    ASSERT_FALSE(perr);
    ASSERT_FALSE(holder->Start());
    gopp::bufio::Reader lines(pipe);
    auto [first, ferr] = lines.ReadString('\n');
    ASSERT_EQ(first, "staged\n") << (ferr ? ferr.Error().view() : "");
    {
        auto c = open();
        EXPECT_EQ(c->Reclaimed(), 0u);
        c->RemoveAll();
        EXPECT_EQ(read(join(at, "out", "f")), "staged\n");
    }
    // Killed, as by the out-of-memory killer: the system releases its lock,
    // and the next open removes what it left (S14).
    ASSERT_FALSE(holder->Process->Kill());
    (void)holder->Wait();
    ASSERT_TRUE(exists(at));
    auto c = open();
    EXPECT_FALSE(exists(at));
    EXPECT_GT(c->Reclaimed(), 0u);
}

TEST_F(LocalCacheTest, CACHE001_AStagingDirectoryIsNeverFoundUnheld) {
    // Stages made, used and removed while the cache is reclaimed over and
    // over: none is removed under its job.
    auto c = open();
    std::atomic<bool> done{false};
    std::atomic<int> lost{0};
    gopp::sync::WaitGroup reclaiming, jobs;
    reclaiming.Go([&] {
        while (!done.load()) {
            (void)c->ReclaimStages();
            gopp::runtime::Gosched();
        }
    });
    for (int w = 0; w < 4; ++w) {
        jobs.Go([&, w] {
            for (int k = 0; k < 50; ++k) {
                const std::string at = join(cacheDir, "jobs", std::format("{:016x}-{:016x}", w, k));
                auto made = c->NewStage(at, {"out"});
                if (!std::holds_alternative<std::unique_ptr<Stage>>(made)) {
                    ++lost;
                    continue;
                }
                writeFile(join(at, "out", "f"), "x");
                gopp::runtime::Gosched();
                if (!isRegular(join(at, "out", "f"))) ++lost;
            }
        });
    }
    jobs.Wait();
    done = true;
    reclaiming.Wait();
    EXPECT_EQ(lost.load(), 0);
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "jobs")));
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "tmp")));
}

TEST_F(LocalCacheTest, CACHE001_EvictionRemovesLeftoverStagingDirectoriesFirst) {
    auto c = open(5000);
    const std::string job = leftover(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef", 3000);
    write("big", std::string(3000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    EXPECT_TRUE(exists(job));  // under the limit: nothing is evicted
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    EXPECT_FALSE(exists(job));
}

TEST_F(LocalCacheTest, ENGINE012_RemoveAllRemovesLeftoverStagingDirectories) {
    auto c = open();
    const std::string job = leftover(cacheDir, "jobs", "0123456789abcdef-0123456789abcdef", 3000);
    const std::string workerJob = leftover(cacheDir, join("worker", "jobs"), "0123456789abcdef-0123456789abcdef", 1000);
    auto removed = c->RemoveAll();
    EXPECT_FALSE(exists(job));
    EXPECT_FALSE(exists(workerJob));
    EXPECT_GE(removed.freed, 4000u);
}

TEST_F(LocalCacheTest, MissingOutputIsAnError) {
    auto c = open();
    auto err = c->Store(fp('8'), out, {"nothing"}, "");
    ASSERT_TRUE(err);
    EXPECT_FALSE(c->Has(fp('8')));
}

// A link shares the cache's file instead of copying it; the default stays a
// copy, which the destination's owner may change.
TEST_F(LocalCacheTest, ExtractLinksWhereAskedTo) {
    auto c = open();
    write("bin/program", "program");
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('1'), out, {"bin/program", "lib.a"}, ""));
    const std::string files = join(cacheDir, "artifacts", "11", fp('1'), "files");

    ASSERT_FALSE(c->Extract(fp('1'), join(dir, "linked"), LocalCache::Place::link));
    EXPECT_TRUE(sameFile(join(dir, "linked/bin/program"), join(files, "bin/program")));
    EXPECT_TRUE(sameFile(join(dir, "linked/lib.a"), join(files, "lib.a")));
    EXPECT_EQ(read(join(dir, "linked/bin/program")), "program");

    ASSERT_FALSE(c->ExtractFile(fp('1'), "lib.a", join(dir, "one/lib.a"), LocalCache::Place::link));
    EXPECT_TRUE(sameFile(join(dir, "one/lib.a"), join(files, "lib.a")));
    ASSERT_FALSE(c->ExtractFile(fp('1'), "bin/", join(dir, "tree"), LocalCache::Place::link));
    EXPECT_TRUE(sameFile(join(dir, "tree/program"), join(files, "bin/program")));
    // Placed again where a file is: the file is replaced, not written through.
    writeFile(join(dir, "again.a"), "old");
    ASSERT_FALSE(c->ExtractFile(fp('1'), "lib.a", join(dir, "again.a"), LocalCache::Place::link));
    EXPECT_TRUE(sameFile(join(dir, "again.a"), join(files, "lib.a")));

    ASSERT_FALSE(c->Extract(fp('1'), join(dir, "copied")));
    EXPECT_FALSE(sameFile(join(dir, "copied/lib.a"), join(files, "lib.a")));
    EXPECT_EQ(read(join(dir, "copied/lib.a")), "archive");
    // Removing the links leaves the artifact as it was.
    removeAll(join(dir, "linked"));
    ASSERT_FALSE(c->Extract(fp('1'), join(dir, "after")));
    EXPECT_EQ(read(join(dir, "after/bin/program")), "program");
}

// A corrupt artifact is found and removed when it is linked too (CACHE-001).
TEST_F(LocalCacheTest, S08_CorruptArtifactIsRemovedWhenLinked) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('9'), out, {"lib.a"}, ""));
    tamper(join(cacheDir, "artifacts", "99", fp('9'), "files", "lib.a"));
    auto err = c->Extract(fp('9'), join(dir, "staged"), LocalCache::Place::link);
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('9')));
    EXPECT_FALSE(exists(join(dir, "staged/lib.a")));
}

// ---- each file checked once, by its record (CACHE-001 rules 11-12)

// A file stored is checked as it is stored; checking it again for a
// staging reads none of its content, in this process or another.
TEST_F(LocalCacheTest, S11_StagingAnUnchangedArtifactAgainReadsNoneOfItsFiles) {
    auto c = open();
    std::vector<std::string> files;
    for (int k = 0; k < 10000; ++k) {
        files.push_back(std::format("d{}/f{}", k % 100, k));
        write(files.back(), std::format("content {}\n", k));
    }
    ASSERT_FALSE(c->Store(fp('a'), out, files, ""));
    EXPECT_EQ(c->BytesHashed(), 0u);
    ASSERT_FALSE(c->Check(fp('a')));
    ASSERT_FALSE(c->Check(fp('a')));
    ASSERT_FALSE(c->ExtractFile(fp('a'), "d7/f7", join(dir, "one")));
    EXPECT_EQ(read(join(dir, "one")), "content 7\n");
    EXPECT_EQ(c->BytesHashed(), 0u);
    auto again = open();
    ASSERT_FALSE(again->Check(fp('a')));
    EXPECT_EQ(again->BytesHashed(), 0u);
}

// One changed in place, keeping its size, is hashed again and found.
TEST_F(LocalCacheTest, S12_AStagedFileChangedInPlaceIsFoundTheNextTimeItIsStaged) {
    auto c = open();
    write("lib.a", "archive");
    write("other.a", "other");
    ASSERT_FALSE(c->Store(fp('b'), out, {"lib.a", "other.a"}, ""));
    ASSERT_FALSE(c->Check(fp('b')));
    // Past a coarse file system clock's tick, as a later write would be.
    sleepMs(20);
    {
        // Given the write permission it hasn't (CACHE-001 rule 17) first.
        const std::string lib = join(cacheDir, "artifacts", "bb", fp('b'), "files", "lib.a");
        EXPECT_EQ(permOf(lib) & 0222, 0u);
        ASSERT_FALSE(gopp::os::Chmod(lib, 0644));
        auto [f, err] = gopp::os::OpenFile(lib, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err;
        ASSERT_FALSE(f->WriteAt(gopp::as_bytes("ARCHIVE"), 0).second);
        ASSERT_FALSE(f->Close());
    }
    auto err = c->Check(fp('b'));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find(fp('b')), std::string::npos) << *err;
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('b')));
}

// A file replaced by one with the same content has a new inode: it is
// hashed again, matches, and is used.
TEST_F(LocalCacheTest, CACHE001_AReplacedFileIsHashedAgainAndKeptIfItMatches) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('c'), out, {"lib.a"}, ""));
    const std::string f = join(cacheDir, "artifacts", "cc", fp('c'), "files", "lib.a");
    writeFile(f + ".new", "archive");
    ASSERT_FALSE(gopp::os::Rename(f + ".new", f));
    ASSERT_FALSE(c->Check(fp('c')));
    EXPECT_EQ(c->BytesHashed(), 7u);
    EXPECT_TRUE(c->Has(fp('c')));
}

// A file without a record, as an artifact stored before records, is
// hashed, and recorded once its times are old enough to be trusted.
TEST_F(LocalCacheTest, CACHE001_AFileWithoutARecordIsHashedOnceItsTimesAreSettled) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('d'), out, {"lib.a"}, ""));
    removeFile(join(cacheDir, "artifacts", "dd", fp('d'), "checked"));
    sleepMs(150);
    ASSERT_FALSE(c->Check(fp('d')));
    EXPECT_EQ(c->BytesHashed(), 7u);
    ASSERT_FALSE(c->Check(fp('d')));
    EXPECT_EQ(c->BytesHashed(), 7u);
}

// ---- read-only files, placed in .jolt/out as clones, hard links or
// copies (CACHE-001 rules 11 and 17, ENGINE-004 rule 15)

namespace {

struct Ino {
    std::uint64_t dev = 0, ino = 0;
    bool operator==(const Ino&) const = default;
};

#if !defined(_WIN32)
Ino inoOf(const std::string& p) {
    gopp::syscall::Stat_t st;
    if (gopp::syscall::Stat(p, &st)) return {};
    return {static_cast<std::uint64_t>(st.Dev), static_cast<std::uint64_t>(st.Ino)};
}
#endif

}  // namespace

TEST_F(LocalCacheTest, CACHE001_AStoredFileHasNoWritePermissionAndKeepsItsExecutableFlag) {
    auto c = open();
    write("tool", "#!/bin/sh\n");
    write("data.txt", "data\n");
    ASSERT_FALSE(gopp::os::Chmod(join(out, "tool"), 0775));
    ASSERT_FALSE(gopp::os::Chmod(join(out, "data.txt"), 0664));
    ASSERT_FALSE(c->Store(fp('e'), out, {"tool", "data.txt"}, ""));
    const std::string files = join(cacheDir, "artifacts", "ee", fp('e'), "files");
    EXPECT_EQ(permOf(join(files, "tool")), 0555u);
    EXPECT_EQ(permOf(join(files, "data.txt")), 0444u);
    auto a = c->Read(fp('e'));
    ASSERT_TRUE(std::holds_alternative<Artifact>(a));
    for (const auto& f : std::get<Artifact>(a).files) EXPECT_EQ(f.executable, f.path == "tool") << f.path;
    // A copy is a file of its own, which its owner may write.
    ASSERT_FALSE(c->ExtractFile(fp('e'), "tool", join(dir, "copy/tool")));
    EXPECT_EQ(permOf(join(dir, "copy/tool")), 0755u);
    ASSERT_FALSE(c->ExtractFile(fp('e'), "data.txt", join(dir, "copy/data.txt")));
    EXPECT_EQ(permOf(join(dir, "copy/data.txt")), 0644u);
}

// On one file system that can't clone files (the tests' tmpfs), a file
// placed in .jolt/out is a hard link to the cache's read-only file; the
// change times that linking and unlinking give the cache's file are
// recorded, so that neither makes the next read hash it again.
TEST_F(LocalCacheTest, ENGINE004_AFilePlacedInJoltOutIsAHardLinkWhoseChangeTimeIsRecorded) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inode numbers and change times (docs/windows-port.md)";
#else
    auto c = open();
    write("tool", "#!/bin/sh\n");
    ASSERT_FALSE(gopp::os::Chmod(join(out, "tool"), 0755));
    ASSERT_FALSE(c->Store(fp('f'), out, {"tool"}, ""));
    const std::string cached = join(cacheDir, "artifacts", "ff", fp('f'), "files", "tool");
    const std::string placed = join(dir, "jolt-out/bin/tool");
    std::vector<LocalCache::Linked> linked;
    ASSERT_FALSE(c->ExtractFile(fp('f'), "tool", placed, LocalCache::Place::out, &linked));
    if (linked.empty()) {
        EXPECT_NE(inoOf(placed), inoOf(cached));
        GTEST_SKIP() << dir << "'s file system clones files";
    }
    ASSERT_EQ(linked.size(), 1u);
    EXPECT_EQ(linked[0].path, "tool");
    EXPECT_EQ(linked[0].at, placed);
    EXPECT_EQ(inoOf(placed), inoOf(cached));
    EXPECT_EQ(permOf(placed), 0555u);
    EXPECT_EQ(read(placed), "#!/bin/sh\n");
    // In this process and another, linking again and removing the links.
    sleepMs(20);
    ASSERT_FALSE(c->ExtractFile(fp('f'), "tool", placed + "2", LocalCache::Place::out, &linked));
    ASSERT_FALSE(c->Check(fp('f')));
    c->RemovePlaced(fp('f'), linked[0]);
    EXPECT_FALSE(exists(placed));
    auto again = open();
    ASSERT_FALSE(again->Check(fp('f')));
    again->RemovePlaced(fp('f'), linked[1]);
    ASSERT_FALSE(again->Check(fp('f')));
    EXPECT_EQ(c->BytesHashed(), 0u);
    EXPECT_EQ(again->BytesHashed(), 0u);
#endif
}

// Many files of one artifact, placed and removed as a build's .jolt/out is
// emptied, one link at a time: every new change time is recorded at once,
// for another process too, and the records still count toward the size.
TEST_F(LocalCacheTest, ENGINE004_RemovingManyPlacedLinksRecordsEachChangeTime) {
    std::vector<std::string> files;
    for (int k = 0; k < 400; ++k) {
        files.push_back(std::format("install/include/h{}.h", k));
        write(files.back(), std::format("// {}\n", k));
    }
    {
        auto c = open();
        ASSERT_FALSE(c->Store(fp('e'), out, files, ""));
        const std::string placed = join(dir, "jolt-out/install");
        std::vector<LocalCache::Linked> linked;
        ASSERT_FALSE(c->ExtractFile(fp('e'), "install/", placed, LocalCache::Place::out, &linked));
        if (linked.empty()) GTEST_SKIP() << dir << "'s file system clones files";
        ASSERT_EQ(linked.size(), files.size());
        sleepMs(20);
        // Half of them, then a store that walks the cache (its count is
        // old), then the rest: every record appended is counted, whether
        // the walk found it or not.
        const std::size_t half = linked.size() / 2;
        for (std::size_t k = 0; k < half; ++k) c->RemovePlaced(fp('e'), linked[k]);
        setCounted(cacheDir, {counted(cacheDir)->bytes, gopp::time::Now().UnixNano() - 7'200'000'000'000LL});
        write("walk", "w");
        ASSERT_FALSE(c->Store(fp('d'), out, {"walk"}, ""));
        EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
        for (std::size_t k = half; k < linked.size(); ++k) c->RemovePlaced(fp('e'), linked[k]);
        for (const auto& l : linked) EXPECT_FALSE(exists(l.at));
        EXPECT_EQ(counted(cacheDir)->bytes, c->Size());
        auto other = open();
        ASSERT_FALSE(other->Check(fp('e')));
        EXPECT_EQ(other->BytesHashed(), 0u) << "the records of the other cache were on disk";
        ASSERT_FALSE(c->Check(fp('e')));
        EXPECT_EQ(c->BytesHashed(), 0u);
    }
    EXPECT_EQ(counted(cacheDir)->bytes, open()->Size());
}

// Many jobs staging the files of one artifact by hard link: each link and
// its removal change the files' change time, which their records take, so
// that no job's staging hashes them again; the records are written now and
// then and when the cache is closed, not for each job (CACHE-001 rule 11).
TEST_F(LocalCacheTest, CACHE001_StagingManyJobsByHardLinkHashesNoFileAgain) {
    std::vector<std::string> files;
    for (int k = 0; k < 200; ++k) {
        files.push_back(std::format("include/h{}.h", k));
        write(files.back(), std::format("// {}\n", k));
    }
    const std::string record = join(cacheDir, "artifacts", "ee", fp('e'), "checked");
    {
        auto c = open();
        ASSERT_FALSE(c->Store(fp('e'), out, files, ""));
        ASSERT_FALSE(c->Check(fp('e')));
        const std::uint64_t hashed = c->BytesHashed();
        auto [before, berr] = gopp::os::Stat(record);
        ASSERT_FALSE(berr) << berr;
        for (int j = 0; j < 30; ++j) {
            auto made = c->NewStage(join(cacheDir, "jobs", std::format("job-{}", j)), {"out", "tmp"});
            ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Stage>>(made));
            auto stage = std::move(std::get<std::unique_ptr<Stage>>(made));
            for (const auto& f : files) ASSERT_FALSE(c->ExtractFile(fp('e'), f, join(stage->Path(), "deps", f), LocalCache::Place::link));
            ASSERT_FALSE(c->Check(fp('e')));
        }
        EXPECT_EQ(c->BytesHashed(), hashed) << "a job's staging hashed the files again";
        auto [after, aerr] = gopp::os::Stat(record);
        ASSERT_FALSE(aerr) << aerr;
        EXPECT_EQ(after->ModTime().UnixNano(), before->ModTime().UnixNano()) << "the records were written for a job";
    }
    // Closed: the records on disk are the files' as they are.
    auto c = open();
    ASSERT_FALSE(c->Check(fp('e')));
    EXPECT_EQ(c->BytesHashed(), 0u);
}

// A write through a staged link, the size and modification time kept, is
// found: it changed the file's change time after the link's, so the link's
// removal doesn't record it, and the next read hashes the file (CACHE-001
// rules 11, 12).
TEST_F(LocalCacheTest, CACHE001_AWriteThroughAStagedLinkIsFoundCorrupt) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('b'), out, {"lib.a"}, ""));
    ASSERT_FALSE(c->Check(fp('b')));
    {
        auto made = c->NewStage(join(cacheDir, "jobs", "job"), {"out", "tmp"});
        ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Stage>>(made));
        auto stage = std::move(std::get<std::unique_ptr<Stage>>(made));
        const std::string at = join(stage->Path(), "deps", "lib.a");
        ASSERT_FALSE(c->ExtractFile(fp('b'), "lib.a", at, LocalCache::Place::link));
        // Past a coarse file system clock's tick, as the job runs after
        // its staging.
        sleepMs(20);
        auto [fi, serr] = gopp::os::Stat(at);
        ASSERT_FALSE(serr) << serr;
        ASSERT_FALSE(gopp::os::Chmod(at, 0644));
        auto [f, err] = gopp::os::OpenFile(at, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err;
        ASSERT_FALSE(f->WriteAt(gopp::as_bytes("ARCHIVE"), 0).second);
        ASSERT_FALSE(f->Close());
        ASSERT_FALSE(gopp::os::Chtimes(at, fi->ModTime(), fi->ModTime()));
    }
    auto err = c->Check(fp('b'));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
}

// A placed hard link written to, after it is given write permission,
// corrupts the cache's file: removing the link doesn't record that, and the
// next read finds the artifact corrupt (CACHE-001 rules 11 to 13).
TEST_F(LocalCacheTest, ENGINE004_AWriteToAPlacedHardLinkIsFoundCorrupt) {
    auto c = open();
    write("app", "app\n");
    ASSERT_FALSE(c->Store(fp('1'), out, {"app"}, ""));
    const std::string placed = join(dir, "jolt-out/app");
    std::vector<LocalCache::Linked> linked;
    ASSERT_FALSE(c->ExtractFile(fp('1'), "app", placed, LocalCache::Place::out, &linked));
    if (linked.empty()) GTEST_SKIP() << dir << "'s file system clones files";
    sleepMs(20);
    ASSERT_FALSE(gopp::os::Chmod(placed, 0644));
    {
        auto [f, err] = gopp::os::OpenFile(placed, gopp::os::O_WRONLY_ | gopp::os::O_APPEND_, 0);
        ASSERT_FALSE(err) << err;
        ASSERT_FALSE(f->WriteString("x").second);
        ASSERT_FALSE(f->Close());
    }
    c->RemovePlaced(fp('1'), linked[0]);
    auto err = c->Check(fp('1'));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('1')));
}

// Where the cache's file system isn't the destination's, a copy, which
// keeps the executable flag.
TEST_F(LocalCacheTest, ENGINE004_AFilePlacedOnAnotherFileSystemIsACopy) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inode numbers and change times (docs/windows-port.md)";
#else
    auto c = open();
    write("tool", "#!/bin/sh\n");
    ASSERT_FALSE(gopp::os::Chmod(join(out, "tool"), 0755));
    ASSERT_FALSE(c->Store(fp('2'), out, {"tool"}, ""));
    const std::string home(gopp::os::Getenv("HOME").view());
    if (home.empty()) GTEST_SKIP() << "no HOME";
    const std::string other = join(home, ".cache", "jolt-tests", "place-" + std::to_string(gopp::os::Getpid()));
    mkdirs(other);
    const std::string cached = join(cacheDir, "artifacts", "22", fp('2'), "files", "tool");
    if (inoOf(other).dev == inoOf(cached).dev) {
        removeAll(other);
        GTEST_SKIP() << other << " is on the cache's file system";
    }
    std::vector<LocalCache::Linked> linked;
    ASSERT_FALSE(c->ExtractFile(fp('2'), "tool", join(other, "tool"), LocalCache::Place::out, &linked));
    EXPECT_TRUE(linked.empty());
    EXPECT_NE(inoOf(join(other, "tool")), inoOf(cached));
    EXPECT_EQ(read(join(other, "tool")), "#!/bin/sh\n");
    EXPECT_EQ(permOf(join(other, "tool")), 0755u);
    removeAll(other);
#endif
}

// ---- symbolic links (CACHE-004)

namespace {

class LinksInLocalCacheTest : public LocalCacheTest {
protected:
    void link(const std::string& rel, const std::string& target) {
        mkdirs(jolt::paths::Dir(join(out, rel)).str());
        createLink(target, join(out, rel));
    }
    static FileEntry file(const std::string& path) { return FileEntry{path, 1, {}, false}; }
    static FileEntry symlink(const std::string& path, const std::string& target) {
        FileEntry e;
        e.path = path;
        e.link_target = target;
        return e;
    }
};

}  // namespace

TEST_F(LinksInLocalCacheTest, CACHE004_S01_ALinkIsStoredAndPlacedAsALinkNeverFollowed) {
    auto c = open();
    write("bin/busybox", "busybox");
    link("bin/sh", "busybox");
    ASSERT_FALSE(c->Store(fp('a'), out, {"bin/busybox", "bin/sh"}, ""));
    auto a = std::get<Artifact>(c->Read(fp('a')));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_FALSE(a.files[0].IsLink());
    EXPECT_EQ(a.files[1].path, "bin/sh");
    EXPECT_EQ(a.files[1].link_target, "busybox");
    EXPECT_EQ(a.files[1].size, 0u);
    // Copied and linked placements both recreate it as a link.
    for (auto place : {LocalCache::Place::copy, LocalCache::Place::link}) {
        std::string to = join(dir, (place == LocalCache::Place::copy ? "copied" : "linked"));
        ASSERT_FALSE(c->Extract(fp('a'), to, place));
        ASSERT_TRUE(isSymlink(join(to, "bin/sh")));
        EXPECT_EQ(readLink(join(to, "bin/sh")), std::string("busybox"));
        EXPECT_EQ(read(join(to, "bin/sh")), "busybox");
    }
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/sh", join(dir, "one/sh")));
    EXPECT_EQ(readLink(join(dir, "one/sh")), std::string("busybox"));
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/", join(dir, "dir")));
    EXPECT_EQ(readLink(join(dir, "dir/sh")), std::string("busybox"));
    // Placed again over an earlier placement: replaced.
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/sh", join(dir, "one/sh")));
    EXPECT_EQ(readLink(join(dir, "one/sh")), std::string("busybox"));
}

// Windows gives a link's target back with '\\': the manifest has it with '/'
// (DSL-002 rule 10), and the stored link is still the one it lists.
TEST_F(LinksInLocalCacheTest, CACHE004_ALinkIntoAnotherDirectoryIsStoredAndPlaced) {
    auto c = open();
    write("share/data/a.txt", "a");
    link("lib/a.txt", "../share/data/a.txt");
    ASSERT_FALSE(c->Store(fp('a'), out, {"lib/a.txt", "share/data/a.txt"}, ""));
    auto a = std::get<Artifact>(c->Read(fp('a')));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[0].link_target, "../share/data/a.txt");
    const std::string to = join(dir, "placed");
    ASSERT_FALSE(c->Extract(fp('a'), to, LocalCache::Place::copy));
    EXPECT_EQ(read(join(to, "lib/a.txt")), "a");
    EXPECT_TRUE(c->Has(fp('a')));
}

TEST_F(LinksInLocalCacheTest, CACHE004_ALinkToADirectoryPlacedAfterItLeadsToItsFiles) {
    auto c = open();
    write("usr/lib/a.txt", "a");
    link("lib", "usr/lib");
    ASSERT_FALSE(c->Store(fp('a'), out, {"lib", "usr/lib/a.txt"}, ""));
    const std::string to = join(dir, "placed");
    ASSERT_FALSE(c->Extract(fp('a'), to, LocalCache::Place::copy));
    EXPECT_EQ(read(join(to, "lib/a.txt")), "a");
    EXPECT_TRUE(c->Has(fp('a')));
}

TEST_F(LinksInLocalCacheTest, CACHE004_ALinkCountsZeroBytesTowardTheLimit) {
    auto c = open();
    write("bin/busybox", std::string(100000, 'x'));
    std::vector<std::string> files{"bin/busybox"};
    for (int k = 0; k < 50; ++k) {
        link("bin/l" + std::to_string(k), "busybox");
        files.push_back("bin/l" + std::to_string(k));
    }
    ASSERT_FALSE(c->Store(fp('b'), out, files, ""));
    EXPECT_LT(c->Size(), 150000u) << "the links' targets aren't counted";
    auto freed = c->Remove(fp('b'));
    ASSERT_TRUE(freed);
    EXPECT_LT(*freed, 150000u);
}

TEST_F(LinksInLocalCacheTest, CACHE004_S04_S05_S06_ALinkThatBreaksTheTargetRuleFailsTheStore) {
    struct Case {
        std::string target, why;
    };
    int k = 0;
    for (const auto& c : std::vector<Case>{{"/bin/busybox", "isn't relative"}, {"../../busybox", "outside the artifact"}, {"ash", "names nothing"}}) {
        removeAll(out);
        write("bin/busybox", "busybox");
        link("bin/sh", c.target);
        auto cache = open();
        auto err = cache->Store(fp(static_cast<char>('0' + k++)), out, {"bin/busybox", "bin/sh"}, "");
        ASSERT_TRUE(err) << c.target;
        EXPECT_NE(err->find("\"bin/sh\""), std::string::npos) << *err;
        EXPECT_NE(err->find("\"" + c.target + "\""), std::string::npos) << *err;
        EXPECT_NE(err->find(c.why), std::string::npos) << *err;
    }
    EXPECT_TRUE(isEmptyDir(join(cacheDir, "tmp")));
}

TEST_F(LinksInLocalCacheTest, CACHE004_S07_ALinkToADirectoryIsStored) {
    auto c = open();
    write("usr/lib/libc.so", "libc");
    link("lib", "usr/lib");
    ASSERT_FALSE(c->Store(fp('c'), out, {"usr/lib/libc.so", "lib"}, ""));
    ASSERT_FALSE(c->Extract(fp('c'), join(dir, "staged")));
    EXPECT_EQ(readLink(join(dir, "staged/lib")), std::string("usr/lib"));
    EXPECT_EQ(read(join(dir, "staged/lib/libc.so")), "libc");
}

TEST_F(LinksInLocalCacheTest, CACHE004_ALinkWhoseStoredTargetChangedIsCorrupt) {
    auto c = open();
    write("bin/busybox", "busybox");
    link("bin/sh", "busybox");
    ASSERT_FALSE(c->Store(fp('d'), out, {"bin/busybox", "bin/sh"}, ""));
    std::string stored = join(cacheDir, "artifacts", "dd", fp('d'), "files", "bin/sh");
    removeFile(stored);
    createLink("elsewhere", stored);
    auto err = c->Extract(fp('d'), join(dir, "staged"));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('d')));
}

TEST_F(LinksInLocalCacheTest, CACHE004_TargetRule) {
    // Relative, inside the artifact, naming a file or directory of it.
    EXPECT_FALSE(CheckLinks({file("bin/busybox"), symlink("bin/sh", "busybox")}));
    EXPECT_FALSE(CheckLinks({file("bin/busybox"), symlink("sbin/sh", "../bin/busybox")}));
    EXPECT_FALSE(CheckLinks({file("usr/lib/libc.so"), symlink("lib", "usr/lib"), symlink("lib64", "./usr/lib/")}));
    // A chain names what its last link names; through a directory link too.
    EXPECT_FALSE(CheckLinks({file("bin/busybox"), symlink("bin/sh", "ash"), symlink("bin/ash", "busybox")}));
    EXPECT_FALSE(CheckLinks({file("usr/lib/libc.so"), symlink("lib", "usr/lib"), symlink("libc", "lib/libc.so")}));
    EXPECT_EQ(ResolveLink({file("usr/lib/libc.so"), symlink("lib", "usr/lib"), symlink("libc", "lib/libc.so")}, "libc"), "usr/lib/libc.so");
    EXPECT_EQ(ResolveLink({file("bin/busybox"), symlink("bin/sh", "busybox")}, "bin/busybox"), std::nullopt);

    auto broken = [](std::vector<FileEntry> entries) { return CheckLinks(entries).value_or("(kept the rule)"); };
    EXPECT_NE(broken({file("a"), symlink("l", "/a")}).find("isn't relative"), std::string::npos);
    EXPECT_NE(broken({file("a"), symlink("d/l", "../../a")}).find("outside the artifact"), std::string::npos);
    // Out and back in still leaves the artifact on the way.
    EXPECT_NE(broken({file("d/a"), symlink("d/l", "../../d/a")}).find("outside the artifact"), std::string::npos);
    EXPECT_NE(broken({file("a"), symlink("l", "b")}).find("names nothing"), std::string::npos);
    // A cycle names nothing, as does a chain that ends in one.
    EXPECT_NE(broken({file("a"), symlink("x", "y"), symlink("y", "x")}).find("names nothing"), std::string::npos);
    EXPECT_NE(broken({file("a"), symlink("s", "s")}).find("names nothing"), std::string::npos);
    EXPECT_NE(broken({file("a"), symlink("l", "x"), symlink("x", "y"), symlink("y", "x")}).find("names nothing"), std::string::npos);
    // A file isn't a directory to go through.
    EXPECT_NE(broken({file("a"), file("b"), symlink("l", "a/../b")}).find("names nothing"), std::string::npos);
    // The first broken link by path is named.
    EXPECT_NE(broken({file("a"), symlink("m", "/x"), symlink("l", "/y")}).find("\"l\""), std::string::npos);
}

TEST_F(LinksInLocalCacheTest, CACHE004_S13_S14_WhatALinkNeedsBesideItWhereItIsPlaced) {
    auto needs = [](std::vector<FileEntry> entries, const std::string& path) {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& n : LinkNeeds(entries, path)) out.emplace_back(n.path, n.at);
        return out;
    };
    using Needs = std::vector<std::pair<std::string, std::string>>;
    // A file beside the link.
    EXPECT_EQ(needs({file("install/bin/protoc-3.21.12.0"), symlink("install/bin/protoc", "protoc-3.21.12.0")}, "install/bin/protoc"),
              (Needs{{"install/bin/protoc-3.21.12.0", "protoc-3.21.12.0"}}));
    // A chain: each link of it, and what the last names.
    EXPECT_EQ(needs({file("lib/libfoo.so.1.2.3"), symlink("lib/libfoo.so.1", "libfoo.so.1.2.3"), symlink("lib/libfoo.so", "libfoo.so.1")}, "lib/libfoo.so"),
              (Needs{{"lib/libfoo.so.1", "libfoo.so.1"}, {"lib/libfoo.so.1.2.3", "libfoo.so.1.2.3"}}));
    // Up and across.
    EXPECT_EQ(needs({file("bin/busybox"), symlink("sbin/sh", "../bin/busybox")}, "sbin/sh"), (Needs{{"bin/busybox", "../bin/busybox"}}));
    // Through a link to a directory: the link, then the file where the OS
    // finds it, below what that link names.
    EXPECT_EQ(needs({file("usr/lib/libc.so"), symlink("lib", "usr/lib"), symlink("libc", "lib/libc.so")}, "libc"),
              (Needs{{"lib", "lib"}, {"usr/lib/libc.so", "usr/lib/libc.so"}}));
    // A directory: everything below it.
    EXPECT_EQ(needs({file("usr/lib/a"), file("usr/lib/b/c"), file("usr/x"), symlink("lib", "usr/lib")}, "lib"),
              (Needs{{"usr/lib", "usr/lib"}, {"usr/lib/a", "usr/lib/a"}, {"usr/lib/b/c", "usr/lib/b/c"}}));
    // Not a link, or one that breaks the target rule: nothing.
    EXPECT_TRUE(needs({file("bin/busybox"), symlink("bin/sh", "busybox")}, "bin/busybox").empty());
    EXPECT_TRUE(needs({file("bin/busybox"), symlink("bin/sh", "ash")}, "bin/sh").empty());
    EXPECT_TRUE(needs({file("bin/busybox"), symlink("bin/sh", "/bin/busybox")}, "bin/sh").empty());
    EXPECT_TRUE(needs({file("a"), symlink("x", "y"), symlink("y", "x")}, "x").empty());
}

TEST_F(LinksInLocalCacheTest, CACHE004_S13_S14_PlacingALinkByNamePlacesWhatItNames) {
    auto c = open();
    write("install/bin/protoc-3.21.12.0", "protoc");
    link("install/bin/protoc", "protoc-3.21.12.0");
    write("lib/libfoo.so.1.2.3", "foo");
    link("lib/libfoo.so.1", "libfoo.so.1.2.3");
    link("lib/libfoo.so", "libfoo.so.1");
    write("bin/busybox", "busybox");
    link("sbin/sh", "../bin/busybox");
    write("other", "not placed");
    ASSERT_FALSE(c->Store(fp('e'), out,
                          {"install/bin/protoc-3.21.12.0", "install/bin/protoc", "lib/libfoo.so.1.2.3", "lib/libfoo.so.1", "lib/libfoo.so", "bin/busybox",
                           "sbin/sh", "other"},
                          ""));
    for (auto place : {LocalCache::Place::copy, LocalCache::Place::link}) {
        const std::string at = join(dir, place == LocalCache::Place::copy ? "copied" : "linked");
        // At its path, as a tool's or a dependency's files are placed, and
        // in .jolt/out.
        ASSERT_FALSE(c->ExtractFile(fp('e'), "install/bin/protoc", join(at, "install/bin/protoc"), place));
        EXPECT_EQ(readLink(join(at, "install/bin/protoc")), std::string("protoc-3.21.12.0"));
        EXPECT_TRUE(isRegular(join(at, "install/bin/protoc-3.21.12.0")));
        EXPECT_EQ(read(join(at, "install/bin/protoc")), "protoc");
        // A chain: each link, and the file.
        ASSERT_FALSE(c->ExtractFile(fp('e'), "lib/libfoo.so", join(at, "lib/libfoo.so"), place));
        EXPECT_EQ(readLink(join(at, "lib/libfoo.so")), std::string("libfoo.so.1"));
        EXPECT_EQ(readLink(join(at, "lib/libfoo.so.1")), std::string("libfoo.so.1.2.3"));
        EXPECT_TRUE(isRegular(join(at, "lib/libfoo.so.1.2.3")));
        EXPECT_EQ(read(join(at, "lib/libfoo.so")), "foo");
        // Up and across, below where the artifact's root is placed.
        ASSERT_FALSE(c->ExtractFile(fp('e'), "sbin/sh", join(at, "sbin/sh"), place));
        EXPECT_EQ(read(join(at, "sbin/sh")), "busybox");
        // Nothing else.
        EXPECT_FALSE(exists(join(at, "other")));
    }
    // Placed under another name: what it names goes no further than beside
    // it.
    ASSERT_FALSE(c->ExtractFile(fp('e'), "install/bin/protoc", join(dir, "renamed/protoc")));
    EXPECT_EQ(read(join(dir, "renamed/protoc")), "protoc");
    ASSERT_FALSE(c->ExtractFile(fp('e'), "sbin/sh", join(dir, "elsewhere/sh")));
    EXPECT_TRUE(isSymlink(join(dir, "elsewhere/sh")));
    EXPECT_FALSE(exists(join(dir, "bin/busybox")));
    // A directory output places what its links name too.
    ASSERT_FALSE(c->ExtractFile(fp('e'), "sbin/", join(dir, "tree/sbin")));
    EXPECT_EQ(read(join(dir, "tree/sbin/sh")), "busybox");
}

TEST_F(LinksInLocalCacheTest, CACHE004_S11_S12_UnpackingRewritesAnAbsoluteTargetAsTheRelativeTargetOfTheSamePath) {
    EXPECT_EQ(RelativeLinkTarget("bin/sh", "/bin/busybox"), "busybox");
    EXPECT_EQ(RelativeLinkTarget("lib", "/usr/lib"), "usr/lib");
    EXPECT_EQ(RelativeLinkTarget("lib", "/usr/lib/"), "usr/lib");
    EXPECT_EQ(RelativeLinkTarget("usr/sbin/sh", "/bin/busybox"), "../../bin/busybox");
    EXPECT_EQ(RelativeLinkTarget("usr/lib/x/l", "/usr/lib/y/z"), "../y/z");
    EXPECT_EQ(RelativeLinkTarget("bin/sh", "//bin/./busybox"), "busybox");
    EXPECT_EQ(RelativeLinkTarget("bin/sh", "/usr/../bin/busybox"), "busybox");
    // The link's own directory, and the root.
    EXPECT_EQ(RelativeLinkTarget("bin/self", "/bin"), ".");
    EXPECT_EQ(RelativeLinkTarget("root", "/"), ".");
    EXPECT_EQ(RelativeLinkTarget("bin/root", "/"), "..");
    // A climb above the root stays a climb out of it, which the target
    // rule refuses.
    EXPECT_EQ(RelativeLinkTarget("bin/sh", "/../etc/passwd"), "../../etc/passwd");
    EXPECT_EQ(RelativeLinkTarget("sh", "/../../bin/sh"), "../../bin/sh");
    EXPECT_NE(CheckLinks({file("etc/passwd"), symlink("bin/sh", RelativeLinkTarget("bin/sh", "/../etc/passwd"))}).value_or("").find("outside the artifact"),
              std::string::npos);
    EXPECT_FALSE(CheckLinks({file("bin/busybox"), symlink("bin/sh", RelativeLinkTarget("bin/sh", "/bin/busybox"))}));
}

TEST_F(LinksInLocalCacheTest, CACHE004_S10_WhereLinksCantBeMadeALinkIsPlacedAsACopyOfWhatItNames) {
    // The copy a Windows worker places when it may not create links,
    // exercised here directly: a chain, and a directory with a link in it.
    auto c = open();
    write("bin/busybox", "busybox");
    write("usr/lib/libc.so", "libc");
    link("bin/sh", "busybox");
    link("bin/ash", "sh");
    link("usr/lib/libc.so.6", "libc.so");
    link("lib", "usr/lib");
    std::vector<std::string> files{"bin/busybox", "bin/sh", "bin/ash", "usr/lib/libc.so", "usr/lib/libc.so.6", "lib"};
    ASSERT_FALSE(c->Store(fp('e'), out, files, ""));
    auto a = std::get<Artifact>(c->Read(fp('e')));
    const std::string stored = join(cacheDir, "artifacts", "ee", fp('e'), "files");
    auto source = [&](const FileEntry& e) { return join(stored, e.path); };
    ASSERT_FALSE(PlaceLinkCopy(a.files, "bin/ash", join(dir, "w/bin/ash"), source));
    EXPECT_FALSE(isSymlink(join(dir, "w/bin/ash")));
    EXPECT_EQ(read(join(dir, "w/bin/ash")), "busybox");
    ASSERT_FALSE(PlaceLinkCopy(a.files, "lib", join(dir, "w/lib"), source));
    EXPECT_FALSE(isSymlink(join(dir, "w/lib")));
    EXPECT_EQ(read(join(dir, "w/lib/libc.so")), "libc");
    EXPECT_FALSE(isSymlink(join(dir, "w/lib/libc.so.6")));
    EXPECT_EQ(read(join(dir, "w/lib/libc.so.6")), "libc");
    // A link to a directory that holds it nests without end: an error.
    write("d/f", "f");
    std::vector<FileEntry> loop{file("d/f"), symlink("d/up", "..")};
    auto err = PlaceLinkCopy(loop, "d/up", join(dir, "loop"), [&](const FileEntry& e) { return join(out, e.path); });
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("\"d/up\""), std::string::npos) << *err;
}

// ---- empty directories (CACHE-005)

namespace {

class EmptyDirsInLocalCacheTest : public LocalCacheTest {
protected:
    void mkdir(const std::string& rel) { mkdirs(join(out, rel)); }
    static FileEntry file(const std::string& path) { return FileEntry{path, 1, {}, false}; }
    static FileEntry directory(const std::string& path) {
        FileEntry e;
        e.path = path;
        e.directory = true;
        return e;
    }
    static FileEntry symlink(const std::string& path, const std::string& target) {
        FileEntry e;
        e.path = path;
        e.link_target = target;
        return e;
    }
    static bool emptyDir(const std::string& p) {
        auto [fi, err] = gopp::os::Lstat(p);
        return !err && fi->IsDir() && isEmptyDir(p);
    }
};

}  // namespace

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_S01_AnEmptyDirectoryIsStoredByItsPathAndPlacedEmpty) {
    auto c = open();
    write("bin/busybox", "busybox");
    mkdir("tmp");
    mkdir("usr/lib");
    ASSERT_FALSE(c->Store(fp('a'), out, {"bin/busybox", "tmp", "usr/lib"}, ""));
    auto a = std::get<Artifact>(c->Read(fp('a')));
    ASSERT_EQ(a.files.size(), 3u);
    EXPECT_TRUE(a.files[0].IsFile());
    EXPECT_EQ(a.files[1].path, "tmp");
    EXPECT_TRUE(a.files[1].IsDirectory());
    EXPECT_FALSE(a.files[1].IsFile());
    EXPECT_EQ(a.files[1].size, 0u);
    EXPECT_EQ(a.files[1].hash, jolt::ident::Digest{});
    EXPECT_FALSE(a.files[1].executable);
    EXPECT_EQ(a.files[2].path, "usr/lib");
    EXPECT_TRUE(a.files[2].IsDirectory());
    for (auto place : {LocalCache::Place::copy, LocalCache::Place::link}) {
        std::string to = join(dir, (place == LocalCache::Place::copy ? "copied" : "linked"));
        ASSERT_FALSE(c->Extract(fp('a'), to, place));
        EXPECT_TRUE(emptyDir(join(to, "tmp")));
        EXPECT_TRUE(emptyDir(join(to, "usr/lib")));
        EXPECT_EQ(read(join(to, "bin/busybox")), "busybox");
    }
    // One empty directory, and every entry below a directory output.
    ASSERT_FALSE(c->ExtractFile(fp('a'), "tmp", join(dir, "one/tmp")));
    EXPECT_TRUE(emptyDir(join(dir, "one/tmp")));
    ASSERT_FALSE(c->ExtractFile(fp('a'), "usr/", join(dir, "usr")));
    EXPECT_TRUE(emptyDir(join(dir, "usr/lib")));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_TheManifestKeepsEmptyDirectoriesBesideFilesAndLinks) {
    auto c = open();
    write("bin/busybox", "busybox");
    createLink("usr/lib", join(out, "lib"));
    mkdir("usr/lib");
    mkdir("a dir with spaces");
    ASSERT_FALSE(c->Store(fp('e'), out, {"a dir with spaces", "bin/busybox", "lib", "usr/lib"}, "out\n"));
    // Read again from the manifest on disk, by a second cache object.
    auto again = open();
    auto a = std::get<Artifact>(again->Read(fp('e')));
    ASSERT_EQ(a.files.size(), 4u);
    EXPECT_EQ(a.files[0].path, "a dir with spaces");
    EXPECT_TRUE(a.files[0].IsDirectory());
    EXPECT_TRUE(a.files[1].IsFile());
    EXPECT_EQ(a.files[1].size, 7u);
    EXPECT_TRUE(a.files[2].IsLink());
    EXPECT_EQ(a.files[2].link_target, "usr/lib");
    EXPECT_TRUE(a.files[3].IsDirectory());
    EXPECT_EQ(a.output, "out\n");
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_AnEmptyDirectoryCountsZeroBytesTowardTheLimit) {
    auto c = open();
    std::vector<std::string> files;
    for (int k = 0; k < 200; ++k) {
        mkdir("d" + std::to_string(k));
        files.push_back("d" + std::to_string(k));
    }
    ASSERT_FALSE(c->Store(fp('f'), out, files, ""));
    const std::string art = join(cacheDir, "artifacts", "ff", fp('f'));
    std::uint64_t meta = fileSize(join(art, "manifest")) + fileSize(join(art, "output")) + fileSize(join(art, "used"));
    EXPECT_EQ(c->Size(), meta) << "only the manifest counts, not the directories";
    auto freed = c->Remove(fp('f'));
    ASSERT_TRUE(freed);
    EXPECT_EQ(*freed, meta);
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_AnEmptyDirectoryWithAnEntryBelowItFailsTheStore) {
    auto c = open();
    write("tmp/x", "x");
    auto err = c->Store(fp('b'), out, {"tmp", "tmp/x"}, "");
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("\"tmp\""), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('b')));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_S03_ALinkMayNameAnEmptyDirectory) {
    EXPECT_FALSE(CheckLinks({directory("usr/lib"), symlink("lib", "usr/lib")}));
    EXPECT_EQ(ResolveLink({directory("usr/lib"), symlink("lib", "usr/lib")}, "lib"), std::optional<std::string>("usr/lib"));
    EXPECT_FALSE(CheckLinks({directory("usr/lib"), symlink("usr/l", "lib")}));
    EXPECT_FALSE(CheckLinks({directory("tmp"), symlink("t", "tmp/.")}));
    // An empty directory holds nothing for a link to name below it.
    EXPECT_TRUE(CheckLinks({directory("usr/lib"), symlink("x", "usr/lib/libc.so")}));
    // Without the empty directory, the link names nothing.
    EXPECT_TRUE(CheckLinks({file("bin/busybox"), symlink("lib", "usr/lib")}));

    auto c = open();
    mkdir("usr/lib");
    createLink("usr/lib", join(out, "lib"));
    ASSERT_FALSE(c->Store(fp('c'), out, {"lib", "usr/lib"}, ""));
    ASSERT_FALSE(c->Extract(fp('c'), join(dir, "placed")));
    EXPECT_EQ(readLink(join(dir, "placed/lib")), std::string("usr/lib"));
    EXPECT_TRUE(isDir(join(dir, "placed/lib")));
    EXPECT_TRUE(emptyDir(join(dir, "placed/usr/lib")));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_ALinkCopyOfAnEmptyDirectoryIsAnEmptyDirectory) {
    std::vector<FileEntry> entries{directory("usr/lib"), symlink("lib", "usr/lib"), directory("opt/a/empty"), symlink("o", "opt")};
    ASSERT_FALSE(PlaceLinkCopy(entries, "lib", join(dir, "copy/lib"), [&](const FileEntry& e) { return join(out, e.path); }));
    EXPECT_TRUE(emptyDir(join(dir, "copy/lib")));
    ASSERT_FALSE(PlaceLinkCopy(entries, "o", join(dir, "copy/o"), [&](const FileEntry& e) { return join(out, e.path); }));
    EXPECT_TRUE(emptyDir(join(dir, "copy/o/a/empty")));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_S04_AnEmptyDirectoryIsIdentifiedByItsPathAlone) {
    // ContentDigest: one digest for every empty directory, unlike a file's
    // or a link's.
    auto d1 = ContentDigest(directory("tmp"));
    EXPECT_EQ(d1, ContentDigest(directory("usr/lib")));
    EXPECT_NE(d1, ContentDigest(FileEntry{"tmp", 0, jolt::ident::HashBytes(""), false}));
    EXPECT_NE(d1, ContentDigest(symlink("tmp", "x")));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_ACorruptEmptyDirectoryIsRemoved) {
    auto c = open();
    mkdir("tmp");
    ASSERT_FALSE(c->Store(fp('d'), out, {"tmp"}, ""));
    std::string stored = join(cacheDir, "artifacts", "dd", fp('d'), "files", "tmp");
    removeFile(stored);
    writeFile(stored, "not a directory");
    auto err = c->Extract(fp('d'), join(dir, "placed"));
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('d')));
}

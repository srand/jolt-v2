// Tests of the shared cache's storage (CACHE-002, CACHE-003, IDENT-002,
// DIST-001, DIST-003, contracts/cache.proto), on real directories.
#include "files/paths.hpp"
#include "cache/shared_store.hpp"
#include "ident/nix.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>

#include <gtest/gtest.h>

#include <atomic>

using namespace jolt::cache;
using jolt::ident::Digest;
using jolt::ident::HashBytes;

namespace {

// Paths are strings (ADR-0021): b below a, as filepath::Join joins them.
template <typename... S>
std::string join(const S&... parts) {
    return gopp::filepath::Join(std::string_view(parts)...).str();
}

[[maybe_unused]] std::string readFile(const std::string& p) {
    auto [data, err] = gopp::os::ReadFile(p);
    return err ? std::string() : std::string(gopp::asStringView(data));
}

[[maybe_unused]] void writeFile(const std::string& p, std::string_view content) {
    (void)gopp::os::MkdirAll(gopp::filepath::Dir(p), 0777);
    (void)gopp::os::WriteFile(p, content, 0666);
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

using namespace std::chrono_literals;

class SharedStoreTest : public ::testing::Test {
protected:
    std::string dir;
    std::shared_ptr<std::chrono::system_clock::time_point> clock =
        std::make_shared<std::chrono::system_clock::time_point>(std::chrono::system_clock::now());

    void SetUp() override {
        dir = join(gopp::os::TempDir(), "jolt-shared-" + std::to_string(gopp::os::Getpid()) + "-" +
                                             ::testing::UnitTest::GetInstance()->current_test_info()->name());
        removeAll(dir);
    }
    void TearDown() override {
        (void)gopp::os::Chmod(dir, 0700);
        removeAll(dir);
    }

    SharedStoreOptions options(std::optional<std::uint64_t> limit = std::nullopt) {
        SharedStoreOptions o;
        o.limit = limit;
        // Independent of the test machine's free space; tests of the
        // minimum set it (CACHE-002 rule 15).
        o.min_free = 0;
        o.now = [c = clock] { return *c; };
        return o;
    }
    std::unique_ptr<SharedStore> open(SharedStoreOptions o) {
        auto r = SharedStore::Open(join(dir, "storage"), std::move(o));
        if (auto* e = std::get_if<StoreError>(&r)) {
            ADD_FAILURE() << e->message;
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<SharedStore>>(r));
    }
    std::unique_ptr<SharedStore> open(std::optional<std::uint64_t> limit = std::nullopt) { return open(options(limit)); }
    void advance(std::chrono::seconds s) { *clock += s; }

    static BuildId build(std::uint8_t n) {
        BuildId b{};
        b.fill(n);
        return b;
    }
    static Digest fp(std::uint8_t n) {
        Digest d{};
        d.fill(n);
        return d;
    }
    static Object file(const std::string& content) { return Object{HashBytes(content), ObjectKind::file, content}; }
    static FileEntry entry(const std::string& path, const std::string& content, bool exec = false) {
        return FileEntry{path, content.size(), HashBytes(content), exec};
    }
    static std::string read(const std::string& p) { return readFile(p); }
    std::string objectFile(const Digest& d) const {
        std::string hex = jolt::ident::Hex(d);
        return join(dir, "storage", "objects", hex.substr(0, 2), hex);
    }
    static void corrupt(const std::string& p) {
        ASSERT_FALSE(gopp::os::Chmod(p, 0600));
        auto [f, err] = gopp::os::OpenFile(p, gopp::os::O_RDWR_, 0);
        ASSERT_FALSE(err) << err;
        gopp::byte c[1] = {0};
        (void)f->ReadAt(c, 0);
        c[0] = static_cast<gopp::byte>(c[0] ^ 1);
        ASSERT_FALSE(f->WriteAt(c, 0).second);
        ASSERT_FALSE(f->Close());
    }

    // Puts the files and publishes them as fp's artifact; whether it was
    // already present.
    bool publish(SharedStore& s, const Digest& f, const std::vector<std::pair<std::string, std::string>>& files,
                 const std::string& output = "") {
        std::vector<Object> objects;
        std::vector<FileEntry> entries;
        for (const auto& [path, content] : files) {
            objects.push_back(file(content));
            entries.push_back(entry(path, content));
        }
        std::optional<OutputRef> out;
        if (!output.empty()) {
            objects.push_back(file(output));
            out = OutputRef{HashBytes(output), output.size()};
        }
        EXPECT_FALSE(s.PutObjects(build(99), objects)) << "PutObjects";
        auto r = s.PutArtifact(f, entries, out);
        if (auto* e = std::get_if<StoreError>(&r)) {
            ADD_FAILURE() << e->message;
            return false;
        }
        return std::get<bool>(r);
    }
    static bool hit(SharedStore& s, const Digest& f, const BuildId& b = build(1)) {
        auto r = s.Lookup(b, {LookupEntry{f, std::nullopt}});
        return std::get<std::vector<bool>>(r).at(0);
    }
    static std::vector<Digest> missing(SharedStore& s, const std::vector<Digest>& ds, const BuildId& b = build(1)) {
        return std::get<std::vector<Digest>>(s.FindMissing(b, ds));
    }
    static ErrorCode code(const Status& s) { return s ? s->code : static_cast<ErrorCode>(-1); }
    template <class T>
    static ErrorCode code(const Result<T>& r) {
        auto* e = std::get_if<StoreError>(&r);
        return e ? e->code : static_cast<ErrorCode>(-1);
    }
};

// Suites named after the requirements they test.
class CACHE002 : public SharedStoreTest {};
class CACHE003 : public SharedStoreTest {};
class DIST001 : public SharedStoreTest {};
class SharedStoreDIST003 : public SharedStoreTest {};
class SharedStoreIDENT002 : public SharedStoreTest {};

}  // namespace

// ------------------------------------------------------------ CACHE-002

TEST_F(CACHE002, S06_ADamagedObjectRefusesTheWholeBatch) {
    auto s = open();
    Object good = file("good"), bad = file("bad");
    bad.content = "bAd";  // damaged in transit
    auto err = s->PutObjects(build(1), {good, bad});
    ASSERT_EQ(code(err), ErrorCode::invalid_argument);
    EXPECT_NE(err->message.find(jolt::ident::Hex(bad.digest)), std::string::npos);
    EXPECT_EQ(missing(*s, {good.digest, bad.digest}).size(), 2u);  // none stored
    EXPECT_EQ(s->Size(), 0u);
}

TEST_F(CACHE002, S06_AnArtifactWhoseFileIsMissingOrDiffersIsRefused) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("a")}));
    // A listed file not in the store: FAILED_PRECONDITION; nothing visible.
    auto r = s->PutArtifact(fp(1), {entry("a", "a"), entry("b", "b")}, std::nullopt);
    EXPECT_EQ(code(r), ErrorCode::failed_precondition);
    EXPECT_FALSE(hit(*s, fp(1)));
    // A size that differs from the stored object's: INVALID_ARGUMENT.
    FileEntry wrong = entry("a", "a");
    wrong.size = 7;
    EXPECT_EQ(code(s->PutArtifact(fp(1), {wrong}, std::nullopt)), ErrorCode::invalid_argument);
    // A missing output object.
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("a", "a")}, OutputRef{HashBytes("out"), 3})), ErrorCode::failed_precondition);
    EXPECT_FALSE(hit(*s, fp(1)));
}

TEST_F(CACHE002, S06_InvalidManifestsAreRefused) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("x")}));
    for (const char* path : {"", "/abs", "a/./b", "a/../b", ".", "..", "a\\b", "dir/", "a//b"}) {
        EXPECT_EQ(code(s->PutArtifact(fp(1), {entry(path, "x")}, std::nullopt)), ErrorCode::invalid_argument) << path;
    }
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("a", "x"), entry("a", "x")}, std::nullopt)), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("a", "x"), entry("a/b", "x")}, std::nullopt)), ErrorCode::invalid_argument);
    EXPECT_FALSE(hit(*s, fp(1)));
}

TEST_F(CACHE002, S06_AStreamedObjectThatDoesntMatchIsNotStored) {
    auto s = open();
    std::string content = "streamed content";
    Digest d = HashBytes(content);
    {
        auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), d, content.size()));
        ASSERT_FALSE(w->AlreadyPresent());
        ASSERT_FALSE(w->Write("streamed CONTENT"));
        EXPECT_EQ(code(w->Finish()), ErrorCode::invalid_argument);
    }
    {
        auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), d, content.size()));
        ASSERT_FALSE(w->Write("streamed"));
        EXPECT_EQ(code(w->Finish()), ErrorCode::invalid_argument);  // shorter than its size
    }
    {
        auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), d, 3));
        EXPECT_EQ(code(w->Write(content)), ErrorCode::invalid_argument);  // longer than its size
    }
    EXPECT_EQ(missing(*s, {d}).size(), 1u);
    EXPECT_TRUE(isEmptyDir(join(dir, "storage", "tmp")));
}

TEST_F(CACHE002, UploadIsVisibleOnlyOncePublished) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("one"), file("two")}));
    EXPECT_FALSE(hit(*s, fp(1)));  // files in the store aren't an artifact
    auto r = s->PutArtifact(fp(1), {entry("bin/two", "two"), entry("one", "one")}, std::nullopt);
    ASSERT_EQ(std::get<bool>(r), false);
    EXPECT_TRUE(hit(*s, fp(1)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[0].path, "bin/two");  // sorted by path
    EXPECT_EQ(a.files[1].path, "one");
    EXPECT_FALSE(a.output);
}

TEST_F(CACHE002, S07_ASecondUploadOfAFingerprintChangesNothing) {
    auto s = open();
    EXPECT_FALSE(publish(*s, fp(1), {{"a", "first"}}, "output"));
    auto before = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    EXPECT_TRUE(publish(*s, fp(1), {{"a", "second"}, {"b", "more"}}));  // already_present
    auto after = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    ASSERT_EQ(after.files.size(), 1u);
    EXPECT_EQ(after.files[0].hash, HashBytes("first"));
    EXPECT_EQ(after.root, before.root);
    ASSERT_TRUE(after.output);
    EXPECT_EQ(after.output->digest, HashBytes("output"));
}

TEST_F(CACHE002, S07_ConcurrentPublishesOfOneFingerprintKeepOneCopy) {
    auto s = open();
    constexpr int n = 16;
    std::vector<Object> objects;
    for (int k = 0; k < n; ++k) objects.push_back(file("content " + std::to_string(k)));
    ASSERT_FALSE(s->PutObjects(build(1), objects));
    std::atomic<int> stored{0}, present{0}, failed{0};
    gopp::sync::WaitGroup wg;
    for (int k = 0; k < n; ++k) {
        wg.Add(1);
        gopp::go([&, k] {
            auto r = s->PutArtifact(fp(7), {entry("f", "content " + std::to_string(k))}, std::nullopt);
            if (std::holds_alternative<StoreError>(r)) ++failed;
            else if (std::get<bool>(r)) ++present;
            else ++stored;
            wg.Done();
        });
    }
    wg.Wait();
    EXPECT_EQ(stored.load(), 1);
    EXPECT_EQ(present.load(), n - 1);
    EXPECT_EQ(failed.load(), 0);
    std::size_t manifests = 0;
    (void)gopp::filepath::WalkDir(join(dir, "storage", "artifacts"), [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (!err && d && p != join(dir, "storage", "artifacts")) manifests += isRegular(std::string(p));
        return nullptr;
    });
    EXPECT_EQ(manifests, 1u);
}

TEST_F(CACHE002, S08_TheDefaultLimitIs80PercentOfTheFileSystem) {
    EXPECT_EQ(SharedLimitFor(10ull << 40), 8ull << 40);  // 10 TiB -> 8 TiB
    auto s = open(SharedStoreOptions{});
    gopp::syscall::Statfs_t st;
    ASSERT_FALSE(gopp::syscall::Statfs(join(dir, "storage"), &st));
#if defined(__APPLE__)
    const auto frsize = static_cast<std::uint64_t>(st.Bsize);
#else
    const auto frsize = static_cast<std::uint64_t>(st.Frsize > 0 ? st.Frsize : st.Bsize);  // statvfs(3)'s f_frsize
#endif
    EXPECT_EQ(s->Limit(), SharedLimitFor(st.Blocks * frsize));
}

TEST_F(CACHE002, S08_EvictsTheLeastRecentlyUsedUnheldArtifacts) {
    std::string big(1000, 'x');
    auto s = open(std::uint64_t{4000});  // three artifacts of about 1300 bytes
    for (std::uint8_t k = 1; k <= 3; ++k) {
        ASSERT_FALSE(publish(*s, fp(k), {{"f", big + char('0' + k)}}));
        advance(1s);
    }
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));  // the uploads' object protection
    EXPECT_TRUE(hit(*s, fp(1), build(5)));  // used: now 2 is the least recently used
    ASSERT_FALSE(s->ReleaseHolds(build(5), {}, true));
    advance(1s);
    ASSERT_FALSE(publish(*s, fp(4), {{"f", big + '4'}}));
    EXPECT_LE(s->Size(), 4000u);
    EXPECT_FALSE(hit(*s, fp(2)));
    EXPECT_TRUE(hit(*s, fp(1)));
    EXPECT_TRUE(hit(*s, fp(4)));
    // The evicted artifact's file went with it, and no tree object is left
    // without its entries.
    EXPECT_EQ(missing(*s, {HashBytes(big + '2')}).size(), 1u);
}

TEST_F(CACHE002, S09_AHeldArtifactIsNotEvicted) {
    std::string big(1000, 'x');
    {
        auto s = open(std::uint64_t{100000});
        ASSERT_FALSE(publish(*s, fp(1), {{"f", big + '1'}}));
        advance(1s);
        ASSERT_FALSE(publish(*s, fp(2), {{"f", big + '2'}}));
        ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
        advance(1s);
        EXPECT_TRUE(hit(*s, fp(1), build(5)));  // held by build 5
        EXPECT_TRUE(hit(*s, fp(2), build(5)));
    }
    advance(1s);
    auto s = open(std::uint64_t{2500});  // a full cache
    ASSERT_FALSE(publish(*s, fp(3), {{"f", big + '3'}}));
    // Held artifacts alone keep it over the limit: it stays over.
    EXPECT_GT(s->Size(), 2500u);
    EXPECT_TRUE(hit(*s, fp(1), build(5)));
    EXPECT_TRUE(hit(*s, fp(2), build(5)));
    // Released, the least recently used goes.
    ASSERT_FALSE(s->ReleaseHolds(build(5), {fp(1)}, false));
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    s->EvictToLimit();
    EXPECT_LE(s->Size(), 2500u);
    EXPECT_FALSE(hit(*s, fp(1), build(6)));
    EXPECT_TRUE(hit(*s, fp(2), build(6)));
}

TEST_F(CACHE002, HoldsExpireUnlessRenewed) {
    std::string big(1000, 'x');
    auto o = options(std::uint64_t{500});
    EXPECT_EQ(o.hold_expiry, 300s);  // 5 minutes by default
    auto s = open(std::move(o));
    ASSERT_FALSE(publish(*s, fp(1), {{"f", big}}));
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    ASSERT_TRUE(hit(*s, fp(1), build(5)));
    advance(240s);
    ASSERT_FALSE(s->RenewHolds(build(5)));
    advance(240s);  // 8 minutes after the hit, 4 after the renewal
    EXPECT_EQ(s->EvictToLimit().artifacts, 0u);
    // Over the limit, but held.
    ASSERT_FALSE(publish(*s, fp(2), {{"f", big + "2"}}));
    EXPECT_TRUE(hit(*s, fp(1), build(6)));
    ASSERT_FALSE(s->ReleaseHolds(build(6), {}, true));
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    advance(301s);  // build 5 stopped renewing
    s->EvictToLimit();
    EXPECT_LE(s->Size(), 500u);
    EXPECT_FALSE(hit(*s, fp(1), build(6)));
}

TEST_F(CACHE002, ReleaseOneOrAllHolds) {
    std::string big(1000, 'x');
    auto s = open(std::uint64_t{100000});
    for (std::uint8_t k = 1; k <= 3; ++k) ASSERT_FALSE(publish(*s, fp(k), {{"f", big + char('0' + k)}}));
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    auto r = std::get<std::vector<bool>>(s->Lookup(build(5), {{fp(1), {}}, {fp(2), {}}, {fp(3), {}}, {fp(9), {}}}));
    EXPECT_EQ(r, (std::vector<bool>{true, true, true, false}));
    ASSERT_FALSE(s->ReleaseHolds(build(5), {fp(1)}, false));
    // Shrink the limit to nothing by reopening: only fp(1) can go.
    s.reset();
    s = open(std::uint64_t{0});
    s->EvictToLimit();
    EXPECT_TRUE(hit(*s, fp(2), build(5)));
    EXPECT_TRUE(hit(*s, fp(3), build(5)));
    EXPECT_FALSE(hit(*s, fp(1), build(6)));
    ASSERT_FALSE(s->ReleaseHolds(build(5), {}, true));
    s->EvictToLimit();
    EXPECT_FALSE(hit(*s, fp(2), build(6)));
    EXPECT_FALSE(hit(*s, fp(3), build(6)));
}

TEST_F(CACHE002, ObjectsAreProtectedWhileTheirBuildRenews) {
    std::string big(1000, 'x');
    auto s = open(std::uint64_t{1500});
    Object a = file(big + "a"), b = file(big + "b");
    ASSERT_FALSE(s->PutObjects(build(1), {a}));
    advance(1s);
    // Over the limit with a protected object: it stays.
    ASSERT_FALSE(s->PutObjects(build(2), {b}));
    EXPECT_TRUE(missing(*s, {a.digest, b.digest}, build(3)).empty());
    ASSERT_FALSE(s->ReleaseHolds(build(3), {}, true));
    // Build 1 keeps renewing, build 2 stops.
    for (int k = 0; k < 11; ++k) {
        advance(30s);
        ASSERT_FALSE(s->RenewHolds(build(1)));
    }
    s->EvictToLimit();
    EXPECT_TRUE(missing(*s, {a.digest}, build(1)).empty());
    EXPECT_EQ(missing(*s, {b.digest}, build(1)).size(), 1u);  // unreferenced, unprotected: evicted
}

TEST_F(CACHE002, FullDiskRefusesTheUpload) {
    auto o = options();
    o.free_space = [] { return std::optional<std::uint64_t>(10); };
    auto s = open(std::move(o));
    EXPECT_EQ(code(s->PutObjects(build(1), {file(std::string(100, 'x'))})), ErrorCode::resource_exhausted);
    EXPECT_EQ(code(s->WriteObject(build(1), HashBytes(std::string(100, 'x')), 100)), ErrorCode::resource_exhausted);
    EXPECT_FALSE(s->PutObjects(build(1), {file("tiny")}));
}

// A file system of 100 "GiB" for the tests of the minimum free space
// (CACHE-002 rule 15), scaled down so that a GiB is a KiB: its size is
// faked, and its free space is what neither the storage nor the other files
// on it use.
namespace {

constexpr std::uint64_t GiB = 1024;

// The bytes of the regular files under dir.
std::uint64_t diskUsage(const std::string& dir) {
    std::uint64_t n = 0;
    (void)gopp::filepath::WalkDir(dir, [&](std::string_view, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err || !d || d->IsDir()) return nullptr;
        if (auto [fi, ierr] = d->Info(); !ierr && fi->Mode().IsRegular()) n += static_cast<std::uint64_t>(fi->Size());
        return nullptr;
    });
    return n;
}

struct FakeFileSystem {
    std::uint64_t size = 100 * GiB;
    std::string storage;
    std::shared_ptr<std::atomic<std::uint64_t>> other = std::make_shared<std::atomic<std::uint64_t>>(0);

    void apply(SharedStoreOptions& o) const {
        o.fs_size = [n = size] { return std::optional<std::uint64_t>(n); };
        o.free_space = [n = size, d = storage, other = other]() -> std::optional<std::uint64_t> {
            std::uint64_t used = other->load() + diskUsage(d);
            return used >= n ? 0 : n - used;
        };
    }
    std::uint64_t free() const {
        std::uint64_t used = other->load() + diskUsage(storage);
        return used >= size ? 0 : size - used;
    }
    // Other files on the file system leave exactly bytes free.
    void leaveFree(std::uint64_t bytes) { *other = size - diskUsage(storage) - bytes; }
};

}  // namespace

TEST_F(CACHE002, S14_TheCacheEvictsWhenItsFileSystemRunsLowOnFreeSpace) {
    FakeFileSystem fs{.storage = join(dir, "storage")};
    auto o = options();
    o.min_free.reset();  // no configured size limit or minimum free space
    fs.apply(o);
    auto s = open(std::move(o));
    EXPECT_EQ(s->Limit(), 80 * GiB);
    EXPECT_EQ(s->MinFree(), 10 * GiB);
    // The cache holds 20 "GiB" in artifacts of 1, the oldest first.
    std::string big(1000, 'x');
    for (std::uint8_t k = 1; k <= 20; ++k) {
        ASSERT_FALSE(publish(*s, fp(k), {{"f", big + char('A' + k)}}));
        advance(1s);
    }
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));  // the uploads' object protection
    EXPECT_TRUE(hit(*s, fp(1), build(5)));                // the oldest, but held by a build
    advance(1s);
    EXPECT_LT(s->Size(), s->Limit());  // under its size limit
    fs.leaveFree(5 * GiB);

    // A 1 "GiB" artifact.
    ASSERT_FALSE(publish(*s, fp(30), {{"f", std::string(1024, 'n')}}));
    EXPECT_TRUE(hit(*s, fp(30), build(6)));
    EXPECT_GE(fs.free(), 10 * GiB);
    // The least recently used unheld artifacts went, the held one stays,
    // and the newest are kept.
    EXPECT_FALSE(hit(*s, fp(2), build(6)));
    EXPECT_FALSE(hit(*s, fp(3), build(6)));
    EXPECT_TRUE(hit(*s, fp(1), build(6)));
    EXPECT_TRUE(hit(*s, fp(20), build(6)));
    EXPECT_TRUE(hit(*s, fp(19), build(6)));
}

TEST_F(CACHE002, S15_AnUploadThatDoesntFitInTheMinimumFreeSpaceIsRefused) {
    FakeFileSystem fs{.storage = join(dir, "storage")};
    auto o = options();
    o.min_free = 10 * GiB;
    fs.apply(o);
    auto s = open(std::move(o));
    std::string big(1000, 'x');
    for (std::uint8_t k = 1; k <= 3; ++k) {
        ASSERT_FALSE(publish(*s, fp(k), {{"f", big + char('A' + k)}}));
        advance(1s);
    }
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    for (std::uint8_t k = 1; k <= 3; ++k) EXPECT_TRUE(hit(*s, fp(k), build(5)));  // every artifact is held
    fs.leaveFree(9 * GiB);

    // The artifact of lib/compile: its files, and then the artifact.
    std::string content(100, 'l');
    Status put = s->PutObjects(build(7), {file(content)});
    ASSERT_TRUE(put);
    EXPECT_EQ(put->code, ErrorCode::resource_exhausted);
    EXPECT_NE(put->message.find("the shared cache is out of space"), std::string::npos) << put->message;
    EXPECT_EQ(code(s->WriteObject(build(7), HashBytes(content), content.size())), ErrorCode::resource_exhausted);
    auto r = s->PutArtifact(fp(40), {entry("f", content)}, std::nullopt);
    ASSERT_TRUE(std::holds_alternative<StoreError>(r));
    // Nothing of it is visible: a lookup misses.
    EXPECT_FALSE(hit(*s, fp(40), build(6)));
    EXPECT_EQ(missing(*s, {HashBytes(content)}, build(6)).size(), 1u);
    // Lookups, downloads and holds keep working.
    EXPECT_TRUE(hit(*s, fp(1), build(6)));
    EXPECT_TRUE(std::holds_alternative<SharedArtifact>(s->GetArtifact(fp(2))));
    EXPECT_FALSE(s->RenewHolds(build(5)));
    for (std::uint8_t k = 1; k <= 3; ++k) EXPECT_TRUE(hit(*s, fp(k), build(6)));
}

TEST_F(CACHE002, MinimumFreeSpaceIsCheckedBetweenUploadsToo) {
    FakeFileSystem fs{.storage = join(dir, "storage")};
    auto o = options();
    o.min_free = 10 * GiB;
    fs.apply(o);
    auto s = open(std::move(o));
    std::string big(1000, 'x');
    for (std::uint8_t k = 1; k <= 5; ++k) {
        ASSERT_FALSE(publish(*s, fp(k), {{"f", big + char('A' + k)}}));
        advance(1s);
    }
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
    EXPECT_TRUE(hit(*s, fp(1), build(5)));
    advance(1s);
    // Enough free space: nothing goes.
    fs.leaveFree(20 * GiB);
    EXPECT_EQ(s->EvictToLimit().artifacts, 0u);
    // Other files fill the file system: the unheld artifacts go, least
    // recently used first, until the minimum is free again.
    fs.leaveFree(9 * GiB);
    EvictionReport r = s->EvictToLimit();
    EXPECT_GE(r.artifacts, 1u);
    EXPECT_GE(fs.free(), 10 * GiB);
    EXPECT_FALSE(hit(*s, fp(2), build(6)));
    EXPECT_TRUE(hit(*s, fp(1), build(6)));
    EXPECT_TRUE(hit(*s, fp(5), build(6)));
    // Nothing unheld left: it stays below the minimum.
    fs.leaveFree(1 * GiB);
    s->EvictToLimit();
    EXPECT_TRUE(hit(*s, fp(1), build(6)));
    EXPECT_LT(fs.free(), 10 * GiB);
}

TEST_F(CACHE003, TheDefaultMinimumFreeSpaceIs10PercentOfTheFileSystem) {
    EXPECT_EQ(SharedMinFreeFor(100ull << 30), 10ull << 30);
    EXPECT_EQ(SharedMinFreeFor(10ull << 40), 1ull << 40);
    EXPECT_EQ(SharedMinFreeFor(0), 0u);
    // Of the real file system, without a hook.
    SharedStoreOptions o;
    o.now = [c = clock] { return *c; };
    auto s = open(std::move(o));
    auto total = FileSystemSize(join(dir, "storage"));
    ASSERT_TRUE(total);
    EXPECT_EQ(s->MinFree(), SharedMinFreeFor(*total));
}

TEST_F(CACHE003, TheMinimumFreeSpaceIsConfigurable) {
    FakeFileSystem fs{.storage = join(dir, "storage")};
    auto o = options();
    o.min_free = 3 * GiB;
    fs.apply(o);
    auto s = open(std::move(o));
    EXPECT_EQ(s->MinFree(), 3 * GiB);
    EXPECT_EQ(s->Limit(), 80 * GiB);  // the size limit keeps its default
    fs.leaveFree(4 * GiB);
    EXPECT_FALSE(s->PutObjects(build(1), {file(std::string(512, 'a'))}));
    EXPECT_EQ(code(s->PutObjects(build(1), {file(std::string(1024, 'b'))})), ErrorCode::resource_exhausted);
}

TEST_F(CACHE002, S13_AFileCorruptedOnTheServersDiskIsNeverServed) {
    auto s = open();
    ASSERT_FALSE(publish(*s, fp(1), {{"lib.a", "library"}, {"include/x.h", "header"}}));
    ASSERT_TRUE(hit(*s, fp(1)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    corrupt(objectFile(HashBytes("library")));
    auto got = std::get<SharedStore::GetObjectsResult>(s->GetObjects({HashBytes("header"), HashBytes("library")}));
    ASSERT_EQ(got.objects.size(), 1u);
    EXPECT_EQ(got.objects[0].content, "header");
    EXPECT_EQ(got.missing, (std::vector<Digest>{HashBytes("library")}));
    // The artifact is gone, as if it weren't held: the client rebuilds.
    EXPECT_FALSE(hit(*s, fp(1)));
    EXPECT_EQ(code(s->GetArtifact(fp(1))), ErrorCode::not_found);
    EXPECT_EQ(missing(*s, {a.root}).size(), 1u);  // its tree, no longer complete
    // Rebuilt and published again.
    EXPECT_FALSE(publish(*s, fp(1), {{"lib.a", "library"}, {"include/x.h", "header"}}));
    EXPECT_TRUE(hit(*s, fp(1)));
}

TEST_F(CACHE002, S13_AStreamedReadOfACorruptFileIsNotFound) {
    auto s = open();
    std::string big(2 * MaxChunk + 17, 'q');
    ASSERT_FALSE(publish(*s, fp(1), {{"big", big}}));
    corrupt(objectFile(HashBytes(big)));
    EXPECT_EQ(code(s->ReadObject(HashBytes(big))), ErrorCode::not_found);
    EXPECT_FALSE(hit(*s, fp(1)));
}

TEST_F(CACHE002, S13_ADamagedManifestIsNotFound) {
    auto s = open();
    ASSERT_FALSE(publish(*s, fp(1), {{"a", "a"}}));
    std::string hex = jolt::ident::Hex(fp(1));
    corrupt(join(dir, "storage", "artifacts", hex.substr(0, 2), hex));
    EXPECT_EQ(code(s->GetArtifact(fp(1))), ErrorCode::not_found);
    EXPECT_FALSE(hit(*s, fp(1)));
}

TEST_F(CACHE002, LargeObjectsAreStreamedInChunks) {
    auto s = open();
    std::string big;
    for (int k = 0; big.size() < 5 * MaxChunk + 123; ++k) big += std::to_string(k) + ",";
    Digest d = HashBytes(big);
    auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), d, big.size()));
    for (std::size_t off = 0; off < big.size(); off += MaxChunk) ASSERT_FALSE(w->Write(std::string_view(big).substr(off, MaxChunk)));
    EXPECT_EQ(std::get<bool>(w->Finish()), false);
    EXPECT_TRUE(missing(*s, {d}).empty());
    // A second write of it is answered at once.
    auto again = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), d, big.size()));
    EXPECT_TRUE(again->AlreadyPresent());
    EXPECT_EQ(std::get<bool>(again->Finish()), true);
    // Read back in chunks of at most 1 MiB.
    auto r = std::get<std::unique_ptr<ObjectReader>>(s->ReadObject(d));
    EXPECT_EQ(r->Size(), big.size());
    std::string back;
    for (;;) {
        auto chunk = std::get<std::string>(r->Next());
        if (chunk.empty()) break;
        EXPECT_LE(chunk.size(), MaxChunk);
        back += chunk;
    }
    EXPECT_EQ(back, big);
    // Too large for GetObjects.
    EXPECT_EQ(code(s->GetObjects({d})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->ReadObject(HashBytes("nothing"))), ErrorCode::not_found);
}

TEST_F(CACHE002, TheArtifactsTreeIsBuiltFromItsManifest) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("main"), file("hdr"), file("tool")}));
    std::vector<FileEntry> files{entry("lib/main.o", "main"), entry("include/x.h", "hdr"), entry("bin/tool", "tool", true)};
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(1), files, std::nullopt)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    std::vector<jolt::dist::FileInput> inputs;
    for (const auto& f : files) inputs.push_back(jolt::dist::FileInput{f.path, f.hash, f.size, f.executable});
    auto tree = std::get<jolt::dist::MerkleTree>(jolt::dist::BuildTree(inputs, "/"));
    EXPECT_EQ(a.root, tree.root);
    // Every tree object is in the store, as a tree.
    std::vector<Digest> trees;
    for (const auto& [d, content] : tree.trees) trees.push_back(d);
    auto got = std::get<SharedStore::GetObjectsResult>(s->GetObjects(trees));
    EXPECT_TRUE(got.missing.empty());
    ASSERT_EQ(got.objects.size(), tree.trees.size());
    for (const auto& o : got.objects) {
        EXPECT_EQ(o.kind, ObjectKind::tree);
        EXPECT_EQ(o.content, tree.trees.at(o.digest));
    }
}

// ------------------------------------------------------------ CACHE-004

namespace {

class CACHE004 : public SharedStoreTest {
protected:
    static FileEntry link(const std::string& path, const std::string& target) {
        FileEntry e;
        e.path = path;
        e.link_target = target;
        return e;
    }
};

}  // namespace

TEST_F(CACHE004, S02_AnArtifactsLinksAreKeptInItsManifestAndTree) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("busybox")}));
    std::vector<FileEntry> files{entry("bin/busybox", "busybox", true), link("bin/sh", "busybox")};
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(1), files, std::nullopt)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[1].path, "bin/sh");
    EXPECT_EQ(a.files[1].link_target, "busybox");
    EXPECT_EQ(a.files[1].size, 0u);
    // Its tree holds the link as a symlink entry with its target, no object
    // and no bytes.
    auto root = std::get<SharedStore::GetObjectsResult>(s->GetObjects({a.root}));
    ASSERT_EQ(root.objects.size(), 1u);
    auto top = jolt::dist::Tree::Decode(root.objects[0].content);
    ASSERT_TRUE(top);
    ASSERT_EQ(top->entries.size(), 1u);
    EXPECT_EQ(top->entries[0].size, 7u) << "the link counts zero bytes";
    auto bin = jolt::dist::Tree::Decode(std::get<SharedStore::GetObjectsResult>(s->GetObjects({top->entries[0].digest})).objects.at(0).content);
    ASSERT_TRUE(bin);
    ASSERT_EQ(bin->entries.size(), 2u);
    EXPECT_EQ(bin->entries[1].name, "sh");
    EXPECT_EQ(bin->entries[1].kind, jolt::dist::EntryKind::symlink);
    EXPECT_EQ(bin->entries[1].target, "busybox");
    EXPECT_EQ(bin->entries[1].size, 0u);
}

TEST_F(CACHE004, S02_ALinkSurvivesARestart) {
    // A target with spaces and a line break in it, as a name may have.
    const std::string odd = "busy box\nx";
    {
        auto s = open();
        ASSERT_FALSE(s->PutObjects(build(1), {file("odd")}));
        ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(2), {entry("d/" + odd, "odd"), link("d/l", odd)}, std::nullopt)));
    }
    auto s = open();
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(2)));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[1].path, "d/l");
    EXPECT_EQ(a.files[1].link_target, odd);
}

TEST_F(CACHE004, TheServerRefusesTheWholeUploadIfALinkBreaksTheTargetRule) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("busybox")}));
    struct Case {
        FileEntry l;
        std::string why;
    };
    for (const auto& c : std::vector<Case>{{link("bin/sh", "/bin/busybox"), "isn't relative"},
                                           {link("bin/sh", "../../busybox"), "outside the artifact"},
                                           {link("bin/sh", "ash"), "names nothing"},
                                           {link("bin/sh", "sh"), "names nothing"}}) {
        auto r = s->PutArtifact(fp(1), {entry("bin/busybox", "busybox"), c.l}, std::nullopt);
        ASSERT_EQ(code(r), ErrorCode::invalid_argument) << c.l.link_target;
        const std::string& msg = std::get<StoreError>(r).message;
        EXPECT_NE(msg.find("\"bin/sh\""), std::string::npos) << msg;
        EXPECT_NE(msg.find(c.why), std::string::npos) << msg;
    }
    // A link with content, an invalid path, or listed twice, is invalid too.
    FileEntry withHash = link("bin/sh", "busybox");
    withHash.hash = HashBytes("busybox");
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("bin/busybox", "busybox"), withHash}, std::nullopt)), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("bin/busybox", "busybox"), link("bin/../sh", "busybox")}, std::nullopt)), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutArtifact(fp(1), {entry("bin/busybox", "busybox"), link("bin/busybox", "busybox")}, std::nullopt)),
              ErrorCode::invalid_argument);
    EXPECT_FALSE(hit(*s, fp(1)));
}

// Each listed link has a path and a target and nothing else, a path that
// is unique in the upload and isn't also a file or directory, and keeps the
// target rule; one link that doesn't refuses the whole upload.
TEST_F(CACHE004, TheServerChecksEachListedLinkAndRefusesTheWholeUploadForOne) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("busybox"), file("libc")}));
    const std::vector<FileEntry> good{entry("bin/busybox", "busybox"), entry("usr/lib/libc.so", "libc"), link("lib", "usr/lib"), link("bin/sh", "busybox")};
    auto with = [&](FileEntry bad) {
        auto files = good;
        files.push_back(std::move(bad));
        return files;
    };
    FileEntry sized = link("bin/ash", "busybox");
    sized.size = 7;
    FileEntry executable = link("bin/ash", "busybox");
    executable.executable = true;
    FileEntry hashed = link("bin/ash", "busybox");
    hashed.hash = HashBytes("busybox");
    struct Case {
        std::vector<FileEntry> files;
        std::string why;
    };
    for (const auto& c : std::vector<Case>{
             {with(sized), "size, hash or executable flag"},
             {with(executable), "size, hash or executable flag"},
             {with(hashed), "size, hash or executable flag"},
             {with(link("", "busybox")), "isn't a valid path"},
             {with(link("bin/sh", "busybox")), "listed twice"},          // two links at one path
             {with(link("bin/busybox", "sh")), "listed twice"},          // a link at a file's path
             {with(link("usr", "bin")), "both a file and a directory"},  // a link at a directory's path
             {with(link("usr/lib/libc.so/x", "../../../bin")), "both a file and a directory"},
             {with(link("bin/ash", "/bin/busybox")), "isn't relative"},
             {with(link("bin/ash", "../../bin/busybox")), "outside the artifact"},
             {with(link("bin/ash", "dash")), "names nothing"},
         }) {
        auto r = s->PutArtifact(fp(3), c.files, std::nullopt);
        ASSERT_EQ(code(r), ErrorCode::invalid_argument) << c.why;
        EXPECT_NE(std::get<StoreError>(r).message.find(c.why), std::string::npos) << std::get<StoreError>(r).message;
        EXPECT_FALSE(hit(*s, fp(3))) << c.why;
    }
    // The same upload with only good links is kept.
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(3), good, std::nullopt)));
    EXPECT_TRUE(hit(*s, fp(3)));
}

// ------------------------------------------------------------ CACHE-005

namespace {

class CACHE005 : public SharedStoreTest {
protected:
    static FileEntry dir(const std::string& path) {
        FileEntry e;
        e.path = path;
        e.directory = true;
        return e;
    }
    static FileEntry link(const std::string& path, const std::string& target) {
        FileEntry e;
        e.path = path;
        e.link_target = target;
        return e;
    }
    static jolt::dist::Tree treeOf(SharedStore& s, const Digest& d) {
        auto got = std::get<SharedStore::GetObjectsResult>(s.GetObjects({d}));
        EXPECT_EQ(got.objects.size(), 1u);
        if (got.objects.empty()) return {};
        EXPECT_EQ(got.objects[0].kind, ObjectKind::tree);
        auto t = jolt::dist::Tree::Decode(got.objects[0].content);
        EXPECT_TRUE(t);
        return t.value_or(jolt::dist::Tree{});
    }
};

}  // namespace

TEST_F(CACHE005, S02_AnArtifactsEmptyDirectoriesAreKeptInItsManifestAndTree) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("busybox")}));
    std::vector<FileEntry> files{entry("bin/busybox", "busybox", true), dir("tmp"), dir("usr/lib"), link("lib", "usr/lib")};
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(1), files, std::nullopt)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    ASSERT_EQ(a.files.size(), 4u);
    EXPECT_EQ(a.files[2].path, "tmp");
    EXPECT_TRUE(a.files[2].IsDirectory());
    EXPECT_EQ(a.files[3].path, "usr/lib");
    EXPECT_TRUE(a.files[3].IsDirectory());
    // Its tree: each empty directory is a directory entry whose tree object
    // is empty, zero bytes and one object.
    auto top = treeOf(*s, a.root);
    ASSERT_EQ(top.entries.size(), 4u);
    EXPECT_EQ(top.entries[2].name, "tmp");
    EXPECT_EQ(top.entries[2].kind, jolt::dist::EntryKind::directory);
    EXPECT_EQ(top.entries[2].digest, HashBytes(""));
    EXPECT_EQ(top.entries[2].size, 0u);
    EXPECT_EQ(top.entries[2].objects, 1u);
    EXPECT_TRUE(treeOf(*s, top.entries[2].digest).entries.empty());
    auto usr = treeOf(*s, top.entries[3].digest);
    ASSERT_EQ(usr.entries.size(), 1u);
    EXPECT_EQ(usr.entries[0].name, "lib");
    EXPECT_EQ(usr.entries[0].kind, jolt::dist::EntryKind::directory);
    EXPECT_EQ(top.entries[3].size + top.entries[0].size, 7u) << "empty directories count zero bytes";
}

TEST_F(CACHE005, S02_AnEmptyDirectorySurvivesARestart) {
    {
        auto s = open();
        ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(2), {dir("a dir/with spaces"), dir("proc")}, std::nullopt)));
    }
    auto s = open();
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(2)));
    ASSERT_EQ(a.files.size(), 2u);
    EXPECT_EQ(a.files[0].path, "a dir/with spaces");
    EXPECT_TRUE(a.files[0].IsDirectory());
    EXPECT_TRUE(a.files[1].IsDirectory());
    auto top = treeOf(*s, a.root);
    ASSERT_EQ(top.entries.size(), 2u);
    EXPECT_TRUE(treeOf(*s, top.entries[1].digest).entries.empty());
}

// An empty file and an empty directory have the same digest: the empty
// tree object is the empty file's object too, and neither breaks the other.
TEST_F(CACHE005, AnEmptyFileAndAnEmptyDirectoryShareOneObject) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("")}));
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(1), {entry("empty", ""), dir("tmp")}, std::nullopt)));
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(2), {entry("e", "")}, std::nullopt)));
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(3), {dir("only")}, std::nullopt)));
    for (int k : {1, 2, 3}) {
        auto a = std::get<SharedArtifact>(s->GetArtifact(fp(k)));
        auto top = treeOf(*s, a.root);
        EXPECT_FALSE(top.entries.empty());
    }
    EXPECT_TRUE(missing(*s, {HashBytes("")}).empty());
    // After a restart too.
    s.reset();
    s = open();
    for (int k : {1, 2, 3}) EXPECT_TRUE(hit(*s, fp(k))) << k;
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    auto top = treeOf(*s, a.root);
    ASSERT_EQ(top.entries.size(), 2u);
    EXPECT_TRUE(treeOf(*s, top.entries[1].digest).entries.empty());
}

TEST_F(CACHE005, S06_TheServerRefusesTheWholeUploadForAnEmptyDirectoryWithAnEntryBelowIt) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("x")}));
    auto r = s->PutArtifact(fp(1), {dir("tmp"), entry("tmp/x", "x")}, std::nullopt);
    ASSERT_EQ(code(r), ErrorCode::invalid_argument);
    EXPECT_NE(std::get<StoreError>(r).message.find("\"tmp\""), std::string::npos) << std::get<StoreError>(r).message;
    EXPECT_FALSE(hit(*s, fp(1)));
}

// Each listed empty directory has a path and nothing else, a path unique
// in the upload, and no other entry below it; one that doesn't refuses the
// whole upload (CACHE-005 rule 6).
TEST_F(CACHE005, TheServerChecksEachListedEmptyDirectoryAndRefusesTheWholeUploadForOne) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("busybox")}));
    const std::vector<FileEntry> good{entry("bin/busybox", "busybox"), dir("tmp"), dir("usr/lib"), link("lib", "usr/lib")};
    auto with = [&](FileEntry bad) {
        auto files = good;
        files.push_back(std::move(bad));
        return files;
    };
    FileEntry sized = dir("proc");
    sized.size = 7;
    FileEntry executable = dir("proc");
    executable.executable = true;
    FileEntry hashed = dir("proc");
    hashed.hash = HashBytes("busybox");
    FileEntry linked = dir("proc");
    linked.link_target = "tmp";
    struct Case {
        std::vector<FileEntry> files;
        std::string why;
    };
    for (const auto& c : std::vector<Case>{
             {with(sized), "the empty directory \"proc\" has a size"},
             {with(executable), "the empty directory \"proc\" has a size"},
             {with(hashed), "the empty directory \"proc\" has a size"},
             {with(linked), "the empty directory \"proc\" has a size"},
             {with(dir("")), "isn't a valid path"},
             {with(dir("/proc")), "isn't a valid path"},
             {with(dir("proc/")), "isn't a valid path"},
             {with(dir("tmp")), "listed twice"},          // two empty directories at one path
             {with(dir("bin/busybox")), "listed twice"},  // at a file's path
             {with(dir("lib")), "listed twice"},          // at a link's path
             {with(dir("bin")), "the empty directory \"bin\" has an entry below it"},
             {with(entry("tmp/x", "busybox")), "the empty directory \"tmp\" has an entry below it"},
             {with(link("usr/lib/l", "..")), "the empty directory \"usr/lib\" has an entry below it"},
             {with(dir("usr/lib/deeper")), "the empty directory \"usr/lib\" has an entry below it"},
         }) {
        auto r = s->PutArtifact(fp(3), c.files, std::nullopt);
        ASSERT_EQ(code(r), ErrorCode::invalid_argument) << c.why;
        EXPECT_NE(std::get<StoreError>(r).message.find(c.why), std::string::npos) << std::get<StoreError>(r).message;
        EXPECT_FALSE(hit(*s, fp(3))) << c.why;
    }
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(3), good, std::nullopt)));
    EXPECT_TRUE(hit(*s, fp(3)));
}

TEST_F(CACHE005, AnEmptyDirectoryCountsZeroBytesTowardTheLimit) {
    auto s = open();
    std::vector<FileEntry> files;
    for (int k = 0; k < 50; ++k) files.push_back(dir("d" + std::to_string(k)));
    std::uint64_t before = s->Size();
    ASSERT_FALSE(std::get<bool>(s->PutArtifact(fp(4), files, std::nullopt)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(4)));
    const std::uint64_t root = treeOf(*s, a.root).Encode().size();
    // The manifest and the root tree object; the empty tree objects are
    // zero bytes.
    EXPECT_LT(s->Size() - before, root + 50 * 64 + 256);
    auto top = treeOf(*s, a.root);
    for (const auto& e : top.entries) EXPECT_EQ(e.size, 0u);
}

TEST_F(CACHE002, RequestsOverTheContractsLimitsAreInvalid) {
    auto s = open();
    EXPECT_EQ(code(s->Lookup(build(1), std::vector<LookupEntry>(MaxLookupEntries + 1))), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->FindMissing(build(1), std::vector<Digest>(MaxFindMissingDigests + 1))), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->AddIncludeRecords(std::vector<NewIncludeRecord>(MaxAddIncludeRecords + 1))), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutObjects(build(1), {file(std::string(MaxBatchContent + 1, 'x'))})), ErrorCode::invalid_argument);
    auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), fp(1), 2 * MaxChunk + 2));
    EXPECT_EQ(code(w->Write(std::string(MaxChunk + 1, 'x'))), ErrorCode::invalid_argument);
    EXPECT_FALSE(DigestFromBytes(std::string(31, 'x')));
    EXPECT_TRUE(DigestFromBytes(std::string(32, 'x')));
    EXPECT_FALSE(BuildIdFromBytes(""));
    EXPECT_TRUE(BuildIdFromBytes(std::string(16, 'x')));
}

// ------------------------------------------------------------ DIST-001, DIST-003

TEST_F(SharedStoreDIST003, ATreeObjectWithMissingEntriesIsRefused) {
    auto s = open();
    jolt::dist::Tree sub{{{"x.h", jolt::dist::EntryKind::file, HashBytes("x"), 1, 1, {}}}};
    std::string subContent = sub.Encode();
    Digest subDigest = HashBytes(subContent);
    jolt::dist::Tree top{{{"include", jolt::dist::EntryKind::directory, subDigest, 1, 2, {}}}};
    std::string topContent = top.Encode();
    Object subObj{subDigest, ObjectKind::tree, subContent}, topObj{HashBytes(topContent), ObjectKind::tree, topContent};

    // Its file isn't in the store or the batch.
    EXPECT_EQ(code(s->PutObjects(build(1), {subObj, topObj})), ErrorCode::failed_precondition);
    EXPECT_EQ(missing(*s, {subDigest, topObj.digest}).size(), 2u);
    // A directory entry held only as a file isn't a tree object.
    ASSERT_FALSE(s->PutObjects(build(1), {file("x"), Object{subDigest, ObjectKind::file, subContent}}));
    EXPECT_EQ(code(s->PutObjects(build(1), {topObj})), ErrorCode::failed_precondition);
    // Complete in one batch, parents before children.
    ASSERT_FALSE(s->PutObjects(build(1), {topObj, subObj}));
    EXPECT_TRUE(missing(*s, {subDigest, topObj.digest}).empty());
    auto got = std::get<SharedStore::GetObjectsResult>(s->GetObjects({subDigest}));
    ASSERT_EQ(got.objects.size(), 1u);
    EXPECT_EQ(got.objects[0].kind, ObjectKind::tree);
    // Undecodable.
    EXPECT_EQ(code(s->PutObjects(build(1), {Object{HashBytes("junk"), ObjectKind::tree, "junk"}})), ErrorCode::invalid_argument);
}

TEST_F(DIST001, S05_ADamagedWorkspaceObjectIsRefused) {
    auto s = open();
    Object o = file("source");
    o.content = "sourcE";
    EXPECT_EQ(code(s->PutObjects(build(1), {o})), ErrorCode::invalid_argument);
}

TEST_F(DIST001, EvictionKeepsEveryHeldTreeComplete) {
    std::string big(1000, 'y');
    auto s = open(std::uint64_t{100000});
    jolt::dist::Tree t{{{"f", jolt::dist::EntryKind::file, HashBytes(big), big.size(), 1, {}}}};
    std::string content = t.Encode();
    Digest td = HashBytes(content);
    ASSERT_FALSE(s->PutObjects(build(1), {file(big), Object{td, ObjectKind::tree, content}}));
    ASSERT_FALSE(s->ReleaseHolds(build(1), {}, true));
    s.reset();
    s = open(std::uint64_t{500});
    s->EvictToLimit();
    // The tree object went before (or with) its file, never after.
    auto m = missing(*s, {td, HashBytes(big)});
    EXPECT_EQ(m.size(), 2u);
}

// ------------------------------------------------------------ IDENT-002

TEST_F(SharedStoreIDENT002, S06_AtMost16IncludeRecordsPerBaseFingerprint) {
    auto s = open();
    auto record = [](int k) { return std::vector<jolt::ident::ReadHeader>{{"x.h", HashBytes("x" + std::to_string(k))}}; };
    for (int k = 0; k < 16; ++k) ASSERT_FALSE(s->AddIncludeRecords({NewIncludeRecord{fp(1), record(k)}}));
    auto rs = std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(1)));
    ASSERT_EQ(rs.size(), 16u);
    EXPECT_EQ(rs.front().headers, record(15));  // most recently added first
    EXPECT_EQ(rs.back().headers, record(0));
    // Record 0 is matched by a lookup: it moves first.
    Digest id0 = IncludeRecordId(record(0));
    EXPECT_EQ(rs.back().id, id0);
    auto hits = std::get<std::vector<bool>>(s->Lookup(build(1), {LookupEntry{fp(50), IncludeMatch{fp(1), id0}}}));
    EXPECT_EQ(hits, (std::vector<bool>{false}));
    // The 17th drops the least recently added or matched: record 1.
    ASSERT_FALSE(s->AddIncludeRecords({NewIncludeRecord{fp(1), record(16)}}));
    rs = std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(1)));
    ASSERT_EQ(rs.size(), 16u);
    EXPECT_EQ(rs[0].headers, record(16));
    EXPECT_EQ(rs[1].headers, record(0));
    for (const auto& r : rs) EXPECT_NE(r.headers, record(1));
}

TEST_F(SharedStoreIDENT002, AnEqualRecordMovesFirstAndHeadersAreSorted) {
    auto s = open();
    std::vector<jolt::ident::ReadHeader> a{{"z.h", HashBytes("z")}, {"a.h", HashBytes("a")}};
    std::vector<jolt::ident::ReadHeader> b{{"b.h", HashBytes("b")}};
    ASSERT_FALSE(s->AddIncludeRecords({NewIncludeRecord{fp(1), a}, NewIncludeRecord{fp(1), b}, NewIncludeRecord{fp(2), b}}));
    ASSERT_FALSE(s->AddIncludeRecords({NewIncludeRecord{fp(1), a}}));
    auto rs = std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(1)));
    ASSERT_EQ(rs.size(), 2u);
    EXPECT_EQ(rs[0].headers[0].path, "a.h");
    EXPECT_EQ(rs[0].headers[1].path, "z.h");
    EXPECT_EQ(rs[1].headers, b);
    EXPECT_EQ(std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(2))).size(), 1u);
    EXPECT_TRUE(std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(3))).empty());
}

// ------------------------------------------------------------ CACHE-003

TEST_F(CACHE003, TheStorageDirectoryIsOwnerOnly) {
    auto s = open();
    ASSERT_TRUE(exists(join(dir, "storage")));
    EXPECT_EQ(permOf(join(dir, "storage")), 0700u);
}

TEST_F(CACHE003, S04_AStorageDirectoryItCantWriteIsRefused) {
    if (gopp::os::Geteuid() == 0) GTEST_SKIP() << "root writes anywhere";
    mkdirs(dir);
    ASSERT_FALSE(gopp::os::Chmod(dir, 0500));
    auto r = SharedStore::Open(join(dir, "storage"), options());
    ASSERT_TRUE(std::holds_alternative<StoreError>(r));
    EXPECT_NE(std::get<StoreError>(r).message.find(join(dir, "storage")), std::string::npos);
}

TEST_F(CACHE003, OneProcessAtATime) {
    auto s = open();
    auto r = SharedStore::Open(join(dir, "storage"), options());
    EXPECT_TRUE(std::holds_alternative<StoreError>(r));
}

TEST_F(CACHE003, S05_APartialUploadIsRemovedAtStartup) {
    std::string content(2 * MaxChunk, 'p');
    {
        auto s = open();
        auto w = std::get<std::unique_ptr<ObjectWriter>>(s->WriteObject(build(1), HashBytes(content), content.size()));
        ASSERT_FALSE(w->Write(std::string_view(content).substr(0, MaxChunk)));
        // Killed: the writer's file stays behind, as after a crash.
        writeFile(join(dir, "storage", "tmp", "1-crashed"), "partial");
        (void)w.release();  // never finished nor cleaned up
    }
    auto s = open();
    EXPECT_TRUE(isEmptyDir(join(dir, "storage", "tmp")));
    EXPECT_EQ(missing(*s, {HashBytes(content)}).size(), 1u);
    EXPECT_FALSE(hit(*s, fp(1)));
}

TEST_F(CACHE003, S07_ARestartKeepsArtifactsIncludeRecordsAndHolds) {
    std::string big(1000, 'r');
    Digest root;
    {
        auto s = open(std::uint64_t{1000000});
        ASSERT_FALSE(publish(*s, fp(1), {{"f", big}}, "out"));
        ASSERT_FALSE(publish(*s, fp(2), {{"g", big + "2"}}));
        ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
        ASSERT_TRUE(hit(*s, fp(1), build(5)));
        ASSERT_FALSE(s->AddIncludeRecords({NewIncludeRecord{fp(3), {{"x.h", HashBytes("x")}}}}));
        root = std::get<SharedArtifact>(s->GetArtifact(fp(1))).root;
    }
    advance(60s);
    auto s = open(std::uint64_t{0});  // everything unheld can go
    EXPECT_EQ(std::get<SharedArtifact>(s->GetArtifact(fp(1))).root, root);
    EXPECT_EQ(std::get<std::vector<SharedIncludeRecord>>(s->GetIncludeRecords(fp(3))).size(), 1u);
    s->EvictToLimit();
    EXPECT_TRUE(hit(*s, fp(1), build(5)));  // still held by build 5
    EXPECT_FALSE(hit(*s, fp(2), build(6)));
    auto a = std::get<SharedArtifact>(s->GetArtifact(fp(1)));
    auto got = std::get<SharedStore::GetObjectsResult>(s->GetObjects({HashBytes(big), HashBytes("out"), a.root}));
    EXPECT_TRUE(got.missing.empty());
}

TEST_F(CACHE003, ExpiredHoldsAreDroppedAtStartup) {
    std::string big(1000, 'e');
    {
        auto s = open(std::uint64_t{1000000});
        ASSERT_FALSE(publish(*s, fp(1), {{"f", big}}));
        ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));
        ASSERT_TRUE(hit(*s, fp(1), build(5)));
    }
    advance(301s);
    auto s = open(std::uint64_t{0});
    EXPECT_TRUE(isEmptyDir(join(dir, "storage", "holds")));
    s->EvictToLimit();
    EXPECT_FALSE(hit(*s, fp(1), build(6)));
    EXPECT_EQ(s->Size(), 0u);
}

// ------------------------------------------------------------ DIST-005

namespace {

class SharedStoreDIST005 : public SharedStoreTest {
protected:
    // A store path's name: 32 characters of Nix's base-32 and a name.
    static std::string storePath(char c, const std::string& name) { return std::string(32, c) + "-" + name; }
    static std::string narHash(const std::string& nar) {
        jolt::ident::NarHasher h;
        h.Write(nar);
        return h.Final();
    }
    static NixPathRecord record(const std::string& name, const std::string& nar, std::vector<std::string> refs = {}) {
        return NixPathRecord{name, HashBytes(nar), narHash(nar), nar.size(), std::move(refs)};
    }
    static std::vector<NixPathRecord> get(SharedStore& s, const std::vector<std::string>& names) {
        auto r = s.GetNixPaths(names);
        if (auto* e = std::get_if<StoreError>(&r)) {
            ADD_FAILURE() << e->message;
            return {};
        }
        return std::get<std::vector<NixPathRecord>>(r);
    }
};

}  // namespace

TEST(DIST005, TheNarHashIsSha256InNixBase32) {
    jolt::ident::NarHasher empty;
    EXPECT_EQ(empty.Final(), "sha256:0mdqa9w1p6cmli6976v4wi0sw9r4p5prkj7lzfd1877wk11c9c73");  // nix-hash --to-base32
    jolt::ident::NarHasher hello;
    hello.Write("hel");
    hello.Write("lo");
    EXPECT_EQ(hello.Final(), "sha256:094qif9n4cq4fdg459qzbhg1c6wywawwaaivx0k0x8xhbyx4vwic");  // nix-hash --flat --base32
}

TEST_F(SharedStoreDIST005, AStorePathIsKeptWithItsRecordAndFoundByName) {
    const std::string a = storePath('a', "joltpkgs-host-tools"), b = storePath('b', "zlib-1.3"), absent = storePath('c', "absent");
    {
        auto s = open();
        ASSERT_FALSE(s->PutObjects(build(1), {file("nar of a"), file("nar of b")}));
        ASSERT_FALSE(s->PutNixPaths({record(b, "nar of b"), record(a, "nar of a", {b, a})}));
        // Sorted by name, absent ones left out, references sorted.
        auto got = get(*s, {absent, b, a});
        ASSERT_EQ(got.size(), 2u);
        EXPECT_EQ(got[0], record(a, "nar of a", {a, b}));
        EXPECT_EQ(got[1], record(b, "nar of b"));
        // Put again: kept as it is.
        EXPECT_FALSE(s->PutNixPaths({record(a, "nar of a", {a, b})}));
    }
    // After a restart, still there (CACHE-003).
    auto s = open();
    EXPECT_EQ(get(*s, {a}).size(), 1u);
}

TEST_F(SharedStoreDIST005, S21_AnUploadWhoseNarDoesntMatchItsRecordIsRefusedWhole) {
    const std::string a = storePath('a', "joltpkgs-host-tools"), b = storePath('b', "zlib-1.3");
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("nar of a"), file("nar of b")}));
    // Another NAR hash: refused, and the good record with it.
    auto bad = record(b, "nar of b");
    bad.nar_hash = narHash("something else");
    auto st = s->PutNixPaths({record(a, "nar of a"), bad});
    ASSERT_TRUE(st);
    EXPECT_EQ(st->code, ErrorCode::invalid_argument);
    EXPECT_NE(st->message.find("doesn't match the NAR hash of its record"), std::string::npos) << st->message;
    EXPECT_TRUE(get(*s, {a, b}).empty());
    // Another size, a NAR object the store doesn't hold, a malformed name or
    // NAR hash: refused too.
    auto size = record(b, "nar of b");
    size.nar_size += 1;
    EXPECT_EQ(code(s->PutNixPaths({size})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutNixPaths({record(b, "nar not uploaded")})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutNixPaths({record("not-a-store-path", "nar of b")})), ErrorCode::invalid_argument);
    auto hash = record(b, "nar of b");
    hash.nar_hash = "sha256-" + hash.nar_hash.substr(7);
    EXPECT_EQ(code(s->PutNixPaths({hash})), ErrorCode::invalid_argument);
    // At most 1024 in one request.
    std::vector<std::string> names(1025, a);
    EXPECT_EQ(code(s->GetNixPaths(names)), ErrorCode::invalid_argument);
    EXPECT_TRUE(get(*s, {a, b}).empty());
}

TEST_F(SharedStoreDIST005, StorePathsCountTowardTheLimitAndAreEvictedLeastRecentlyUsed) {
    std::string big(1000, 'n');
    auto s = open(std::uint64_t{4000});  // three store paths of about 1300 bytes
    std::vector<std::string> names;
    for (char c : {'1', '2', '3'}) {
        names.push_back(storePath(c, "part"));
        std::string nar = big + c;
        ASSERT_FALSE(s->PutObjects(build(99), {file(nar)}));
        ASSERT_FALSE(s->PutNixPaths({record(names.back(), nar)}));
        advance(1s);
    }
    EXPECT_GT(s->Size(), 3000u);  // their NARs and records count
    ASSERT_FALSE(s->ReleaseHolds(build(99), {}, true));  // the uploads' object protection
    EXPECT_EQ(get(*s, {names[0]}).size(), 1u);  // found: a use, so 2 is now the least recently used
    advance(1s);
    std::string four = storePath('4', "part");
    ASSERT_FALSE(s->PutObjects(build(99), {file(big + '4')}));
    ASSERT_FALSE(s->PutNixPaths({record(four, big + '4')}));
    EXPECT_LE(s->Size(), 4000u);
    auto left = get(*s, {names[0], names[1], names[2], four});
    std::vector<std::string> kept;
    for (const auto& r : left) kept.push_back(r.name);
    EXPECT_EQ(kept, (std::vector<std::string>{names[0], names[2], four}));
    // The evicted store path's NAR went with it.
    EXPECT_EQ(missing(*s, {HashBytes(big + '2')}).size(), 1u);
}

// ------------------------------------------------------------ ENGINE-016

namespace {

class SharedStoreENGINE016 : public SharedStoreTest {
protected:
    static SessionKey key(std::uint8_t b, const std::string& art = "junit") { return SessionKey{build(b), "unittests@linux-amd64-gcc", art}; }
    static std::vector<std::string> paths(SharedStore& s, const SessionKey& k) {
        std::vector<std::string> out;
        auto r = s.GetSessionArtifact(k);
        if (auto* files = std::get_if<std::vector<FileEntry>>(&r)) {
            for (const auto& f : *files) out.push_back(f.path);
        }
        return out;
    }
};

}  // namespace

TEST_F(SharedStoreENGINE016, ASessionArtifactIsKeptAtMost24HoursFromItsFirstPart) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("<a/>"), file("<b/>")}));
    ASSERT_FALSE(s->PutSessionArtifact(key(1), {entry("a.xml", "<a/>")}));
    advance(std::chrono::hours(23));
    ASSERT_FALSE(s->PutSessionArtifact(key(1), {entry("b.xml", "<b/>")}));
    EXPECT_EQ(paths(*s, key(1)), (std::vector<std::string>{"a.xml", "b.xml"}));
    advance(std::chrono::hours(1));
    EXPECT_EQ(code(s->GetSessionArtifact(key(1))), ErrorCode::not_found);
}

TEST_F(SharedStoreENGINE016, ASessionArtifactCountsAgainstTheSizeAndKeepsItsObjectsUntilDropped) {
    auto s = open(std::uint64_t{100});  // smaller than the object
    const std::string big(4000, 'x');
    ASSERT_FALSE(s->PutObjects(build(1), {file(big)}));
    const std::uint64_t objects = s->Size();
    ASSERT_FALSE(s->PutSessionArtifact(key(1, "logs"), {entry("run.log", big)}));
    EXPECT_GT(s->Size(), objects) << "its record counts too";
    // Past the objects' protection, eviction keeps the session artifact's
    // object while the session artifact is kept.
    advance(HoldExpiry + std::chrono::seconds(1));
    s->EvictToLimit();
    EXPECT_TRUE(missing(*s, {HashBytes(big)}).empty());
    ASSERT_FALSE(s->ReleaseHolds(build(1), {}, true));
    EXPECT_EQ(code(s->GetSessionArtifact(key(1, "logs"))), ErrorCode::not_found);
    EXPECT_EQ(s->Size(), objects) << "its record no longer counts";
}

TEST_F(SharedStoreENGINE016, ReleasingAllHoldsOfABuildDropsOnlyItsSessionArtifacts) {
    auto s = open();
    ASSERT_FALSE(s->PutObjects(build(1), {file("<a/>")}));
    ASSERT_FALSE(s->PutSessionArtifact(key(1), {entry("a.xml", "<a/>")}));
    ASSERT_FALSE(s->PutSessionArtifact(key(2), {entry("a.xml", "<a/>")}));
    ASSERT_FALSE(s->ReleaseHolds(build(1), {fp(3)}, false));
    EXPECT_EQ(paths(*s, key(1)).size(), 1u) << "some holds released: kept";
    ASSERT_FALSE(s->ReleaseHolds(build(1), {}, true));
    EXPECT_EQ(code(s->GetSessionArtifact(key(1))), ErrorCode::not_found);
    EXPECT_EQ(paths(*s, key(2)).size(), 1u);
    // A duplicate path of another part, and a file not in the store.
    EXPECT_EQ(code(s->PutSessionArtifact(key(2), {entry("a.xml", "<a/>")})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(s->PutSessionArtifact(key(2), {entry("b.xml", "<b/>")})), ErrorCode::failed_precondition);
}

// Session artifacts are kept in memory only: a restart of the shared cache
// drops every build's (ENGINE-016 rule 6).
TEST_F(SharedStoreENGINE016, Rule6_ARestartDropsEveryBuildsSessionArtifacts) {
    {
        auto s = open();
        ASSERT_FALSE(s->PutObjects(build(1), {file("<a/>")}));
        ASSERT_FALSE(s->PutSessionArtifact(key(1), {entry("a.xml", "<a/>")}));
        ASSERT_EQ(paths(*s, key(1)).size(), 1u);
    }
    auto again = open();
    EXPECT_EQ(code(again->GetSessionArtifact(key(1))), ErrorCode::not_found);
}

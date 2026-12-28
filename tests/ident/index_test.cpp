// The workspace index (DIST-001, ADR-0019): its file format, the walk it
// shares with recipe discovery, which files it hashes again, its Merkle
// tree and its section of files outside the workspace.
#include "dist/tree.hpp"
#include "dsl/eval.hpp"
#include "files/paths.hpp"
#include "files/sys.hpp"
#include "engine/discover.hpp"
#include "ident/index.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/sync.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <set>

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using jolt::ident::Digest;
using jolt::ident::IndexContents;
using jolt::ident::IndexEntry;
using jolt::ident::IndexType;
using jolt::ident::WorkspaceIndex;

namespace {

class IndexTest : public ::testing::Test {
protected:
    std::string base, ws, file;
    void SetUp() override {
        base = filepath::Join(os::TempDir(), "jolt-index-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name()).str();
        (void)os::RemoveAll(base);
        ws = base + "/ws";
        file = base + "/cache/indexes/ws";
        ASSERT_FALSE(os::MkdirAll(ws, 0777));
    }
    void TearDown() override { (void)os::RemoveAll(base); }
    // A file last modified an hour ago, unless recent.
    std::string write(const std::string& rel, const std::string& text, bool recent = false) {
        const std::string p = ws + "/" + rel;
        EXPECT_FALSE(os::MkdirAll(filepath::Dir(p), 0777));
        EXPECT_FALSE(os::WriteFile(p, text, 0666));
        if (!recent) {
            EXPECT_FALSE(os::Chtimes(p, gopp::time::Time{}, gopp::time::Now().Add(-gopp::time::Hour)));
        }
        return p;
    }
    // A walk of the workspace as recipe discovery does, into index, and the
    // index completed; the files it hashed.
    struct Walked {
        jolt::ident::IndexStats stats;
        std::set<std::string> hashed;
        bool ok = true;
    };
    // included: the roots of included workspaces, each walked too (DSL-022).
    Walked walk(WorkspaceIndex& index, jolt::ident::IndexCpus* cpus = nullptr, std::set<std::string> exclude = {},
                std::vector<std::string> included = {}) {
        Walked w;
        gopp::sync::Mutex mu;
        index.SetHashed([&](const std::string& p) {
            std::lock_guard lock(mu);
            w.hashed.insert(p);
        });
        index.ExpectWalk();
        jolt::engine::Build b;
        jolt::engine::DiscoverOptions o;
        o.root = ws;
        o.exclude = std::move(exclude);
        o.on_recipe = [](jolt::engine::JobContext&, const std::string&) {};
        o.on_listing = [&](std::optional<IndexEntry> dir, std::vector<IndexEntry> entries) { index.AddListing(std::move(dir), std::move(entries)); };
        o.on_unlisted = [&](const std::string& dir) { index.AddUnlisted(dir); };
        o.on_error = [&] { index.WalkFailed(); };
        jolt::engine::AddDiscovery(b, o);
        for (const auto& dir : included) {
            jolt::engine::DiscoverOptions i = o;
            i.start = dir;
            jolt::engine::AddDiscovery(b, i);
        }
        w.ok = b.Run().succeeded;
        w.stats = index.Complete(cpus);
        index.SetHashed({});
        return w;
    }
    Walked build(jolt::ident::IndexCpus* cpus = nullptr) {
        WorkspaceIndex index(ws, file);
        Walked w = walk(index, cpus);
        index.Save();
        return w;
    }
    // What List gives of a directory, as "<name> <d|f|l>" sorted; nothing
    // if it can't say.
    std::optional<std::vector<std::string>> list(const WorkspaceIndex& index, const std::string& rel) {
        std::vector<std::string> out;
        if (!index.List(rel, [&](std::string_view name, IndexType type) {
                out.push_back(std::string(name) + (type == IndexType::directory ? " d" : type == IndexType::file ? " f" : " l"));
            })) {
            return std::nullopt;
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    // A workspace with a hidden directory, an excluded one (third_party),
    // another workspace (other) and symbolic links.
    void writeListedWorkspace() {
        write("a.cpp", "a\n");
        write("src/b.cpp", "b\n");
        write("src/deep/c.cpp", "c\n");
        write("src/deep/c.h", "h\n");
        write(".hidden/h.cpp", "h\n");
        write("src/.gen/g.cpp", "g\n");
        write("third_party/x.cpp", "x\n");
        write("third_party/sub/y.cpp", "y\n");
        write("other/jolt.workspace", "");
        write("other/o.cpp", "o\n");
        ASSERT_FALSE(os::Symlink("a.cpp", ws + "/link.cpp"));
        ASSERT_FALSE(os::Symlink("src", ws + "/srclink"));
    }
    std::vector<std::string> paths() {
        auto c = jolt::ident::ReadIndexFile(file);
        std::vector<std::string> out;
        if (c) {
            for (const auto& e : c->workspace) out.push_back(e.path);
        }
        return out;
    }
};

// Adds the owner's executable bit to the file's mode.
void addOwnerExec(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    ASSERT_FALSE(err);
    ASSERT_FALSE(os::Chmod(p, fi->Mode() | 0100));
}

IndexEntry entry(std::string path, IndexType type, std::uint64_t size, std::int64_t mtime, std::uint8_t fill, std::string target = {}) {
    IndexEntry e = jolt::ident::MakeIndexEntry(std::move(path), type);
    e.size = size;
    e.mtime_ns = mtime;
    if (type != IndexType::symlink) e.digest.fill(fill);
    e.target = std::move(target);
    return e;
}

IndexContents sample() {
    IndexContents c;
    c.workspace.push_back(entry("a", IndexType::directory, 10, 0, 1));
    c.workspace.push_back(entry("a/b.cpp", IndexType::file, 10, 1'700'000'000'123'456'789, 2));
    c.workspace.back().executable = true;
    c.workspace.push_back(entry("a/link", IndexType::symlink, 5, 42, 0, "b.cpp"));
    c.workspace.push_back(entry("a-b", IndexType::file, 0, -5, 3));
    c.workspace.back().unverified = true;
    c.workspace.push_back(entry("z", IndexType::file, 0, 7, 0));
    c.workspace.back().unreadable = true;
    c.workspace.back().unverified = true;
    c.outside.push_back(entry("/usr/bin/gcc", IndexType::file, 1 << 20, 99, 9));
    return c;
}

// Every file of the workspace as dist::BuildTree reads them.
// (Links are followed to regular files, not into directories.)
std::vector<jolt::dist::FileInput> filesOf(const std::string& ws) {
    std::vector<jolt::dist::FileInput> out;
    (void)filepath::WalkDir(ws, [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (d->IsDir()) return nullptr;
        auto [fi, serr] = os::Stat(path);
        if (serr || !fi->Mode().IsRegular()) return nullptr;
        auto h = jolt::ident::HashFile(std::string(path));
        out.push_back(jolt::dist::FileInput{std::string(path.substr(ws.size() + 1)), *h, static_cast<std::uint64_t>(fi->Size()), (fi->Mode() & 0100) != 0});
        return nullptr;
    });
    return out;
}

class FakeCpus : public jolt::ident::IndexCpus {
public:
    explicit FakeCpus(int free) : free_(free) {}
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
        ++given_back_;
    }
    int taken() {
        std::lock_guard lock(mu_);
        return taken_;
    }
    int given_back() {
        std::lock_guard lock(mu_);
        return given_back_;
    }

private:
    gopp::sync::Mutex mu_;
    int free_;
    int taken_ = 0;
    int given_back_ = 0;
};

}  // namespace

// ---- the file format

TEST(IndexFormat, DIST001_RoundTrip) {
    IndexContents c = sample();
    std::string bytes = jolt::ident::EncodeIndex(c);
    EXPECT_TRUE(bytes.starts_with("JOLTIDX\n"));
    auto back = jolt::ident::DecodeIndex(bytes);
    ASSERT_TRUE(back);
    EXPECT_EQ(back->workspace, c.workspace);
    EXPECT_EQ(back->outside, c.outside);
    EXPECT_EQ(jolt::ident::EncodeIndex(*back), bytes);
}

TEST(IndexFormat, DIST001_AnotherVersionIsAnEmptyIndex) {
    std::string bytes = jolt::ident::EncodeIndex(sample());
    // The version follows the magic number, little-endian.
    EXPECT_EQ(static_cast<unsigned char>(bytes[8]), jolt::ident::IndexFormatVersion);
    bytes[8] = static_cast<char>(jolt::ident::IndexFormatVersion + 1);
    // Its checksum made right, so that only the version is wrong.
    std::string body = bytes.substr(0, bytes.size() - 32);
    Digest sum = jolt::ident::HashBytes(body);
    bytes = body + std::string(reinterpret_cast<const char*>(sum.data()), 32);
    EXPECT_FALSE(jolt::ident::DecodeIndex(bytes));
}

TEST(IndexFormat, DIST001_ATruncatedFileIsAnEmptyIndex) {
    std::string bytes = jolt::ident::EncodeIndex(sample());
    for (std::size_t n = 0; n < bytes.size(); ++n) EXPECT_FALSE(jolt::ident::DecodeIndex(std::string_view(bytes).substr(0, n))) << n;
}

TEST(IndexFormat, DIST001_ACorruptFileIsAnEmptyIndex) {
    std::string bytes = jolt::ident::EncodeIndex(sample());
    for (std::size_t k = 0; k < bytes.size(); ++k) {
        std::string bad = bytes;
        bad[k] = static_cast<char>(bad[k] ^ 0x10);
        EXPECT_FALSE(jolt::ident::DecodeIndex(bad)) << k;
    }
    EXPECT_FALSE(jolt::ident::DecodeIndex(bytes + "x"));
}

TEST(IndexFormat, DIST001_EntriesOutOfOrderAreRefused) {
    IndexContents c = sample();
    std::swap(c.workspace[1], c.workspace[3]);
    EXPECT_FALSE(jolt::ident::DecodeIndex(jolt::ident::EncodeIndex(c)));
    c = sample();
    c.workspace.push_back(c.workspace.back());  // twice
    EXPECT_FALSE(jolt::ident::DecodeIndex(jolt::ident::EncodeIndex(c)));
    c = sample();
    c.workspace[3].path = "../x";
    EXPECT_FALSE(jolt::ident::DecodeIndex(jolt::ident::EncodeIndex(c)));
}

TEST(IndexFormat, OrderIsElementByElement) {
    using jolt::ident::IndexOrder;
    EXPECT_TRUE(IndexOrder("a", "a/x"));
    EXPECT_TRUE(IndexOrder("a/x", "a-c"));  // a's entries before the next name
    EXPECT_TRUE(IndexOrder("a/z", "ab"));
    EXPECT_TRUE(IndexOrder("a-c", "ab"));
    EXPECT_FALSE(IndexOrder("a", "a"));
    EXPECT_TRUE(IndexOrder("B", "a"));  // bytes, not locale
}

TEST(IndexFormat, DIST001_TheFileIsNamedByTheRootsPath) {
    std::string a = jolt::ident::IndexFileOf("/c", "/w/a"), b = jolt::ident::IndexFileOf("/c", "/w/b");
    EXPECT_NE(a, b);
    EXPECT_EQ(filepath::Dir(a), "/c/indexes");
    EXPECT_EQ(a, jolt::ident::IndexFileOf("/c", "/w/x/../a"));
}

// ---- building it

TEST_F(IndexTest, DIST001_ACorruptIndexFileIsRebuilt) {
    write("a.cpp", "int a;\n");
    write("b.cpp", "int b;\n");
    ASSERT_FALSE(os::MkdirAll(filepath::Dir(file), 0777));
    ASSERT_FALSE(os::WriteFile(file, "JOLTIDX\ngarbage", 0666));
    EXPECT_EQ(build().hashed, (std::set<std::string>{"a.cpp", "b.cpp"}));
    EXPECT_EQ(paths(), (std::vector<std::string>{"a.cpp", "b.cpp"}));
    EXPECT_TRUE(build().hashed.empty());
}

TEST_F(IndexTest, DIST001_AnUnchangedFileIsntHashedAgain) {
    std::string a = write("src/a.cpp", "int a;\n");
    EXPECT_EQ(build().hashed, std::set<std::string>{"src/a.cpp"});
    WorkspaceIndex next(ws, file);
    auto w = walk(next);
    EXPECT_TRUE(w.hashed.empty());
    EXPECT_EQ(next.Hash(a), jolt::ident::HashFile(a));
    EXPECT_EQ(next.Hashed(), 0u);
}

TEST_F(IndexTest, DIST001_AChangedFileIsHashedAgain) {
    write("a.cpp", "int a;\n");
    write("b.cpp", "int b;\n");
    build();
    std::string a = write("a.cpp", "int a = 1;\n");
    WorkspaceIndex next(ws, file);
    EXPECT_EQ(walk(next).hashed, std::set<std::string>{"a.cpp"});
    EXPECT_EQ(next.Hash(a), jolt::ident::HashFile(a));
}

TEST_F(IndexTest, DIST001_ASameSizeEditWithANewTimeIsHashedAgain) {
    std::string a = write("a.cpp", "int a;\n");
    auto [st, serr] = os::Stat(a);
    ASSERT_FALSE(serr);
    auto t = st->ModTime();
    build();
    ASSERT_FALSE(os::WriteFile(a, "int b;\n", 0666));
    ASSERT_FALSE(os::Chtimes(a, gopp::time::Time{}, t.Add(gopp::time::Second)));
    WorkspaceIndex next(ws, file);
    EXPECT_EQ(walk(next).hashed, std::set<std::string>{"a.cpp"});
    EXPECT_EQ(next.Hash(a), jolt::ident::HashFile(a));
}

TEST_F(IndexTest, DIST001_ARecentlyModifiedFileIsntTrusted) {
    // Changed again within the same tick, its time wouldn't show it.
    write("a.cpp", "int a;\n", /*recent=*/true);
    build();
    EXPECT_EQ(build().hashed, std::set<std::string>{"a.cpp"});
}

TEST_F(IndexTest, DIST001_ADeletedFileLeavesTheIndex) {
    write("src/old.cpp", "old\n");
    write("src/new.cpp", "new\n");
    build();
    EXPECT_EQ(paths(), (std::vector<std::string>{"src", "src/new.cpp", "src/old.cpp"}));
    ASSERT_FALSE(os::Remove(ws + "/src/old.cpp"));
    build();
    EXPECT_EQ(paths(), (std::vector<std::string>{"src", "src/new.cpp"}));
}

TEST_F(IndexTest, DIST001_TheFileIsntWrittenWhenNothingChanged) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: inode numbers (docs/windows-port.md)";
#else
    write("a.cpp", "int a;\n");
    build();
    gopp::syscall::Stat_t before, after;
    ASSERT_FALSE(gopp::syscall::Stat(file, &before));
    build();
    ASSERT_FALSE(gopp::syscall::Stat(file, &after));
    EXPECT_EQ(before.Ino, after.Ino);  // replaced by a rename if written
    EXPECT_EQ(jolt::files::ModTimeNs(before) % 1000000000, jolt::files::ModTimeNs(after) % 1000000000);
#endif
}

TEST_F(IndexTest, ENGINE001_TheIndexHoldsWhatDiscoveryWalks) {
    write("jolt.workspace", "");
    write("lib/a.cpp", "a\n");
    write("lib/tool.sh", "#!/bin/sh\n");
    addOwnerExec(ws + "/lib/tool.sh");
    ASSERT_FALSE(os::MkdirAll(ws + "/empty", 0777));
    ASSERT_FALSE(os::Symlink("a.cpp", ws + "/lib/link"));
    write(".git/HEAD", "x\n");             // hidden
    write("third_party/x.c", "x\n");       // excluded
    write("vendor/jolt.workspace", "");    // another workspace
    write("vendor/v.c", "v\n");
    WorkspaceIndex index(ws, file);
    auto w = walk(index, nullptr, {"third_party"});
    ASSERT_TRUE(w.ok);
    index.Save();
    EXPECT_EQ(paths(), (std::vector<std::string>{"empty", "jolt.workspace", "lib", "lib/a.cpp", "lib/link", "lib/tool.sh"}));
    auto link = index.Find("lib/link");
    ASSERT_TRUE(link);
    EXPECT_EQ(link->type, IndexType::symlink);
    EXPECT_EQ(link->target, "a.cpp");  // never followed (IDENT-001, CACHE-004)
    EXPECT_TRUE(index.Find("lib/tool.sh")->executable);
    EXPECT_FALSE(index.Find("lib/a.cpp")->executable);
    EXPECT_EQ(index.Find("empty")->type, IndexType::directory);  // kept (CACHE-005)
}

TEST_F(IndexTest, ENGINE001_AnUnreadableDirectoryKeepsTheWorkspaceSection) {
    if (os::Geteuid() == 0) GTEST_SKIP() << "root can read any directory";
    write("a.cpp", "a\n");
    write("secret/b.cpp", "b\n");
    build();
    ASSERT_FALSE(os::Chmod(ws + "/secret", 0));
    WorkspaceIndex index(ws, file);
    auto w = walk(index);
    index.Save();
    ASSERT_FALSE(os::Chmod(ws + "/secret", 0700));
    EXPECT_FALSE(w.ok);
    // What the file had: the walk didn't list all of the workspace.
    EXPECT_EQ(paths(), (std::vector<std::string>{"a.cpp", "secret", "secret/b.cpp"}));
}

// The Merkle tree is Jolt's own (DIST-003): the same root as the tree of
// the same files built by dist::BuildTree.
TEST_F(IndexTest, DIST001_TheMerkleTreeIsJoltsTreeEncoding) {
    write("a.cpp", "a\n");
    write("lib/b.cpp", std::string(300, 'b'));
    write("lib/deep/c.h", "c\n");
    write("lib-x/d", "d\n");
    write("tool", "#!/bin/sh\n");
    addOwnerExec(ws + "/tool");
    WorkspaceIndex index(ws, file);
    walk(index);
    auto t = jolt::dist::BuildTree(filesOf(ws), ws);
    ASSERT_TRUE(std::holds_alternative<jolt::dist::MerkleTree>(t));
    EXPECT_EQ(index.Tree(), std::get<jolt::dist::MerkleTree>(t).root);
    EXPECT_EQ(index.Find("lib")->size, 300u + 2u);
}

// Links and empty directories, which BuildTree doesn't make, are tree
// entries as contracts/cache.proto's TreeObject has them (CACHE-004,
// CACHE-005).
TEST_F(IndexTest, DIST001_LinksAndEmptyDirectoriesAreTreeEntries) {
    write("a", "a\n");
    ASSERT_FALSE(os::Symlink("a", ws + "/l"));
    ASSERT_FALSE(os::MkdirAll(ws + "/e", 0777));
    WorkspaceIndex index(ws, file);
    walk(index);
    jolt::dist::Tree empty;
    std::string emptyObject = empty.Encode();
    jolt::dist::Tree top;
    top.entries.push_back(jolt::dist::TreeEntry{"a", jolt::dist::EntryKind::file, *jolt::ident::HashFile(ws + "/a"), 2, 1, {}});
    top.entries.push_back(jolt::dist::TreeEntry{"e", jolt::dist::EntryKind::directory, jolt::ident::HashBytes(emptyObject), 0, 1, {}});
    top.entries.push_back(jolt::dist::TreeEntry{"l", jolt::dist::EntryKind::symlink, {}, 0, 0, "a"});
    EXPECT_EQ(index.Tree(), jolt::ident::HashBytes(top.Encode()));
}

TEST_F(IndexTest, DIST001_AFileChangedSinceTheSnapshotIsReported) {
    std::string a = write("src/a.cpp", "int a;\n");
    write("src/b.cpp", "int b;\n");
    WorkspaceIndex index(ws, file);
    walk(index);
    EXPECT_FALSE(index.Changed(a));
    write("src/a.cpp", "int a = 2;\n");
    auto e = index.Changed(a);
    ASSERT_TRUE(e);
    EXPECT_NE(e->find("src/a.cpp changed during the build"), std::string::npos) << *e;
    EXPECT_FALSE(index.Changed(ws + "/src/b.cpp"));
    // The snapshot's digest stays the one fingerprints used.
    EXPECT_EQ(index.Hash(a), jolt::ident::HashBytes("int a;\n"));
}

// ---- lookups in the snapshot (ADR-0019): without a lock once it is made

TEST_F(IndexTest, DIST001_AWorkspaceFileIsFoundInTheSnapshotHoweverItsPathIsWritten) {
    std::string a = write("src/a.cpp", "int a;\n");
    write("src/b.cpp", "int b;\n");
    ASSERT_FALSE(os::Symlink("a.cpp", ws + "/src/link"));
    WorkspaceIndex index(ws, file);
    walk(index);
    const IndexEntry* e = index.SnapshotFile(a);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->path, "src/a.cpp");
    EXPECT_EQ(e->digest, jolt::ident::HashBytes("int a;\n"));
    for (const std::string& p : {ws + "/src/./a.cpp", ws + "//src/a.cpp", ws + "/src/../src/a.cpp", ws + "/x/../src/a.cpp"}) {
        EXPECT_EQ(index.SnapshotFile(p), e) << p;
        EXPECT_EQ(index.Hash(p), jolt::ident::HashBytes("int a;\n")) << p;
    }
    // Not files of the snapshot: a directory, a link, the root, a path
    // that isn't there or is outside the workspace.
    for (const std::string& p : {ws + "/src", ws + "/src/link", ws, ws + "/", ws + "/src/c.cpp", base + "/a.cpp"}) {
        EXPECT_FALSE(index.SnapshotFile(p)) << p;
    }
    EXPECT_EQ(index.OutsideHashed(), 0u);
}

TEST_F(IndexTest, DIST001_WithoutAWalkNothingIsInTheSnapshot) {
    std::string a = write("a.cpp", "int a;\n");
    WorkspaceIndex index(ws, file);
    EXPECT_FALSE(index.SnapshotFile(a));
    EXPECT_EQ(index.Hash(a), jolt::ident::HashBytes("int a;\n"));
    EXPECT_EQ(index.OutsideHashed(), 1u);  // as a file outside it
}

TEST_F(IndexTest, DIST001_LookupsWaitForTheSnapshotAndReadItWhileItIsSaved) {
    std::vector<std::string> files;
    for (int k = 0; k < 100; ++k) files.push_back(write(std::format("d{}/f{}.c", k % 7, k), std::format("int f{};\n", k)));
    WorkspaceIndex index(ws, file);
    index.ExpectWalk();
    // Started before the walk: they wait for the snapshot.
    std::atomic<int> wrong{0};
    gopp::sync::WaitGroup wg;
    for (int t = 0; t < 8; ++t) {
        wg.Add(1);
        gopp::go([&, t] {
            for (int round = 0; round < 20; ++round) {
                for (std::size_t k = static_cast<std::size_t>(t); k < files.size(); k += 3) {
                    if (index.Hash(files[k]) != jolt::ident::HashBytes(std::format("int f{};\n", k))) ++wrong;
                }
            }
            wg.Done();
        });
    }
    walk(index);
    index.Save();
    wg.Wait();
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(index.OutsideHashed(), 0u);
    EXPECT_EQ(paths().size(), 107u);  // 7 directories, 100 files
}

// ---- files outside the workspace (DIST-001)

TEST_F(IndexTest, DIST001_FilesOutsideTheWorkspaceAreKeptByAbsolutePath) {
    const std::string outside = base + "/toolchain/cc1";
    ASSERT_FALSE(os::MkdirAll(filepath::Dir(outside), 0777));
    ASSERT_FALSE(os::WriteFile(outside, "compiler", 0666));
    ASSERT_FALSE(os::Chtimes(outside, gopp::time::Time{}, gopp::time::Now().Add(-gopp::time::Hour)));
    write("a.cpp", "a\n");
    {
        WorkspaceIndex index(ws, file);
        walk(index);
        EXPECT_EQ(index.Hash(outside), jolt::ident::HashFile(outside));
        EXPECT_EQ(index.OutsideHashed(), 1u);
        index.Save();
    }
    auto c = jolt::ident::ReadIndexFile(file);
    ASSERT_TRUE(c);
    ASSERT_EQ(c->outside.size(), 1u);
    EXPECT_EQ(c->outside[0].path, outside);
    {
        WorkspaceIndex index(ws, file);
        walk(index);
        EXPECT_EQ(index.Hash(outside), jolt::ident::HashFile(outside));
        EXPECT_EQ(index.OutsideHashed(), 0u);
    }
    // Changed, it is hashed again; gone, it leaves the index.
    ASSERT_FALSE(os::WriteFile(outside, "compiler 2", 0666));
    {
        WorkspaceIndex index(ws, file);
        EXPECT_EQ(index.Hash(outside), jolt::ident::HashFile(outside));
        EXPECT_EQ(index.OutsideHashed(), 1u);
        index.Save();
    }
    ASSERT_FALSE(os::Remove(outside));
    write("b.cpp", "b\n");  // something to write
    build();
    c = jolt::ident::ReadIndexFile(file);
    ASSERT_TRUE(c);
    EXPECT_TRUE(c->outside.empty());
}

// ---- threads (ENGINE-005 rule 14)

TEST_F(IndexTest, ENGINE005_HashingThreadsTakeFreeCpusOnly) {
    for (int k = 0; k < 200; ++k) write(std::format("f{}.c", k), std::string(20000, static_cast<char>('a' + k % 26)));
    FakeCpus three(3);
    auto w = build(&three);
    EXPECT_EQ(w.stats.hashed, 200u);
    EXPECT_LE(w.stats.max_threads, 3);
    EXPECT_GE(w.stats.max_threads, 1);
    EXPECT_EQ(three.taken(), 0);  // given back
    EXPECT_GE(three.given_back(), 1);
}

TEST_F(IndexTest, ENGINE005_WithoutAFreeCpuOneThreadHashes) {
    for (int k = 0; k < 50; ++k) write(std::format("f{}.c", k), std::format("{}", k));
    FakeCpus none(0);
    auto w = build(&none);
    EXPECT_EQ(w.stats.hashed, 50u);
    EXPECT_EQ(w.stats.max_threads, 1);
}

// ---- ENGINE-020 rule 3: a kept evaluation's globs are checked against the
// index, which lists a directory as the walk read it.

using Listed = std::optional<std::vector<std::string>>;

TEST_F(IndexTest, ENGINE020_ListGivesADirectorysEntriesAsTheWalkListedThem) {
    writeListedWorkspace();
    WorkspaceIndex index(ws, file);
    index.ExpectWalk();
    EXPECT_FALSE(index.Listable());
    EXPECT_EQ(list(index, ""), std::nullopt) << "the snapshot isn't made yet";
    ASSERT_TRUE(walk(index, nullptr, {"third_party"}).ok);
    EXPECT_TRUE(index.Listable());
    // The directories the walk didn't walk into are entries of their parent.
    EXPECT_EQ(list(index, ""), (Listed{{".hidden d", "a.cpp f", "link.cpp l", "other d", "src d", "srclink l", "third_party d"}}));
    EXPECT_EQ(list(index, "src"), (Listed{{".gen d", "b.cpp f", "deep d"}}));
    EXPECT_EQ(list(index, "src/deep"), (Listed{{"c.cpp f", "c.h f"}}));
    // What they hold, the index can't say.
    for (const char* dir : {".hidden", "src/.gen", "third_party", "third_party/sub", "other"}) EXPECT_EQ(list(index, dir), std::nullopt) << dir;
    // Nor of what isn't a directory, or doesn't exist.
    for (const char* dir : {"a.cpp", "srclink", "nope", "src/nope"}) EXPECT_EQ(list(index, dir), std::nullopt) << dir;
}

TEST_F(IndexTest, ENGINE020_AnIncludedWorkspacesRootIsListedByItsOwnWalk) {
    write("a.cpp", "a\n");
    write("other/jolt.workspace", "");
    write("other/o.cpp", "o\n");
    write("vendor/v.cpp", "v\n");
    write("vendor/deep/d.cpp", "d\n");
    write("vendor/deep/inc/jolt.workspace", "");
    write("vendor/deep/inc/i.cpp", "i\n");
    WorkspaceIndex index(ws, file);
    ASSERT_TRUE(walk(index, nullptr, {"vendor"}, {"other", "vendor/deep/inc"}).ok);
    EXPECT_EQ(list(index, ""), (Listed{{"a.cpp f", "other d", "vendor d"}}));
    EXPECT_EQ(list(index, "other"), (Listed{{"jolt.workspace f", "o.cpp f"}}));
    EXPECT_EQ(list(index, "vendor/deep/inc"), (Listed{{"i.cpp f", "jolt.workspace f"}}));
    // The excluded directories that lead to it are in the index for it
    // alone: the walk didn't list them.
    EXPECT_EQ(list(index, "vendor"), std::nullopt);
    EXPECT_EQ(list(index, "vendor/deep"), std::nullopt);
    // A glob reads them from the disk, and the included workspace's
    // directories from the index.
    const jolt::dsl::GlobLister lister = [&](const std::string& rel, const std::function<void(std::string_view, bool, bool)>& each) {
        return index.List(rel, [&](std::string_view name, IndexType type) { each(name, type == IndexType::directory, type == IndexType::file); });
    };
    for (const char* pattern : {"**/*.cpp", "vendor/**/*.cpp", "vendor/*/*.cpp", "*/*.cpp", "vendor/deep/inc/*"}) {
        EXPECT_EQ(jolt::dsl::GlobMatches(ws, pattern, &lister), jolt::dsl::GlobMatches(ws, pattern)) << pattern;
    }
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, "**/*.cpp", &lister),
              (std::vector<std::string>{"a.cpp", "other/o.cpp", "vendor/deep/d.cpp", "vendor/deep/inc/i.cpp", "vendor/v.cpp"}));
}

TEST_F(IndexTest, ENGINE020_AFailedWalkAndNoWalkListNothing) {
    write("a.cpp", "a\n");
    {
        WorkspaceIndex index(ws, file);
        index.ExpectWalk();
        index.WalkFailed();
        walk(index);
        EXPECT_FALSE(index.Listable());
        EXPECT_EQ(list(index, ""), std::nullopt);
    }
    WorkspaceIndex none(ws, file);
    EXPECT_FALSE(none.Listable());
    EXPECT_EQ(list(none, ""), std::nullopt);
}

TEST_F(IndexTest, ENGINE020_AGlobFromTheIndexMatchesWhatOneFromTheDiskDoes) {
    writeListedWorkspace();
    WorkspaceIndex index(ws, file);
    ASSERT_TRUE(walk(index, nullptr, {"third_party"}).ok);
    int listed = 0, unlisted = 0;
    const jolt::dsl::GlobLister lister = [&](const std::string& rel, const std::function<void(std::string_view, bool, bool)>& each) {
        bool ok = index.List(rel, [&](std::string_view name, IndexType type) { each(name, type == IndexType::directory, type == IndexType::file); });
        ++(ok ? listed : unlisted);
        return ok;
    };
    for (const char* pattern : {"**/*.cpp", "*.cpp", "*", "**", "src/*.cpp", "src/**/*.cpp", "src/**", "*/*.cpp", "*/*/*.cpp", "s?c/*.cpp", "**/deep/*.h",
                                ".hidden/*.cpp", "src/.gen/*.cpp", "third_party/**", "third_party/*/*.cpp", "other/*.cpp", "other/*", "nope/*.cpp",
                                "srclink/*.cpp", "link.cpp", "src/b.cpp", "**/c.cpp"}) {
        EXPECT_EQ(jolt::dsl::GlobMatches(ws, pattern, &lister), jolt::dsl::GlobMatches(ws, pattern)) << pattern;
    }
    EXPECT_GT(listed, 0);
    EXPECT_GT(unlisted, 0);
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, "**/*.cpp", &lister),
              (std::vector<std::string>{".hidden/h.cpp", "a.cpp", "other/o.cpp", "src/.gen/g.cpp", "src/b.cpp", "src/deep/c.cpp", "third_party/sub/y.cpp",
                                        "third_party/x.cpp"}));
    // The listed directories are read from the snapshot, not the disk: a
    // file added since the walk is in the others only.
    write("src/new.cpp", "n\n");
    write(".hidden/new.cpp", "n\n");
    write("third_party/new.cpp", "n\n");
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, "src/*.cpp", &lister), (std::vector<std::string>{"src/b.cpp"}));
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, "src/*.cpp"), (std::vector<std::string>{"src/b.cpp", "src/new.cpp"}));
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, ".hidden/*.cpp", &lister), (std::vector<std::string>{".hidden/h.cpp", ".hidden/new.cpp"}));
    EXPECT_EQ(jolt::dsl::GlobMatches(ws, "third_party/*.cpp", &lister), (std::vector<std::string>{"third_party/new.cpp", "third_party/x.cpp"}));
}

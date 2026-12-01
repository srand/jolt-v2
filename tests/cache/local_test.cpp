// Tests of the local cache (CACHE-001), on real directories.
#include "cache/local.hpp"

#include "cache/links.hpp"

#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <format>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

using namespace jolt::cache;
namespace fs = std::filesystem;

namespace {

class LocalCacheTest : public ::testing::Test {
protected:
    fs::path dir, cacheDir, out;

    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-cache-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        cacheDir = dir / "cache";
        out = dir / "out";
        fs::create_directories(out);
    }
    void TearDown() override { fs::remove_all(dir); }

    std::unique_ptr<LocalCache> open(std::optional<std::uint64_t> limit = std::nullopt) {
        auto r = LocalCache::Open(cacheDir, limit);
        if (auto* e = std::get_if<std::string>(&r)) {
            ADD_FAILURE() << *e;
            return nullptr;
        }
        return std::move(std::get<std::unique_ptr<LocalCache>>(r));
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((out / rel).parent_path());
        std::ofstream(out / rel, std::ios::binary) << text;
    }
    static std::string fp(char c) { return std::string(64, c); }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
};

}  // namespace

TEST_F(LocalCacheTest, S01_DefaultLocationIsPerUserAndPrivate) {
    const char* old = std::getenv("XDG_CACHE_HOME");
    std::string saved = old ? old : "";
    ::setenv("XDG_CACHE_HOME", (dir / "xdg").c_str(), 1);
    EXPECT_EQ(DefaultDirectory(), dir / "xdg" / "jolt");
    if (old) ::setenv("XDG_CACHE_HOME", saved.c_str(), 1);
    else ::unsetenv("XDG_CACHE_HOME");

    auto c = open();
    auto perms = fs::status(cacheDir).permissions();
    EXPECT_EQ(perms & fs::perms::all, fs::perms::owner_all);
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
    ASSERT_FALSE(c->Extract(fp('a'), dir / "staged"));
    EXPECT_EQ(read(dir / "staged/include/x.h"), "header");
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
    fs::create_directories(cacheDir / "tmp" / "999999999-dead" / "files");
    EXPECT_FALSE(c->Has(fp('c')));
    open();
    EXPECT_FALSE(fs::exists(cacheDir / "tmp" / "999999999-dead"));
}

TEST_F(LocalCacheTest, S04_TwoStoresOfTheSameArtifactKeepOneCopy) {
    auto c = open();
    write("lib.a", "archive");
    std::optional<std::string> e1, e2;
    std::thread t1([&] { e1 = c->Store(fp('d'), out, {"lib.a"}, ""); });
    std::thread t2([&] { e2 = c->Store(fp('d'), out, {"lib.a"}, ""); });
    t1.join();
    t2.join();
    EXPECT_FALSE(e1);
    EXPECT_FALSE(e2);
    EXPECT_TRUE(c->Has(fp('d')));
    std::size_t copies = 0;
    for (auto& e : fs::directory_iterator(cacheDir / "artifacts" / "dd")) copies += e.path().filename() == fp('d');
    EXPECT_EQ(copies, 1u);
    EXPECT_TRUE(fs::is_empty(cacheDir / "tmp"));
}

TEST_F(LocalCacheTest, StoredArtifactIsNeverReplaced) {
    auto c = open();
    write("lib.a", "first");
    ASSERT_FALSE(c->Store(fp('e'), out, {"lib.a"}, ""));
    write("lib.a", "second");
    ASSERT_FALSE(c->Store(fp('e'), out, {"lib.a"}, ""));
    ASSERT_FALSE(c->Extract(fp('e'), dir / "x"));
    EXPECT_EQ(read(dir / "x/lib.a"), "first");
}

TEST_F(LocalCacheTest, S05_DefaultLimitIs10PercentAtMost100GiB) {
    EXPECT_EQ(LimitFor(500ULL << 30), 50ULL << 30);
    EXPECT_EQ(LimitFor(2ULL << 40), 100ULL << 30);
}

TEST_F(LocalCacheTest, S06_LeastRecentlyUsedArtifactsAreEvictedFirst) {
    auto c = open(10000);
    write("big", std::string(4000, 'x'));
    ASSERT_FALSE(c->Store(fp('1'), out, {"big"}, ""));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_FALSE(c->Store(fp('2'), out, {"big"}, ""));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_TRUE(c->Has(fp('1')));  // a use: now 2 is the least recently used
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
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
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ASSERT_FALSE(c->Store(fp('5'), out, {"big"}, ""));
    ASSERT_FALSE(c->Store(fp('6'), out, {"big"}, ""));
    EXPECT_TRUE(c->Has(fp('4')));
    c->Release(fp('4'), "build-1");
}

TEST_F(LocalCacheTest, S08_CorruptArtifactIsRemoved) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('7'), out, {"lib.a"}, ""));
    std::ofstream(cacheDir / "artifacts" / "77" / fp('7') / "files" / "lib.a", std::ios::trunc) << "tampered";
    auto err = c->Extract(fp('7'), dir / "staged");
    ASSERT_TRUE(err);
    EXPECT_NE(err->find(fp('7')), std::string::npos) << *err;
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('7')));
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
    const fs::path files = cacheDir / "artifacts" / "11" / fp('1') / "files";

    ASSERT_FALSE(c->Extract(fp('1'), dir / "linked", LocalCache::Place::link));
    EXPECT_TRUE(fs::equivalent(dir / "linked/bin/program", files / "bin/program"));
    EXPECT_TRUE(fs::equivalent(dir / "linked/lib.a", files / "lib.a"));
    EXPECT_EQ(read(dir / "linked/bin/program"), "program");

    ASSERT_FALSE(c->ExtractFile(fp('1'), "lib.a", dir / "one/lib.a", LocalCache::Place::link));
    EXPECT_TRUE(fs::equivalent(dir / "one/lib.a", files / "lib.a"));
    ASSERT_FALSE(c->ExtractFile(fp('1'), "bin/", dir / "tree", LocalCache::Place::link));
    EXPECT_TRUE(fs::equivalent(dir / "tree/program", files / "bin/program"));
    // Placed again where a file is: the file is replaced, not written through.
    std::ofstream(dir / "again.a") << "old";
    ASSERT_FALSE(c->ExtractFile(fp('1'), "lib.a", dir / "again.a", LocalCache::Place::link));
    EXPECT_TRUE(fs::equivalent(dir / "again.a", files / "lib.a"));

    ASSERT_FALSE(c->Extract(fp('1'), dir / "copied"));
    EXPECT_FALSE(fs::equivalent(dir / "copied/lib.a", files / "lib.a"));
    EXPECT_EQ(read(dir / "copied/lib.a"), "archive");
    // Removing the links leaves the artifact as it was.
    fs::remove_all(dir / "linked");
    ASSERT_FALSE(c->Extract(fp('1'), dir / "after"));
    EXPECT_EQ(read(dir / "after/bin/program"), "program");
}

// A corrupt artifact is found and removed when it is linked too (CACHE-001).
TEST_F(LocalCacheTest, S08_CorruptArtifactIsRemovedWhenLinked) {
    auto c = open();
    write("lib.a", "archive");
    ASSERT_FALSE(c->Store(fp('9'), out, {"lib.a"}, ""));
    std::ofstream(cacheDir / "artifacts" / "99" / fp('9') / "files" / "lib.a", std::ios::trunc) << "tampered";
    auto err = c->Extract(fp('9'), dir / "staged", LocalCache::Place::link);
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('9')));
    EXPECT_FALSE(fs::exists(dir / "staged/lib.a"));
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
    ASSERT_FALSE(c->ExtractFile(fp('a'), "d7/f7", dir / "one"));
    EXPECT_EQ(read(dir / "one"), "content 7\n");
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
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::fstream f(cacheDir / "artifacts" / "bb" / fp('b') / "files" / "lib.a", std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(0);
        f << "ARCHIVE";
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
    const fs::path f = cacheDir / "artifacts" / "cc" / fp('c') / "files" / "lib.a";
    std::ofstream(f.string() + ".new", std::ios::binary) << "archive";
    fs::rename(f.string() + ".new", f);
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
    fs::remove(cacheDir / "artifacts" / "dd" / fp('d') / "checked");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ASSERT_FALSE(c->Check(fp('d')));
    EXPECT_EQ(c->BytesHashed(), 7u);
    ASSERT_FALSE(c->Check(fp('d')));
    EXPECT_EQ(c->BytesHashed(), 7u);
}

// ---- symbolic links (CACHE-004)

namespace {

class LinksInLocalCacheTest : public LocalCacheTest {
protected:
    void link(const std::string& rel, const std::string& target) {
        fs::create_directories((out / rel).parent_path());
        fs::create_symlink(target, out / rel);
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
        fs::path to = dir / (place == LocalCache::Place::copy ? "copied" : "linked");
        ASSERT_FALSE(c->Extract(fp('a'), to, place));
        ASSERT_TRUE(fs::is_symlink(to / "bin/sh"));
        EXPECT_EQ(fs::read_symlink(to / "bin/sh"), fs::path("busybox"));
        EXPECT_EQ(read(to / "bin/sh"), "busybox");
    }
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/sh", dir / "one/sh"));
    EXPECT_EQ(fs::read_symlink(dir / "one/sh"), fs::path("busybox"));
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/", dir / "dir"));
    EXPECT_EQ(fs::read_symlink(dir / "dir/sh"), fs::path("busybox"));
    // Placed again over an earlier placement: replaced.
    ASSERT_FALSE(c->ExtractFile(fp('a'), "bin/sh", dir / "one/sh"));
    EXPECT_EQ(fs::read_symlink(dir / "one/sh"), fs::path("busybox"));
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
        fs::remove_all(out);
        write("bin/busybox", "busybox");
        link("bin/sh", c.target);
        auto cache = open();
        auto err = cache->Store(fp(static_cast<char>('0' + k++)), out, {"bin/busybox", "bin/sh"}, "");
        ASSERT_TRUE(err) << c.target;
        EXPECT_NE(err->find("\"bin/sh\""), std::string::npos) << *err;
        EXPECT_NE(err->find("\"" + c.target + "\""), std::string::npos) << *err;
        EXPECT_NE(err->find(c.why), std::string::npos) << *err;
    }
    EXPECT_TRUE(fs::is_empty(cacheDir / "tmp"));
}

TEST_F(LinksInLocalCacheTest, CACHE004_S07_ALinkToADirectoryIsStored) {
    auto c = open();
    write("usr/lib/libc.so", "libc");
    link("lib", "usr/lib");
    ASSERT_FALSE(c->Store(fp('c'), out, {"usr/lib/libc.so", "lib"}, ""));
    ASSERT_FALSE(c->Extract(fp('c'), dir / "staged"));
    EXPECT_EQ(fs::read_symlink(dir / "staged/lib"), fs::path("usr/lib"));
    EXPECT_EQ(read(dir / "staged/lib/libc.so"), "libc");
}

TEST_F(LinksInLocalCacheTest, CACHE004_ALinkWhoseStoredTargetChangedIsCorrupt) {
    auto c = open();
    write("bin/busybox", "busybox");
    link("bin/sh", "busybox");
    ASSERT_FALSE(c->Store(fp('d'), out, {"bin/busybox", "bin/sh"}, ""));
    fs::path stored = cacheDir / "artifacts" / "dd" / fp('d') / "files" / "bin/sh";
    fs::remove(stored);
    fs::create_symlink("elsewhere", stored);
    auto err = c->Extract(fp('d'), dir / "staged");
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
    const fs::path stored = cacheDir / "artifacts" / "ee" / fp('e') / "files";
    auto source = [&](const FileEntry& e) { return stored / e.path; };
    ASSERT_FALSE(PlaceLinkCopy(a.files, "bin/ash", dir / "w/bin/ash", source));
    EXPECT_FALSE(fs::is_symlink(dir / "w/bin/ash"));
    EXPECT_EQ(read(dir / "w/bin/ash"), "busybox");
    ASSERT_FALSE(PlaceLinkCopy(a.files, "lib", dir / "w/lib", source));
    EXPECT_FALSE(fs::is_symlink(dir / "w/lib"));
    EXPECT_EQ(read(dir / "w/lib/libc.so"), "libc");
    EXPECT_FALSE(fs::is_symlink(dir / "w/lib/libc.so.6"));
    EXPECT_EQ(read(dir / "w/lib/libc.so.6"), "libc");
    // A link to a directory that holds it nests without end: an error.
    write("d/f", "f");
    std::vector<FileEntry> loop{file("d/f"), symlink("d/up", "..")};
    auto err = PlaceLinkCopy(loop, "d/up", dir / "loop", [&](const FileEntry& e) { return out / e.path; });
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("\"d/up\""), std::string::npos) << *err;
}

// ---- empty directories (CACHE-005)

namespace {

class EmptyDirsInLocalCacheTest : public LocalCacheTest {
protected:
    void mkdir(const std::string& rel) { fs::create_directories(out / rel); }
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
    static bool emptyDir(const fs::path& p) { return fs::is_directory(fs::symlink_status(p)) && fs::is_empty(p); }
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
        fs::path to = dir / (place == LocalCache::Place::copy ? "copied" : "linked");
        ASSERT_FALSE(c->Extract(fp('a'), to, place));
        EXPECT_TRUE(emptyDir(to / "tmp"));
        EXPECT_TRUE(emptyDir(to / "usr/lib"));
        EXPECT_EQ(read(to / "bin/busybox"), "busybox");
    }
    // One empty directory, and every entry below a directory output.
    ASSERT_FALSE(c->ExtractFile(fp('a'), "tmp", dir / "one/tmp"));
    EXPECT_TRUE(emptyDir(dir / "one/tmp"));
    ASSERT_FALSE(c->ExtractFile(fp('a'), "usr/", dir / "usr"));
    EXPECT_TRUE(emptyDir(dir / "usr/lib"));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_TheManifestKeepsEmptyDirectoriesBesideFilesAndLinks) {
    auto c = open();
    write("bin/busybox", "busybox");
    fs::create_symlink("usr/lib", out / "lib");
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
    const fs::path art = cacheDir / "artifacts" / "ff" / fp('f');
    std::uint64_t meta = fs::file_size(art / "manifest") + fs::file_size(art / "output") + fs::file_size(art / "used");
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
    fs::create_symlink("usr/lib", out / "lib");
    ASSERT_FALSE(c->Store(fp('c'), out, {"lib", "usr/lib"}, ""));
    ASSERT_FALSE(c->Extract(fp('c'), dir / "placed"));
    EXPECT_EQ(fs::read_symlink(dir / "placed/lib"), fs::path("usr/lib"));
    EXPECT_TRUE(fs::is_directory(dir / "placed/lib"));
    EXPECT_TRUE(emptyDir(dir / "placed/usr/lib"));
}

TEST_F(EmptyDirsInLocalCacheTest, CACHE005_ALinkCopyOfAnEmptyDirectoryIsAnEmptyDirectory) {
    std::vector<FileEntry> entries{directory("usr/lib"), symlink("lib", "usr/lib"), directory("opt/a/empty"), symlink("o", "opt")};
    ASSERT_FALSE(PlaceLinkCopy(entries, "lib", dir / "copy/lib", [&](const FileEntry& e) { return out / e.path; }));
    EXPECT_TRUE(emptyDir(dir / "copy/lib"));
    ASSERT_FALSE(PlaceLinkCopy(entries, "o", dir / "copy/o", [&](const FileEntry& e) { return out / e.path; }));
    EXPECT_TRUE(emptyDir(dir / "copy/o/a/empty"));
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
    fs::path stored = cacheDir / "artifacts" / "dd" / fp('d') / "files" / "tmp";
    fs::remove(stored);
    std::ofstream(stored) << "not a directory";
    auto err = c->Extract(fp('d'), dir / "placed");
    ASSERT_TRUE(err);
    EXPECT_NE(err->find("corrupt"), std::string::npos) << *err;
    EXPECT_FALSE(c->Has(fp('d')));
}

// Tests of the local cache (CACHE-001), on real directories.
#include "cache/local.hpp"

#include <gopp/runtime.hpp>
#include <gopp/sync.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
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

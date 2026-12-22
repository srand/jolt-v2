// Where kept evaluations are in the local cache (ENGINE-020 rules 6 and 8).
#include "keep/store.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <string>

using namespace jolt;

namespace {

std::string tempDir() {
    auto [dir, err] = gopp::os::MkdirTemp("", "jolt-kept-");
    EXPECT_FALSE(err);
    return dir.str();
}

ident::Digest digest(const std::string& s) { return ident::HashBytes(s); }

}  // namespace

TEST(ENGINE020, Store_WhatIsWrittenIsReadUnderItsNameAndKey) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    EXPECT_FALSE(store.Read("lib", digest("k1")));
    store.Write("lib", digest("k1"), "one");
    store.Write("lib", digest("k2"), std::string("t\0wo", 4));
    store.Write("app", digest("k1"), "");
    EXPECT_EQ(store.Read("lib", digest("k1")), "one");
    EXPECT_EQ(store.Read("lib", digest("k2")), std::string("t\0wo", 4));
    EXPECT_EQ(store.Read("app", digest("k1")), "");
    EXPECT_FALSE(store.Read("app", digest("k2")));
    // Another checkout's are its own.
    keep::Store other(cache, "/other", digest("build"));
    EXPECT_FALSE(other.Read("lib", digest("k1")));
    (void)gopp::os::RemoveAll(cache);
}

TEST(ENGINE020, Store_AnotherBuildOfJoltReadsNothing) {
    const std::string cache = tempDir();
    keep::Store(cache, "/ws", digest("build")).Write("lib", digest("k"), "bytes");
    EXPECT_FALSE(keep::Store(cache, "/ws", digest("another build")).Read("lib", digest("k")));
    EXPECT_EQ(keep::Store(cache, "/ws", digest("build")).Read("lib", digest("k")), "bytes");
    (void)gopp::os::RemoveAll(cache);
}

TEST(ENGINE020, Store_AFileCutShortOrChangedReadsAsNothing) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    store.Write("lib", digest("k"), "some bytes of an evaluation");
    const std::string file = store.FileOf("lib", digest("k"));
    auto [data, err] = gopp::os::ReadFile(file);
    ASSERT_FALSE(err);
    const std::string whole(reinterpret_cast<const char*>(data.data()), data.size());
    for (std::size_t n : {std::size_t(0), std::size_t(5), whole.size() - 1}) {
        ASSERT_FALSE(gopp::os::WriteFile(file, whole.substr(0, n), 0666));
        EXPECT_FALSE(store.Read("lib", digest("k"))) << n;
    }
    std::string changed = whole;
    changed[whole.size() - 40] ^= 1;
    ASSERT_FALSE(gopp::os::WriteFile(file, changed, 0666));
    EXPECT_FALSE(store.Read("lib", digest("k")));
    ASSERT_FALSE(gopp::os::WriteFile(file, "other bytes", 0666));
    EXPECT_FALSE(store.Read("lib", digest("k")));
    // Written again, it is read.
    store.Write("lib", digest("k"), "again");
    EXPECT_EQ(store.Read("lib", digest("k")), "again");
    (void)gopp::os::RemoveAll(cache);
}

TEST(ENGINE020, Store_KeepsTheFourMostRecentlyUsedOfAName) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    const gopp::time::Time now = gopp::time::Now();
    // Five, each used a second after the one before; then the oldest is read.
    for (int k = 0; k < 4; ++k) {
        store.Write("lib", digest("k" + std::to_string(k)), "v" + std::to_string(k));
        const gopp::time::Time at = now.Add(gopp::time::Duration{(k - 10) * 1000000000ll});
        ASSERT_FALSE(gopp::os::Chtimes(store.FileOf("lib", digest("k" + std::to_string(k))), at, at));
    }
    EXPECT_EQ(store.Read("lib", digest("k0")), "v0");
    store.Write("lib", digest("k4"), "v4");
    EXPECT_EQ(store.Read("lib", digest("k0")), "v0");
    EXPECT_FALSE(store.Read("lib", digest("k1")));
    EXPECT_EQ(store.Read("lib", digest("k2")), "v2");
    EXPECT_EQ(store.Read("lib", digest("k3")), "v3");
    EXPECT_EQ(store.Read("lib", digest("k4")), "v4");
    // Another name's aren't counted with them.
    store.Write("app", digest("k"), "a");
    EXPECT_EQ(store.Read("lib", digest("k2")), "v2");
    (void)gopp::os::RemoveAll(cache);
}

TEST(ENGINE020, Store_StorageKeptApartIsReadByItsHash) {
    const std::string cache = tempDir();
    keep::Store store(cache, "/ws", digest("build"));
    EXPECT_FALSE(store.HasBlob(digest("a")));
    EXPECT_FALSE(store.ReadBlob(digest("a")));
    store.WriteBlob(digest("a"), "storage");
    EXPECT_TRUE(store.HasBlob(digest("a")));
    EXPECT_EQ(store.ReadBlob(digest("a")), "storage");
    EXPECT_FALSE(keep::Store(cache, "/ws", digest("another build")).ReadBlob(digest("a")));
    // Nor is it there for another build, which keeps its own: storage that
    // counted as kept but couldn't be read would never be kept again.
    keep::Store other(cache, "/ws", digest("another build"));
    EXPECT_FALSE(other.HasBlob(digest("a")));
    EXPECT_FALSE(other.TouchBlob(digest("a")));
    other.WriteBlob(digest("a"), "its storage");
    EXPECT_EQ(other.ReadBlob(digest("a")), "its storage");
    EXPECT_EQ(store.ReadBlob(digest("a")), "storage");
    store.DropBlob(digest("a"));
    EXPECT_FALSE(store.HasBlob(digest("a")));
    (void)gopp::os::RemoveAll(cache);
}

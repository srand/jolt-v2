// The digest index (DIST-001): a file is hashed again only when its size or
// modification time changed.
#include "ident/hash.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using jolt::ident::DigestIndex;
using jolt::ident::HashFile;

namespace {

class DigestIndexTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-index-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }
    // A file last modified an hour ago, unless recent.
    fs::path write(const std::string& name, const std::string& text, bool recent = false) {
        fs::path p = dir / name;
        std::ofstream(p, std::ios::binary) << text;
        if (!recent) fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(1));
        return p;
    }
};

}  // namespace

TEST_F(DigestIndexTest, DIST001_AnUnchangedFileIsntHashedAgain) {
    fs::path a = write("a.cpp", "int a;\n");
    {
        DigestIndex idx(dir / "index");
        EXPECT_EQ(idx.Hash(a), HashFile(a));
        EXPECT_EQ(idx.Hashed(), 1u);
        idx.Save();
    }
    DigestIndex next(dir / "index");
    EXPECT_EQ(next.Hash(a), HashFile(a));
    EXPECT_EQ(next.Hashed(), 0u);
}

TEST_F(DigestIndexTest, DIST001_AChangedFileIsHashedAgain) {
    fs::path a = write("a.cpp", "int a;\n");
    fs::path b = write("b.cpp", "int b;\n");
    {
        DigestIndex idx(dir / "index");
        idx.Hash(a);
        idx.Hash(b);
        idx.Save();
    }
    write("a.cpp", "int a = 1;\n");
    DigestIndex next(dir / "index");
    EXPECT_EQ(next.Hash(a), HashFile(a));
    EXPECT_EQ(next.Hash(b), HashFile(b));
    EXPECT_EQ(next.Hashed(), 1u);
}

TEST_F(DigestIndexTest, DIST001_ASameSizeEditWithANewTimeIsHashedAgain) {
    fs::path a = write("a.cpp", "int a;\n");
    auto t = fs::last_write_time(a);
    {
        DigestIndex idx(dir / "index");
        idx.Hash(a);
        idx.Save();
    }
    std::ofstream(a, std::ios::binary) << "int b;\n";
    fs::last_write_time(a, t + std::chrono::seconds(1));
    DigestIndex next(dir / "index");
    EXPECT_EQ(next.Hash(a), HashFile(a));
    EXPECT_EQ(next.Hashed(), 1u);
}

TEST_F(DigestIndexTest, ARecentlyModifiedFileIsntTrusted) {
    // Changed again within the same tick, its time wouldn't show it.
    fs::path a = write("a.cpp", "int a;\n", /*recent=*/true);
    {
        DigestIndex idx(dir / "index");
        idx.Hash(a);
        idx.Save();
    }
    DigestIndex next(dir / "index");
    next.Hash(a);
    EXPECT_EQ(next.Hashed(), 1u);
}

TEST_F(DigestIndexTest, SavesKeepWhatOtherProcessesSaved) {
    fs::path a = write("a.cpp", "int a;\n");
    fs::path b = write("b.cpp", "int b;\n");
    DigestIndex one(dir / "index"), two(dir / "index");
    one.Hash(a);
    two.Hash(b);
    one.Save();
    two.Save();
    DigestIndex next(dir / "index");
    next.Hash(a);
    next.Hash(b);
    EXPECT_EQ(next.Hashed(), 0u);
}

TEST_F(DigestIndexTest, AFileThatCantBeReadHasNoHash) {
    DigestIndex idx(dir / "index");
    EXPECT_FALSE(idx.Hash(dir / "missing"));
}

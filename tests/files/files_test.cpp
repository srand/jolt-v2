// Unit tests of the primitives tree and archive (FILES-001, FILES-002):
// their field checks, the destinations of a tree, its conflicts and the
// target rule of its links, and the deterministic archives: their order,
// fixed metadata and formats, read back with go++'s readers.
#include "files/files.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/archive/tar.hpp>
#include <gopp/archive/zip.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/zstd.hpp>

#include <map>

using namespace jolt;
using namespace jolt::testing;
using dsl::Value;

namespace {

files::Item item(std::string path, std::string key, files::Item::Kind kind = files::Item::Kind::file, std::string target = {}) {
    files::Item i;
    i.path = std::move(path);
    i.key = std::move(key);
    i.kind = kind;
    i.target = std::move(target);
    return i;
}

cxx::FieldValues treeFields(std::vector<std::pair<std::string, Value>> entries) { return {{"files", Value::Map(std::move(entries))}}; }

std::string sha256(const std::string& data) {
    auto sum = gopp::sha256::Sum256(data);
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (auto c : sum) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

// A tar entry as a test looks at it.
struct TarEntry {
    std::string name;
    char type = 0;
    std::int64_t mode = 0;
    std::int64_t uid = -1, gid = -1;
    std::string uname, gname;
    std::int64_t mtime = -1;
    std::string link;
    std::string content;
    std::map<std::string, std::string> pax;
};

std::vector<TarEntry> readTar(const std::string& data) {
    namespace tar = gopp::tar;
    std::vector<TarEntry> out;
    auto tr = tar::NewReader(gopp::bytes::NewBufferString(data));
    for (;;) {
        auto [h, err] = tr->Next();
        if (err == gopp::io::EOF_) break;
        if (err) {
            ADD_FAILURE() << err.Error().view();
            break;
        }
        TarEntry e;
        e.name = std::string(h.Name.view());
        e.type = static_cast<char>(h.Typeflag);
        e.mode = h.Mode;
        e.uid = h.Uid;
        e.gid = h.Gid;
        e.uname = std::string(h.Uname.view());
        e.gname = std::string(h.Gname.view());
        e.mtime = h.ModTime.Unix();
        e.link = std::string(h.Linkname.view());
        for (const auto& [k, v] : h.PAXRecords) e.pax[std::string(k.view())] = std::string(v.view());
        auto [content, rerr] = gopp::io::ReadAll(*tr);
        EXPECT_FALSE(rerr);
        e.content = std::string(gopp::asStringView(content));
        out.push_back(std::move(e));
    }
    return out;
}

class ArchiveTest : public ::testing::Test {
protected:
    std::string base;

    void SetUp() override {
        base = Join(TempDir(), "jolt-files-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        MkdirAll(base);
    }
    void TearDown() override { RemoveAll(base); }

    // The tree of FILES-002's Background: bin/app (executable) and
    // etc/app.conf, below dir.
    std::string tree(const std::string& name, unsigned filePerm = 0644, unsigned exePerm = 0755) {
        const std::string dir = Join(base, name);
        MkdirAll(Join(dir, "bin"));
        MkdirAll(Join(dir, "etc"));
        WriteFile(Join(dir, "bin/app"), "#!/bin/sh\necho app\n", exePerm);
        Chmod(Join(dir, "bin/app"), exePerm);
        WriteFile(Join(dir, "etc/app.conf"), "level = 2\n", filePerm);
        Chmod(Join(dir, "etc/app.conf"), filePerm);
        return dir;
    }
    std::vector<files::Item> list(const std::string& dir, bool emptyDirs = true) {
        auto r = files::ListDirectory(dir, emptyDirs, false);
        if (auto* e = std::get_if<std::string>(&r)) {
            ADD_FAILURE() << *e;
            return {};
        }
        return std::get<std::vector<files::Item>>(r);
    }
    std::string pack(const std::string& dir, const std::string& format, bool emptyDirs = true) {
        const std::string to = Join(base, "out." + format);
        auto e = files::WriteArchive(list(dir, emptyDirs), format, to);
        EXPECT_FALSE(e) << *e;
        return ReadFile(to);
    }
};

}  // namespace

// ---- FILES-001: fields and destinations

TEST(FILES001, DestinationsAreRelativePathsInTheTree) {
    for (const std::string ok : {"bin/app", "etc/app.conf", "a", ".", "share/doc", "a.b/c..d"}) EXPECT_FALSE(files::BadDestination(ok)) << ok;
    for (const std::string bad : {"", "/etc/app", "../app.conf", "etc//app", "etc/", "a/./b", "a/../b", "./a", "a\\b", ".."}) {
        EXPECT_TRUE(files::BadDestination(bad)) << bad;
    }
}

TEST(FILES001, S07_AKeyThatIsntADestinationIsAnErrorNamingTheTaskAndTheKey) {
    auto names = [](const std::string&) { return std::string("tree.files"); };
    for (const std::string key : {"/etc/app", "../app.conf", "etc//app", ""}) {
        auto r = files::CheckTree(treeFields({{key, Value::Path("release/app.conf")}}), "app.release", names);
        ASSERT_TRUE(std::holds_alternative<files::FieldError>(r)) << key;
        const auto& e = std::get<files::FieldError>(r);
        EXPECT_EQ(e.field, "files");
        EXPECT_EQ(e.key, key);
        EXPECT_NE(e.message.find("\"app.release\""), std::string::npos) << e.message;
        EXPECT_NE(e.message.find("tree.files"), std::string::npos) << e.message;
        EXPECT_NE(e.message.find("the key \"" + key + "\""), std::string::npos) << e.message;
    }
}

TEST(FILES001, TheEntriesAreSortedByDestinationAndTheOutputIsTree) {
    auto r = files::CheckTree(treeFields({{"etc/app.conf", Value::Path("release/app.conf")}, {"bin/app", Value::Generated("app@c/mk.app#0", "app")}}),
                              "app.release");
    ASSERT_TRUE(std::holds_alternative<files::TreeJob>(r));
    const auto& j = std::get<files::TreeJob>(r);
    ASSERT_EQ(j.entries.size(), 2u);
    EXPECT_EQ(j.entries[0].dest, "bin/app");
    EXPECT_EQ(j.entries[0].source.producer, "app@c/mk.app#0");
    EXPECT_EQ(j.entries[1].dest, "etc/app.conf");
    EXPECT_EQ(files::TreeOutputs(), std::vector<std::string>{"tree/"});
    // An empty files is an empty tree.
    r = files::CheckTree({}, "empty");
    ASSERT_TRUE(std::holds_alternative<files::TreeJob>(r));
    EXPECT_TRUE(std::get<files::TreeJob>(r).entries.empty());
}

// ---- FILES-001: conflicts (rule 5)

TEST(FILES001, S04_TwoFilesAtOnePathConflict) {
    auto c = files::FindConflict({item("share/doc/README.md", "share/doc"), item("share/doc/LICENSE", "share/doc"), item("share/doc/README.md", "share/doc/README.md")});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->path, "share/doc/README.md");
    EXPECT_EQ(c->first, "share/doc");
    EXPECT_EQ(c->second, "share/doc/README.md");
    EXPECT_EQ(files::ConflictMessage(*c), "the path \"share/doc/README.md\" of the tree is placed by both \"share/doc\" and \"share/doc/README.md\"");
}

TEST(FILES001, AFileWhereADirectoryIsPlacedConflictsEitherWay) {
    auto c = files::FindConflict({item("include/app.h", "include"), item("include", "x")});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->path, "include");
    EXPECT_EQ(c->first, "include");
    EXPECT_EQ(c->second, "x");
    c = files::FindConflict({item("include", "x"), item("include/app.h", "include")});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->path, "include");
    // A link is no directory: a file below a link's path conflicts too.
    c = files::FindConflict({item("lib", "a", files::Item::Kind::link, "usr/lib"), item("lib/x.so", "b")});
    ASSERT_TRUE(c);
    EXPECT_EQ(c->path, "lib");
}

TEST(FILES001, DirectoriesAtOnePathMergeAndAnEntryBelowADirectorySourceIsFine) {
    EXPECT_FALSE(files::FindConflict({item("include/a.h", "include"), item("include/b.h", "x/include"), item("include", "y", files::Item::Kind::dir),
                                      item("include/sub/c.h", "include/sub/c.h")}));
}

// ---- FILES-001: links (rule 6)

TEST(FILES001, S08_ALinkInsideTheTreeIsKeptOneLeadingOutsideOrToNothingIsAnError) {
    std::vector<files::Item> items = {item("share/doc/LICENSE", "share/doc"), item("share/doc/COPYING", "share/doc", files::Item::Kind::link, "LICENSE"),
                                      item("etc/app.conf", "etc/app.conf")};
    EXPECT_FALSE(files::BadLink(items));
    items[1].target = "../app.conf";
    auto bad = files::BadLink(items);
    ASSERT_TRUE(bad);
    EXPECT_NE(bad->find("\"share/doc/COPYING\""), std::string::npos) << *bad;
    EXPECT_NE(bad->find("\"../app.conf\""), std::string::npos) << *bad;
    EXPECT_NE(bad->find("names nothing in the tree"), std::string::npos) << *bad;
    items[1].target = "../../../../etc/passwd";
    bad = files::BadLink(items);
    ASSERT_TRUE(bad);
    EXPECT_NE(bad->find("leads outside the tree"), std::string::npos) << *bad;
    items[1].target = "/etc/passwd";
    bad = files::BadLink(items);
    ASSERT_TRUE(bad);
    EXPECT_NE(bad->find("isn't relative"), std::string::npos) << *bad;
    // A link to an empty directory of the tree names something.
    EXPECT_FALSE(files::BadLink({item("tmp", "x", files::Item::Kind::dir), item("var/tmp", "x", files::Item::Kind::link, "../tmp")}));
}

// ---- FILES-002: fields

TEST(FILES002, TheNameIsTheTasksByDefaultAndTheFileIsNameDotFormat) {
    auto r = files::CheckArchive({{"dir", Value::Path("release")}}, "app.release");
    ASSERT_TRUE(std::holds_alternative<files::ArchiveJob>(r));
    const auto& j = std::get<files::ArchiveJob>(r);
    EXPECT_EQ(j.format, "tar.gz");
    EXPECT_EQ(j.name, "app.release");
    EXPECT_EQ(files::ArchiveOutputs(j), std::vector<std::string>{"app.release.tar.gz"});
    r = files::CheckArchive({{"dir", Value::Path("release")}, {"format", Value::String("zip")}, {"name", Value::String("rootfs")}}, "app.release");
    ASSERT_TRUE(std::holds_alternative<files::ArchiveJob>(r));
    EXPECT_EQ(files::ArchiveOutputs(std::get<files::ArchiveJob>(r)), std::vector<std::string>{"rootfs.zip"});
}

TEST(FILES002, S07_S08_AFormatNotInTheListAndAnInvalidNameAreErrors) {
    auto names = [](const std::string& f) { return "archive." + f; };
    auto r = files::CheckArchive({{"dir", Value::Path("release")}, {"format", Value::String("rar")}}, "app.release", names);
    ASSERT_TRUE(std::holds_alternative<files::FieldError>(r));
    EXPECT_EQ(std::get<files::FieldError>(r).field, "format");
    EXPECT_NE(std::get<files::FieldError>(r).message.find("\"rar\""), std::string::npos);
    for (const std::string bad : {"..", ".", "out/app", "out\\app"}) {
        r = files::CheckArchive({{"dir", Value::Path("release")}, {"name", Value::String(bad)}}, "app.release", names);
        ASSERT_TRUE(std::holds_alternative<files::FieldError>(r)) << bad;
        EXPECT_EQ(std::get<files::FieldError>(r).field, "name");
        EXPECT_NE(std::get<files::FieldError>(r).message.find("archive.name"), std::string::npos);
        EXPECT_NE(std::get<files::FieldError>(r).message.find("\"app.release\""), std::string::npos);
    }
    EXPECT_TRUE(files::BadArchiveName(""));
    EXPECT_FALSE(files::BadArchiveName("app-1.0"));
}

// ---- FILES-002: packing

TEST_F(ArchiveTest, FILES002_S01_ATarGzHoldsTheEntriesInPathOrderWithFixedMetadata) {
    const std::string data = pack(tree("t"), "tar.gz");
    // The gzip header: no file name or comment (FLG 0), modification time 0.
    ASSERT_GT(data.size(), 10u);
    EXPECT_EQ(static_cast<unsigned char>(data[0]), 0x1f);
    EXPECT_EQ(static_cast<unsigned char>(data[1]), 0x8b);
    EXPECT_EQ(data[3], 0);
    EXPECT_EQ(data.substr(4, 4), std::string(4, '\0'));
    auto [zr, err] = gopp::gzip::NewReader(gopp::bytes::NewBufferString(data));
    ASSERT_FALSE(err);
    auto [plain, rerr] = gopp::io::ReadAll(*zr);
    ASSERT_FALSE(rerr);
    auto entries = readTar(std::string(gopp::asStringView(plain)));
    ASSERT_EQ(entries.size(), 4u);
    EXPECT_EQ(entries[0].name, "bin/");
    EXPECT_EQ(entries[1].name, "bin/app");
    EXPECT_EQ(entries[2].name, "etc/");
    EXPECT_EQ(entries[3].name, "etc/app.conf");
    for (const auto& e : entries) {
        EXPECT_EQ(e.mtime, 0) << e.name;
        EXPECT_EQ(e.uid, 0) << e.name;
        EXPECT_EQ(e.gid, 0) << e.name;
        EXPECT_EQ(e.uname, "") << e.name;
        EXPECT_EQ(e.gname, "") << e.name;
        EXPECT_TRUE(e.pax.empty()) << e.name;
    }
    EXPECT_EQ(entries[0].mode, 0755);
    EXPECT_EQ(entries[1].mode, FilesCanBeExecutable ? 0755 : 0644) << "on Windows no file is executable (IDENT-001 rule 5)";
    EXPECT_EQ(entries[2].mode, 0755);
    EXPECT_EQ(entries[3].mode, 0644);
    EXPECT_EQ(entries[1].content, "#!/bin/sh\necho app\n");
    // ustar: the magic of POSIX ustar at offset 257 of the first header.
    const std::string tarData(gopp::asStringView(plain));
    EXPECT_EQ(tarData.substr(257, 6), std::string("ustar\0", 6));
}

TEST_F(ArchiveTest, FILES002_S02_TheSameTreeGivesTheSameBytesWhateverItsTimesAndPermissions) {
    const std::string a = tree("a");
    const std::string b = tree("b", 0600, 0700);  // as made with umask 0077
    SetModTime(Join(b, "etc/app.conf"), 1'700'000'000'000'000'000LL);
    SetModTime(Join(b, "bin/app"), 1'600'000'000'000'000'000LL);
    for (const std::string& format : files::Formats()) {
        const std::string first = pack(a, format), second = pack(b, format);
        EXPECT_FALSE(first.empty()) << format;
        EXPECT_EQ(sha256(first), sha256(second)) << format;
    }
}

TEST_F(ArchiveTest, FILES002_S03_AZipKeepsLinksAndEmptyDirectoriesWithFixedTimes) {
    const std::string dir = Join(base, "rootfs");
    MkdirAll(Join(dir, "bin"));
    MkdirAll(Join(dir, "tmp"));
    WriteFile(Join(dir, "bin/busybox"), "busybox\n", 0755);
    Chmod(Join(dir, "bin/busybox"), 0755);
    ASSERT_TRUE(Symlink("busybox", Join(dir, "bin/sh")));
    pack(dir, "zip");
    auto [zr, err] = gopp::zip::OpenReader(Join(base, "out.zip"));
    ASSERT_FALSE(err) << err.Error().view();
    std::vector<std::string> names;
    for (const auto& f : zr->File) {
        names.push_back(std::string(f->Name.view()));
        EXPECT_EQ(f->ModifiedDate, (0 << 9) | (1 << 5) | 1) << f->Name.view();
        EXPECT_EQ(f->ModifiedTime, 0) << f->Name.view();
        EXPECT_EQ(f->Extra.size(), 0u) << f->Name.view();
        EXPECT_EQ(f->ExternalAttrs >> 16 >> 12, f->Name.view().ends_with("/") ? 004u : f->Name.view() == "bin/sh" ? 012u : 010u) << f->Name.view();
    }
    ASSERT_EQ(names, (std::vector<std::string>{"bin/", "bin/busybox", "bin/sh", "tmp/"}));
    const auto& sh = zr->File[2];
    EXPECT_EQ((sh->ExternalAttrs >> 16) & 07777, 0777u);
    EXPECT_EQ(sh->Method, gopp::zip::Store);
    EXPECT_TRUE(sh->Mode() & gopp::fs::ModeSymlink);
    auto [rc, oerr] = sh->Open();
    ASSERT_FALSE(oerr);
    auto [target, rerr] = gopp::io::ReadAll(*rc);
    EXPECT_EQ(std::string(gopp::asStringView(target)), "busybox");
    EXPECT_EQ(zr->File[1]->Method, gopp::zip::Deflate);
    EXPECT_EQ((zr->File[1]->ExternalAttrs >> 16) & 07777, 0755u);
    zr->Close();
}

TEST_F(ArchiveTest, FILES002_S04_ATarZstIsAZstdCompressedTar) {
    const std::string data = pack(tree("t"), "tar.zst");
    ASSERT_GT(data.size(), 4u);
    EXPECT_EQ(data.substr(0, 4), std::string("\x28\xb5\x2f\xfd", 4));
    auto [dec, err] = gopp::zstd::NewReader(gopp::bytes::NewBufferString(data));
    ASSERT_FALSE(err);
    auto [plain, rerr] = gopp::io::ReadAll(*dec);
    ASSERT_FALSE(rerr);
    auto entries = readTar(std::string(gopp::asStringView(plain)));
    ASSERT_EQ(entries.size(), 4u);
    EXPECT_EQ(entries[3].name, "etc/app.conf");
    EXPECT_EQ(entries[3].content, "level = 2\n");
}

TEST_F(ArchiveTest, FILES002_APlainTarIsUncompressedAndAPaxHeaderOnlyForALongName) {
    const std::string dir = tree("t");
    const std::string longName(120, 'x');
    const std::string longDir = std::string(160, 'd');
    WriteFile(Join(dir, longDir, longName), "long\n");
    const std::string data = pack(dir, "tar");
    auto entries = readTar(data);
    ASSERT_EQ(entries.size(), 6u);
    bool found = false;
    for (const auto& e : entries) {
        if (e.name == longDir + "/" + longName) {
            found = true;
            EXPECT_FALSE(e.pax.empty()) << "a PAX header for a path ustar can't hold";
        }
        if (e.name.size() <= 100) {
            EXPECT_TRUE(e.pax.empty()) << e.name;
        }
    }
    EXPECT_TRUE(found);
}

TEST_F(ArchiveTest, FILES002_AWorkspaceDirectoryHasNoEmptyDirectoriesAndSkipsJolt) {
    const std::string dir = tree("t");
    MkdirAll(Join(dir, "drafts"));
    WriteFile(Join(dir, ".jolt/out/x"), "x\n");
    auto r = files::ListDirectory(dir, false, true);
    ASSERT_TRUE(std::holds_alternative<std::vector<files::Item>>(r));
    std::vector<std::string> paths;
    for (const auto& i : std::get<std::vector<files::Item>>(r)) paths.push_back(i.path);
    EXPECT_EQ(paths, (std::vector<std::string>{"bin", "bin/app", "etc", "etc/app.conf"}));
    r = files::ListDirectory(dir, true, false);
    paths.clear();
    for (const auto& i : std::get<std::vector<files::Item>>(r)) paths.push_back(i.path);
    EXPECT_EQ(paths, (std::vector<std::string>{".jolt", ".jolt/out", ".jolt/out/x", "bin", "bin/app", "drafts", "etc", "etc/app.conf"}));
}

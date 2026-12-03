// Unit tests of go toolchain identities (IDENT-001 rule 15).
#include "ident/go.hpp"

#include "ident/run.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace jolt::ident;
namespace fs = std::filesystem;

namespace {

class GoIdentityTest : public ::testing::Test {
protected:
    fs::path base, goroot;
    void SetUp() override {
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("goid-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        goroot = base / "go";
        write("bin/go", "#!go\n");
        fs::permissions(goroot / "bin/go", fs::perms::owner_exec, fs::perm_options::add);
        write("src/fmt/print.go", "package fmt\n");
        write("pkg/tool/linux_amd64/compile", "compile\n");
        fs::create_directories(base / "ws");
        // Old enough for the index to keep their hashes (IDENT-001 rule 13).
        for (auto& e : fs::recursive_directory_iterator(goroot)) {
            if (e.is_regular_file()) fs::last_write_time(e.path(), fs::file_time_type::clock::now() - std::chrono::hours(1));
        }
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((goroot / rel).parent_path());
        std::ofstream(goroot / rel, std::ios::binary) << text;
    }
    Digest identity(WorkspaceIndex& index, const std::string& version = "1.23.4") {
        auto id = GoIdentity(version, goroot, index);
        EXPECT_EQ(id.index(), 0u) << (id.index() ? std::get<1>(id) : "");
        return id.index() ? Digest{} : std::get<Digest>(id);
    }
};

}  // namespace

TEST(IDENT001, S11_GoVersionIsGoversionWithoutGo) {
    EXPECT_EQ(GoVersion("go1.23.4"), "1.23.4");
    EXPECT_EQ(GoVersion("go1.24rc1 X:boringcrypto"), "1.24rc1");
}

TEST_F(GoIdentityTest, S11_TheIdentityIsTheKindTheVersionAndEveryFileUnderGoroot) {
    WorkspaceIndex index(base / "ws", base / "index");
    Digest a = identity(index);
    EXPECT_EQ(identity(index), a);
    EXPECT_NE(identity(index, "1.23.5"), a);
    write("src/fmt/extra.go", "package fmt\n");
    EXPECT_NE(identity(index), a);
}

TEST_F(GoIdentityTest, S12_AChangedFileUnderGorootChangesTheIdentity) {
    WorkspaceIndex index(base / "ws", base / "index");
    Digest a = identity(index);
    write("src/fmt/print.go", "package fmt // changed\n");
    EXPECT_NE(identity(index), a);
    // So does the executable flag of a file.
    Digest b = identity(index);
    fs::permissions(goroot / "src/fmt/print.go", fs::perms::owner_exec, fs::perm_options::add);
    EXPECT_NE(identity(index), b);
}

TEST_F(GoIdentityTest, S13_FilesUnderGorootAreHashedAgainOnlyWhenOneChanges) {
    WorkspaceIndex index(base / "ws", base / "index");
    Digest a = identity(index);
    std::size_t hashed = index.Hashed();
    EXPECT_EQ(identity(index), a);
    EXPECT_EQ(index.Hashed(), hashed);
}

TEST_F(GoIdentityTest, S11_FilesBehindALinkOfGorootCountByContent) {
    // A distribution's GOROOT links src elsewhere.
    fs::path share = base / "share" / "src";
    fs::create_directories(share / "os");
    std::ofstream(share / "os" / "file.go", std::ios::binary) << "package os\n";
    fs::create_directory_symlink(share, goroot / "lib-src");
    WorkspaceIndex index(base / "ws", base / "index");
    std::vector<std::string> dirs;
    auto a = GoIdentity("1.23.4", goroot, index, &dirs);
    ASSERT_EQ(a.index(), 0u);
    EXPECT_NE(std::find(dirs.begin(), dirs.end(), fs::canonical(share).string()), dirs.end());
    std::ofstream(share / "os" / "file.go", std::ios::binary) << "package os // changed\n";
    auto b = GoIdentity("1.23.4", goroot, index);
    ASSERT_EQ(b.index(), 0u);
    EXPECT_NE(std::get<Digest>(a), std::get<Digest>(b));
}

TEST(IDENT001, S14_ANixGoIsIdentifiedByItsStorePathNames) {
    std::vector<std::string> a = {"/nix/store/k2b9x-go-1.23.4", "/nix/store/aaaa-glibc-2.40"};
    std::vector<std::string> b = {"/nix/store/aaaa-glibc-2.40", "/nix/store/k2b9x-go-1.23.4"};
    EXPECT_EQ(GoNixIdentity("1.23.4", a), GoNixIdentity("1.23.4", b));
    EXPECT_NE(GoNixIdentity("1.23.4", a), GoNixIdentity("1.23.5", a));
    EXPECT_NE(GoNixIdentity("1.23.4", a), GoNixIdentity("1.23.4", {"/nix/store/zzzz-go-1.23.4"}));
}

TEST(IDENT001, S11_AGoOnPathIsFoundWithItsLinksFollowed) {
    auto v = Output({"go", "env", "GOVERSION"});
    if (!v) GTEST_SKIP() << "no go on PATH";
    auto exe = Output({"sh", "-c", "command -v go"});
    ASSERT_TRUE(exe);
    std::string path = exe->substr(0, exe->find('\n'));
    auto q = QueryGo(path);
    ASSERT_EQ(q.index(), 0u) << std::get<1>(q);
    EXPECT_TRUE(fs::is_directory(fs::path(std::get<GoEnv>(q).goroot) / "src"));
    EXPECT_EQ(std::get<GoEnv>(q).version, GoVersion(v->substr(0, v->find('\n'))));
}

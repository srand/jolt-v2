// Unit tests of go toolchain identities (IDENT-001 rule 15).
#include "ident/go.hpp"
#include "files/paths.hpp"

#include "ident/run.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <cstdint>
#include <string>

using namespace jolt::ident;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// Adds the owner's executable bit to the file's mode.
void addOwnerExec(const std::string& p) {
    auto [fi, err] = os::Stat(p);
    ASSERT_FALSE(err);
    ASSERT_FALSE(os::Chmod(p, fi->Mode() | 0100));
}

class GoIdentityTest : public ::testing::Test {
protected:
    std::string base, goroot;
    void SetUp() override {
        auto [home, ok] = os::LookupEnv("HOME");
        base = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests",
                              "goid-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        (void)os::RemoveAll(base);
        goroot = base + "/go";
        write("bin/go", "#!go\n");
        addOwnerExec(goroot + "/bin/go");
        write("src/fmt/print.go", "package fmt\n");
        write("pkg/tool/linux_amd64/compile", "compile\n");
        ASSERT_FALSE(os::MkdirAll(base + "/ws", 0777));
        // Old enough for the index to keep their hashes (IDENT-001 rule 13).
        const auto old = gopp::time::Now().Add(-gopp::time::Hour);
        ASSERT_FALSE(filepath::WalkDir(goroot, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            if (d->Type().IsRegular()) return os::Chtimes(p, gopp::time::Time{}, old);
            return nullptr;
        }));
    }
    void TearDown() override { (void)os::RemoveAll(base); }
    void write(const std::string& rel, const std::string& text) {
        const std::string p = goroot + "/" + rel;
        ASSERT_FALSE(os::MkdirAll(filepath::Dir(p), 0777));
        ASSERT_FALSE(os::WriteFile(p, text, 0666));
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
    WorkspaceIndex index(base + "/ws", base + "/index");
    Digest a = identity(index);
    EXPECT_EQ(identity(index), a);
    EXPECT_NE(identity(index, "1.23.5"), a);
    write("src/fmt/extra.go", "package fmt\n");
    EXPECT_NE(identity(index), a);
}

TEST_F(GoIdentityTest, S12_AChangedFileUnderGorootChangesTheIdentity) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    Digest a = identity(index);
    write("src/fmt/print.go", "package fmt // changed\n");
    EXPECT_NE(identity(index), a);
    // So does the executable flag of a file.
    Digest b = identity(index);
    addOwnerExec(goroot + "/src/fmt/print.go");
    EXPECT_NE(identity(index), b);
}

TEST_F(GoIdentityTest, S13_FilesUnderGorootAreHashedAgainOnlyWhenOneChanges) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    Digest a = identity(index);
    std::size_t hashed = index.Hashed();
    EXPECT_EQ(identity(index), a);
    EXPECT_EQ(index.Hashed(), hashed);
}

TEST_F(GoIdentityTest, S11_FilesBehindALinkOfGorootCountByContent) {
    // A distribution's GOROOT links src elsewhere.
    const std::string share = base + "/share/src";
    ASSERT_FALSE(os::MkdirAll(share + "/os", 0777));
    ASSERT_FALSE(os::WriteFile(share + "/os/file.go", "package os\n", 0666));
    ASSERT_FALSE(os::Symlink(share, goroot + "/lib-src"));
    WorkspaceIndex index(base + "/ws", base + "/index");
    std::vector<std::string> dirs;
    auto a = GoIdentity("1.23.4", goroot, index, &dirs);
    ASSERT_EQ(a.index(), 0u);
    auto [real, rerr] = filepath::EvalSymlinks(share);
    ASSERT_FALSE(rerr);
    EXPECT_NE(std::find(dirs.begin(), dirs.end(), real.str()), dirs.end());
    ASSERT_FALSE(os::WriteFile(share + "/os/file.go", "package os // changed\n", 0666));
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
    auto [src, serr] = os::Stat(filepath::Join(std::get<GoEnv>(q).goroot, "src"));
    EXPECT_TRUE(!serr && src->IsDir());
    EXPECT_EQ(std::get<GoEnv>(q).version, GoVersion(v->substr(0, v->find('\n'))));
}

// ---- IDENT-003: what go env reports is kept between runs, with the go on
// PATH (skipped without one).

TEST(IDENT003, AGoToolchainsDiscoveryIsKeptUntilProbed) {
    auto exe = Output({"sh", "-c", "command -v go"});
    if (!exe || exe->empty()) GTEST_SKIP() << "no go on PATH";
    auto [home, ok] = os::LookupEnv("HOME");
    const std::string base = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests", "gokept-" + std::to_string(os::Getpid())).str();
    (void)os::RemoveAll(base);
    ASSERT_FALSE(os::MkdirAll(base + "/ws", 0777));
    WorkspaceIndex index(base + "/ws", base + "/index");
    const std::string go = exe->substr(0, exe->find('\n'));
    const std::string cache = base + "/cache";
    const std::uint64_t before = ToolchainDiscoveries();
    bool ran = false;
    auto first = DiscoverGo(go, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(first.index(), 0u) << std::get<1>(first);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 1);
    ran = false;
    auto again = DiscoverGo(go, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(again.index(), 0u) << std::get<1>(again);
    EXPECT_FALSE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 1) << "go env ran again";
    EXPECT_EQ(std::get<GoToolchain>(again).goroot, std::get<GoToolchain>(first).goroot);
    EXPECT_EQ(std::get<GoToolchain>(again).version, std::get<GoToolchain>(first).version);
    EXPECT_EQ(std::get<GoToolchain>(again).identity, std::get<GoToolchain>(first).identity);
    // --probe-toolchains runs it again, and keeps what it found.
    (void)DiscoverGo(go, index, cache, {}, {}, /*probe=*/true);
    EXPECT_EQ(ToolchainDiscoveries(), before + 2);
    (void)DiscoverGo(go, index, cache);
    EXPECT_EQ(ToolchainDiscoveries(), before + 2);
    // Another environment for go is another key.
    (void)DiscoverGo(go, index, cache, {{"GOFLAGS", "-mod=mod"}});
    EXPECT_EQ(ToolchainDiscoveries(), before + 3);
    (void)os::RemoveAll(base);
}

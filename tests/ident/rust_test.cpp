// Unit tests of rust toolchain identities (RUST-001 rule 1, IDENT-001).
#include "ident/rust.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <string>

using namespace jolt::ident;
namespace os = gopp::os;
namespace filepath = gopp::filepath;

namespace {

class RustIdentityTest : public ::testing::Test {
protected:
    std::string base, sysroot;
    void SetUp() override {
        auto [home, ok] = os::LookupEnv("HOME");
        base = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests",
                              "rustid-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        (void)os::RemoveAll(base);
        sysroot = base + "/rust";
        write(sysroot + "/bin/rustc", "rustc\n");
        write(sysroot + "/bin/cargo", "cargo\n");
        write(sysroot + "/lib/rustlib/x86_64-unknown-linux-gnu/lib/libstd.rlib", "std\n");
        ASSERT_FALSE(os::MkdirAll(base + "/ws", 0777));
        // Old enough for the index to keep their hashes (IDENT-001 rule 13).
        const auto old = gopp::time::Now().Add(-gopp::time::Hour);
        ASSERT_FALSE(filepath::WalkDir(sysroot, [&](std::string_view p, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
            if (err) return err;
            if (d->Type().IsRegular()) return os::Chtimes(p, gopp::time::Time{}, old);
            return nullptr;
        }));
    }
    void TearDown() override { (void)os::RemoveAll(base); }
    void write(const std::string& p, const std::string& text) {
        ASSERT_FALSE(os::MkdirAll(filepath::Dir(p), 0777));
        ASSERT_FALSE(os::WriteFile(p, text, 0666));
    }
    Digest identity(WorkspaceIndex& index, const std::string& version = "1.99.1", const std::string& cargo = {}) {
        auto id = RustIdentity(version, "x86_64-unknown-linux-gnu", sysroot, cargo.empty() ? sysroot + "/bin/cargo" : cargo, index);
        EXPECT_EQ(id.index(), 0u) << (id.index() ? std::get<1>(id) : "");
        return id.index() ? Digest{} : std::get<Digest>(id);
    }
};

}  // namespace

TEST(RUST001, RustcVersionsReleaseAndHost) {
    auto r = ParseRustcVersion("rustc 1.99.1 (58cf8f9c3 2026-10-13)\nbinary: rustc\ncommit-hash: 58cf\nhost: x86_64-unknown-linux-gnu\nrelease: 1.99.1\n");
    EXPECT_EQ(r.version, "1.99.1");
    EXPECT_EQ(r.host, "x86_64-unknown-linux-gnu");
}

TEST_F(RustIdentityTest, RUST001_TheIdentityIsTheVersionTheHostAndEveryFileOfTheSysroot) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    Digest a = identity(index);
    EXPECT_EQ(identity(index), a);
    EXPECT_NE(identity(index, "1.99.2"), a);
    write(sysroot + "/lib/rustlib/x86_64-unknown-linux-gnu/lib/libstd.rlib", "std changed\n");
    Digest b = identity(index);
    EXPECT_NE(b, a);
    // cargo outside the sysroot counts by its content.
    write(base + "/cargo/bin/cargo", "cargo\n");
    Digest c = identity(index, "1.99.1", base + "/cargo/bin/cargo");
    EXPECT_NE(c, b);
    write(base + "/cargo/bin/cargo", "cargo 2\n");
    EXPECT_NE(identity(index, "1.99.1", base + "/cargo/bin/cargo"), c);
}

TEST_F(RustIdentityTest, RUST001_TheTargetIsPartOfAJobsIdentityAndNeedsItsStandardLibrary) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    Digest a = identity(index);
    EXPECT_NE(RustTargetIdentity(a, "x86_64-unknown-linux-gnu"), RustTargetIdentity(a, "x86_64-unknown-linux-musl"));
    RustToolchain t;
    t.sysroot = sysroot;
    EXPECT_TRUE(HasRustTarget(t, "x86_64-unknown-linux-gnu"));
    EXPECT_FALSE(HasRustTarget(t, "x86_64-unknown-linux-musl"));
}

TEST(RUST001, ANixRustIsIdentifiedByItsStorePathNames) {
    std::vector<std::string> a = {"/nix/store/k2b9x-rustc-1.99.1", "/nix/store/aaaa-cargo-1.99.1"};
    std::vector<std::string> b = {"/nix/store/aaaa-cargo-1.99.1", "/nix/store/k2b9x-rustc-1.99.1"};
    const std::string host = "x86_64-unknown-linux-gnu";
    EXPECT_EQ(RustNixIdentity("1.99.1", host, a), RustNixIdentity("1.99.1", host, b));
    EXPECT_NE(RustNixIdentity("1.99.1", host, a), RustNixIdentity("1.99.2", host, a));
    EXPECT_NE(RustNixIdentity("1.99.1", host, a), RustNixIdentity("1.99.1", "aarch64-unknown-linux-gnu", a));
}

// RUST-001 rule 1 and S09: a distribution's rustc, whose sysroot is /usr,
// is identified by rustc, cargo, <sysroot>/lib/rustlib/ and the libraries
// of the toolchain that rustc loads, not by the rest of /usr. The sysroot
// here is a directory laid out as /usr.
TEST_F(RustIdentityTest, RUST001_S09_ADistributionsRustcIsIdentifiedWithoutAllOfUsr) {
    EXPECT_TRUE(IsDistroSysroot("/usr"));
    EXPECT_TRUE(IsDistroSysroot("/usr/"));
    EXPECT_FALSE(IsDistroSysroot(sysroot));
    write(sysroot + "/lib/librustc_driver-1a2b.so", "driver\n");
    write(sysroot + "/lib/libstd-3c4d.so", "std so\n");
    write(sysroot + "/lib/libc.so.6", "libc\n");
    write(sysroot + "/share/doc/rustc/README", "readme\n");
    WorkspaceIndex index(base + "/ws", base + "/index");
    const std::vector<std::string> loaded = {sysroot + "/lib/librustc_driver-1a2b.so", sysroot + "/lib/libstd-3c4d.so", sysroot + "/lib/libc.so.6",
                                             "/lib64/ld-linux-x86-64.so.2"};
    const std::vector<std::string> libs = RustToolchainLibraries(loaded);
    EXPECT_EQ(libs, (std::vector<std::string>{sysroot + "/lib/librustc_driver-1a2b.so", sysroot + "/lib/libstd-3c4d.so"}));
    auto id = [&] {
        std::vector<std::string> dirs;
        auto d = RustDistroIdentity("1.99.1", "x86_64-unknown-linux-gnu", sysroot, sysroot + "/bin/rustc", sysroot + "/bin/cargo", libs, index, &dirs);
        EXPECT_EQ(d.index(), 0u) << (d.index() ? std::get<1>(d) : "");
        EXPECT_EQ(dirs, std::vector<std::string>{sysroot + "/lib/rustlib"});
        return d.index() ? Digest{} : std::get<Digest>(d);
    };
    const Digest a = id();
    // A file of /usr/share that rustc doesn't load, and a library of the
    // system, don't count.
    write(sysroot + "/share/doc/rustc/README", "readme changed\n");
    write(sysroot + "/lib/libc.so.6", "libc changed\n");
    EXPECT_EQ(id(), a);
    // rustc, cargo, lib/rustlib/ and the toolchain's libraries do.
    write(sysroot + "/lib/rustlib/x86_64-unknown-linux-gnu/lib/libstd.rlib", "std changed\n");
    const Digest b = id();
    EXPECT_NE(b, a);
    write(sysroot + "/lib/librustc_driver-1a2b.so", "driver changed\n");
    const Digest c = id();
    EXPECT_NE(c, b);
    write(sysroot + "/lib/libstd-3c4d.so", "std so changed\n");
    const Digest d = id();
    EXPECT_NE(d, c);
    write(sysroot + "/bin/rustc", "rustc changed\n");
    const Digest e = id();
    EXPECT_NE(e, d);
    write(sysroot + "/bin/cargo", "cargo changed\n");
    EXPECT_NE(id(), e);
    // Not the identity of the whole sysroot.
    EXPECT_NE(id(), identity(index));
}

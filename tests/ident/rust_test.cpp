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

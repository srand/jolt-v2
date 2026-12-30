// Unit tests of rust toolchain identities (RUST-001 rule 1, IDENT-001).
#include "ident/rust.hpp"
#include "files/paths.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/time.hpp>

#include <string>

using namespace jolt::ident;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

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

// A little-endian ELF64 shared object with one PT_LOAD segment that maps
// the whole file at address 0 and a PT_DYNAMIC segment whose DT_NEEDED
// entries name needed, then tail, so that files that need the same
// libraries differ.
std::string elfNeeding(const std::vector<std::string>& needed, const std::string& tail) {
    auto put = [](std::string& b, std::size_t at, std::uint64_t v, int n) {
        for (int k = 0; k < n; ++k) b[at + k] = static_cast<char>(v >> (8 * k) & 0xff);
    };
    std::string strtab(1, '\0');
    std::vector<std::uint64_t> names;
    for (const auto& n : needed) {
        names.push_back(strtab.size());
        strtab += n + '\0';
    }
    const std::size_t dynOff = 64 + 2 * 56, dynSize = (names.size() + 3) * 16, strOff = dynOff + dynSize;
    std::string b(strOff + strtab.size(), '\0');
    b.replace(0, 4, "\x7f" "ELF");
    b[4] = 2;  // ELFCLASS64
    b[5] = 1;  // little-endian
    b[6] = 1;
    put(b, 0x10, 3, 2);   // ET_DYN
    put(b, 0x12, 62, 2);  // x86-64
    put(b, 0x14, 1, 4);
    put(b, 0x20, 64, 8);  // e_phoff
    put(b, 0x34, 64, 2);
    put(b, 0x36, 56, 2);  // e_phentsize
    put(b, 0x38, 2, 2);   // e_phnum
    put(b, 64, 1, 4);     // PT_LOAD
    put(b, 64 + 32, b.size(), 8);
    put(b, 64 + 40, b.size(), 8);
    put(b, 120, 2, 4);  // PT_DYNAMIC
    put(b, 120 + 8, dynOff, 8);
    put(b, 120 + 16, dynOff, 8);
    put(b, 120 + 32, dynSize, 8);
    put(b, 120 + 40, dynSize, 8);
    std::size_t at = dynOff;
    for (auto n : names) {
        put(b, at, 1, 8);  // DT_NEEDED
        put(b, at + 8, n, 8);
        at += 16;
    }
    put(b, at, 5, 8);  // DT_STRTAB
    put(b, at + 8, strOff, 8);
    put(b, at + 16, 10, 8);  // DT_STRSZ
    put(b, at + 24, strtab.size(), 8);
    b.replace(strOff, strtab.size(), strtab);
    return b + tail;
}

}  // namespace

// RUST-001 rule 1: the libraries an ELF file needs are its DT_NEEDED
// entries, in order; a file that isn't ELF needs none.
TEST_F(RustIdentityTest, RUST001_TheLibrariesAFileNeedsAreItsDtNeededEntries) {
    write(base + "/elf", elfNeeding({"libLLVM.so.19.1", "libc.so.6"}, "x"));
    EXPECT_EQ(NeededLibraries(base + "/elf"), (std::vector<std::string>{"libLLVM.so.19.1", "libc.so.6"}));
    write(base + "/none", elfNeeding({}, "x"));
    EXPECT_TRUE(NeededLibraries(base + "/none").empty());
    EXPECT_TRUE(NeededLibraries(sysroot + "/bin/cargo").empty());
    EXPECT_TRUE(NeededLibraries(base + "/missing").empty());
}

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
    const std::vector<std::string> libs = RustToolchainLibraries(sysroot + "/bin/rustc", loaded);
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

// RUST-001 rule 1 and S11: a distribution's rustc is also identified by the
// shared libraries that rustc and librustc_driver name as needed
// (DT_NEEDED), at the paths the loader resolved them to, such as Debian's
// separately packaged libLLVM; not by what those libraries need in turn.
TEST_F(RustIdentityTest, RUST001_S11_ADistributionsRustcIsIdentifiedWithTheLibrariesItNeeds) {
    const std::string rustc = sysroot + "/bin/rustc", driver = sysroot + "/lib/librustc_driver-1a2b.so";
    const std::string system = base + "/lib/x86_64-linux-gnu";
    write(rustc, elfNeeding({"librustc_driver-1a2b.so", "libc.so.6"}, "rustc"));
    write(driver, elfNeeding({"libLLVM.so.19.1", "libc.so.6"}, "driver"));
    write(system + "/libLLVM.so.19.1", elfNeeding({"libffi.so.8"}, "llvm"));
    write(system + "/libffi.so.8", "ffi\n");
    write(system + "/libc.so.6", "libc\n");
    write(system + "/libunrelated.so.1", "unrelated\n");
    // As the loader lists them (SharedLibraries): with what libLLVM needs.
    const std::vector<std::string> loaded = {driver, system + "/libLLVM.so.19.1", system + "/libffi.so.8", system + "/libc.so.6",
                                             "/lib64/ld-linux-x86-64.so.2"};
    EXPECT_EQ(RustToolchainLibraries(rustc, loaded), (std::vector<std::string>{driver, system + "/libc.so.6", system + "/libLLVM.so.19.1"}));
    WorkspaceIndex index(base + "/ws", base + "/index");
    auto id = [&] {
        auto d = RustDistroIdentity("1.99.1", "x86_64-unknown-linux-gnu", sysroot, rustc, sysroot + "/bin/cargo", RustToolchainLibraries(rustc, loaded),
                                    index);
        EXPECT_EQ(d.index(), 0u) << (d.index() ? std::get<1>(d) : "");
        return d.index() ? Digest{} : std::get<Digest>(d);
    };
    const Digest a = id();
    // What libLLVM needs, and a library nothing of it needs, don't count.
    write(system + "/libffi.so.8", "ffi changed\n");
    write(system + "/libunrelated.so.1", "unrelated changed\n");
    EXPECT_EQ(id(), a);
    // libLLVM, which librustc_driver needs, does.
    write(system + "/libLLVM.so.19.1", elfNeeding({"libffi.so.8"}, "llvm changed"));
    const Digest b = id();
    EXPECT_NE(b, a);
    // So does libc, which rustc and librustc_driver need.
    write(system + "/libc.so.6", "libc changed\n");
    EXPECT_NE(id(), b);
}

// RUST-001 rule 1 and S14: rustdoc, beside rustc, counts in a
// distribution's toolchain identity, and its absence too.
TEST_F(RustIdentityTest, RUST001_S14_ADistributionsRustdocCountsInItsIdentity) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    auto id = [&](const std::string& rustdoc) {
        auto d = RustDistroIdentity("1.99.1", "x86_64-unknown-linux-gnu", sysroot, sysroot + "/bin/rustc", sysroot + "/bin/cargo", {}, index, nullptr,
                                    rustdoc);
        EXPECT_EQ(d.index(), 0u) << (d.index() ? std::get<1>(d) : "");
        return d.index() ? Digest{} : std::get<Digest>(d);
    };
    const Digest none = id("");
    write(sysroot + "/bin/rustdoc", "rustdoc\n");
    const Digest a = id(sysroot + "/bin/rustdoc");
    EXPECT_NE(a, none);
    write(sysroot + "/bin/rustdoc", "rustdoc changed\n");
    EXPECT_NE(id(sysroot + "/bin/rustdoc"), a);
}

// RUST-001 rule 1: a rustdoc outside the sysroot counts by its contents;
// one inside it counts with the sysroot's files.
TEST_F(RustIdentityTest, RUST001_ARustdocOutsideTheSysrootCountsInTheIdentity) {
    WorkspaceIndex index(base + "/ws", base + "/index");
    auto id = [&](const std::string& rustdoc) {
        auto d = RustIdentity("1.99.1", "x86_64-unknown-linux-gnu", sysroot, sysroot + "/bin/cargo", index, nullptr, rustdoc);
        EXPECT_EQ(d.index(), 0u) << (d.index() ? std::get<1>(d) : "");
        return d.index() ? Digest{} : std::get<Digest>(d);
    };
    const Digest plain = identity(index);
    write(sysroot + "/bin/rustdoc", "rustdoc\n");
    const Digest inside = id(sysroot + "/bin/rustdoc");
    EXPECT_EQ(inside, identity(index));  // the sysroot's files, rustdoc among them
    EXPECT_NE(inside, plain);
    write(base + "/other/rustdoc", "rustdoc\n");
    const Digest outside = id(base + "/other/rustdoc");
    EXPECT_NE(outside, inside);
    write(base + "/other/rustdoc", "rustdoc changed\n");
    EXPECT_NE(id(base + "/other/rustdoc"), outside);
}

// RUST-001 rule 8: a C/C++ toolchain's target matches rustc's host triple
// when their architectures, operating systems and environments are equal,
// whatever their vendors.
TEST(RustTriples, RUST001_TriplesMatchWhateverTheirVendors) {
    EXPECT_TRUE(TriplesMatch("x86_64-linux-gnu", "x86_64-unknown-linux-gnu"));
    EXPECT_TRUE(TriplesMatch("x86_64-unknown-linux-gnu", "x86_64-unknown-linux-gnu"));
    EXPECT_TRUE(TriplesMatch("x86_64-pc-linux-gnu", "x86_64-unknown-linux-gnu"));
    EXPECT_TRUE(TriplesMatch("x86_64-redhat-linux", "x86_64-unknown-linux-gnu"));
    EXPECT_TRUE(TriplesMatch("x86_64-alpine-linux-musl", "x86_64-unknown-linux-musl"));
    EXPECT_TRUE(TriplesMatch("aarch64-linux-gnu", "aarch64-unknown-linux-gnu"));
    EXPECT_TRUE(TriplesMatch("arm64-apple-darwin24.1.0", "aarch64-apple-darwin"));
    EXPECT_TRUE(TriplesMatch("x86_64-apple-darwin23.6.0", "x86_64-apple-darwin"));
    EXPECT_TRUE(TriplesMatch("x86_64-w64-mingw32", "x86_64-pc-windows-gnu"));
    EXPECT_TRUE(TriplesMatch("x86_64-pc-windows-msvc", "x86_64-pc-windows-msvc"));
    EXPECT_TRUE(TriplesMatch("arm-linux-gnueabihf", "arm-unknown-linux-gnueabihf"));
    EXPECT_FALSE(TriplesMatch("x86_64-unknown-linux-musl", "x86_64-unknown-linux-gnu"));
    EXPECT_FALSE(TriplesMatch("aarch64-linux-gnu", "x86_64-unknown-linux-gnu"));
    EXPECT_FALSE(TriplesMatch("x86_64-w64-mingw32", "x86_64-pc-windows-msvc"));
    EXPECT_FALSE(TriplesMatch("x86_64-apple-darwin", "x86_64-unknown-linux-gnu"));
    EXPECT_FALSE(TriplesMatch("", "x86_64-unknown-linux-gnu"));
    EXPECT_FALSE(TriplesMatch("x86_64-unknown-linux-gnu", ""));
}

// ---- IDENT-003: what rustc reports is kept between runs (S08), with the
// fake rust toolchain of the test program.

TEST(IDENT003, S08_ARustToolchainsDiscoveryIsKeptUntilProbed) {
    auto [home, ok] = os::LookupEnv("HOME");
    const std::string base = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests", "rustkept-" + std::to_string(os::Getpid())).str();
    (void)os::RemoveAll(base);
    ASSERT_FALSE(os::MkdirAll(base + "/ws", 0777));
    const std::string bin = jolt::testing::FakeRustToolchain(base + "/rust", {"x86_64-unknown-linux-gnu"});
    const std::string rustc = bin + "/rustc", cargo = bin + "/cargo", cache = base + "/cache";
    WorkspaceIndex index(base + "/ws", base + "/index");
    const std::uint64_t before = ToolchainDiscoveries();
    bool ran = false;
    auto first = DiscoverRust(rustc, cargo, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(first.index(), 0u) << std::get<1>(first);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 1);
    // Again, unchanged: rustc isn't run, and the toolchain is the same,
    // identity included (rule 7).
    ran = false;
    auto again = DiscoverRust(rustc, cargo, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(again.index(), 0u) << std::get<1>(again);
    EXPECT_FALSE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 1) << "rustc ran again";
    const auto& a = std::get<RustToolchain>(first);
    const auto& b = std::get<RustToolchain>(again);
    EXPECT_EQ(b.version, a.version);
    EXPECT_EQ(b.host, a.host);
    EXPECT_EQ(b.sysroot, a.sysroot);
    EXPECT_EQ(b.rustc, a.rustc);
    EXPECT_EQ(b.cargo, a.cargo);
    EXPECT_EQ(b.identity, a.identity);
    // --probe-toolchains runs it again, and keeps what it found (rule 6).
    ran = false;
    (void)DiscoverRust(rustc, cargo, index, cache, {}, {}, /*probe=*/true, &ran);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 2);
    (void)DiscoverRust(rustc, cargo, index, cache);
    EXPECT_EQ(ToolchainDiscoveries(), before + 2);
    // cargo replaced by another file (rule 4): discovered again.
    ASSERT_FALSE(os::Remove(cargo));
    ASSERT_FALSE(os::WriteFile(cargo, "#!/bin/sh\n", 0755));
    (void)DiscoverRust(rustc, cargo, index, cache);
    EXPECT_EQ(ToolchainDiscoveries(), before + 3);
    (void)DiscoverRust(rustc, cargo, index, cache);
    EXPECT_EQ(ToolchainDiscoveries(), before + 3);
    // Another value of a variable rustup reads is another key (rule 2).
    (void)DiscoverRust(rustc, cargo, index, cache, {{"RUSTUP_TOOLCHAIN", "nightly"}});
    EXPECT_EQ(ToolchainDiscoveries(), before + 4);
    // Without a cache directory, nothing is kept.
    (void)DiscoverRust(rustc, cargo, index, "");
    EXPECT_EQ(ToolchainDiscoveries(), before + 5);
    (void)os::RemoveAll(base);
}

// IDENT-003 rule 8: rustc and cargo on PATH as links to rustup's proxy,
// played by a script called rustup that runs the rustc or cargo of the
// toolchain its settings file selects, as rustup default sets it.
TEST(IDENT003, S09_ARustupProxysToolchainIsDiscoveredOnEveryBuild) {
    auto [home, ok] = os::LookupEnv("HOME");
    const std::string base = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests", "rustup-" + std::to_string(os::Getpid())).str();
    (void)os::RemoveAll(base);
    ASSERT_FALSE(os::MkdirAll(base + "/ws", 0777));
    ASSERT_FALSE(os::MkdirAll(base + "/cargo/bin", 0777));
    const std::string stable = base + "/toolchains/stable", nightly = base + "/toolchains/nightly";
    (void)jolt::testing::FakeRustToolchain(stable, {"x86_64-unknown-linux-gnu"});
    (void)jolt::testing::FakeRustToolchain(nightly, {"x86_64-unknown-linux-gnu", "wasm32-unknown-unknown"});
    const std::string settings = base + "/settings";
    auto select = [&](const std::string& toolchain) { ASSERT_FALSE(os::WriteFile(settings, toolchain + "\n", 0666)); };
    select(stable);
    const std::string rustup = base + "/cargo/bin/rustup";
    // sh as found on PATH: jolt.verify's sandbox has no /bin/sh.
    const auto sh = jolt::testing::OnPath("sh");
    if (!sh) GTEST_SKIP() << "no sh on PATH";
    ASSERT_FALSE(os::WriteFile(rustup, "#!" + *sh + "\nread -r toolchain < " + settings + "\nexec \"$toolchain/bin/${0##*/}\" \"$@\"\n", 0755));
    const std::string rustc = base + "/cargo/bin/rustc", cargo = base + "/cargo/bin/cargo";
    ASSERT_TRUE(jolt::testing::Symlink("rustup", rustc));
    ASSERT_TRUE(jolt::testing::Symlink("rustup", cargo));
    EXPECT_TRUE(IsRustupProxy(rustc));
    EXPECT_FALSE(IsRustupProxy(stable + "/bin/rustc"));
    // Homebrew's: a script of its own for each, beside rustup.
    const std::string brew = base + "/brew/bin";
    ASSERT_FALSE(os::MkdirAll(brew, 0777));
    for (const char* n : {"rustc", "rustup"}) ASSERT_FALSE(os::WriteFile(brew + "/" + n, "#!" + *sh + "\nexec " + base + "/cargo/bin/" + n + " \"$@\"\n", 0755));
    EXPECT_TRUE(IsRustupProxy(brew + "/rustc"));
    const std::string cache = base + "/cache";
    WorkspaceIndex index(base + "/ws", base + "/index");
    const std::uint64_t before = ToolchainDiscoveries();
    bool ran = false;
    auto first = DiscoverRust(rustc, cargo, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(first.index(), 0u) << std::get<1>(first);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 1);
    const auto a = std::get<RustToolchain>(first);
    EXPECT_EQ(a.sysroot, jolt::testing::Canonical(stable));
    // rustup default nightly: the next discovery runs rustc again and finds
    // the toolchain it selects.
    select(nightly);
    ran = false;
    auto second = DiscoverRust(rustc, cargo, index, cache, {}, {}, false, &ran);
    ASSERT_EQ(second.index(), 0u) << std::get<1>(second);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 2);
    const auto b = std::get<RustToolchain>(second);
    EXPECT_EQ(b.sysroot, jolt::testing::Canonical(nightly));
    EXPECT_EQ(b.rustc, jolt::testing::Canonical(nightly + "/bin/rustc"));
    EXPECT_NE(b.identity, a.identity);
    // Unchanged, it still runs every time, and nothing is kept for it.
    ran = false;
    (void)DiscoverRust(rustc, cargo, index, cache, {}, {}, false, &ran);
    EXPECT_TRUE(ran);
    EXPECT_EQ(ToolchainDiscoveries(), before + 3);
    EXPECT_TRUE(os::Stat(cache + "/toolchain-specs").second) << "a rustup proxy's discovery was kept";
    (void)os::RemoveAll(base);
}

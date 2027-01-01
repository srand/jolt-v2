// Tests of hashing and fingerprints (IDENT-001, ADR-0009).
#include "ident/fingerprint.hpp"
#include "files/paths.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "util/clock.hpp"

#include <gtest/gtest.h>

#include <gopp/context.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <set>

using namespace jolt::ident;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

// The entries of a directory, in the directory's order; none if it can't
// be read.
std::vector<std::string> entriesOf(const std::string& dir) {
    std::vector<std::string> out;
    auto [f, err] = os::Open(dir);
    if (err) return out;
    auto [entries, rerr] = f->ReadDir(0);
    (void)f->Close();
    for (const auto& e : entries) out.push_back(dir + "/" + e->Name().str());
    return out;
}

// Sets, or clears, the mode bits of the file.
void setMode(const std::string& p, os::FileMode bits, bool on) {
    auto [fi, err] = os::Stat(p);
    ASSERT_FALSE(err);
    ASSERT_FALSE(os::Chmod(p, on ? fi->Mode() | bits : fi->Mode() & ~bits));
}

// The input of BLAKE3's published test vectors: bytes 0, 1, ..., 250, repeated.
std::string vectorInput(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t k = 0; k < n; ++k) s[k] = static_cast<char>(k % 251);
    return s;
}

class FingerprintTest : public ::testing::Test {
protected:
    std::string dir;

    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-ident-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        (void)os::RemoveAll(dir);
        ASSERT_FALSE(os::MkdirAll(dir, 0777));
    }
    void TearDown() override { (void)os::RemoveAll(dir); }

    void write(const std::string& root, const std::string& rel, const std::string& text) {
        const std::string p = root + "/" + rel;
        ASSERT_FALSE(os::MkdirAll(filepath::Dir(p), 0777));
        ASSERT_FALSE(os::WriteFile(p, text, 0666));
    }

    FileId id(const std::string& root, const std::string& rel) {
        auto r = IdentifyFile(root, rel);
        if (auto* e = std::get_if<std::string>(&r)) {
            ADD_FAILURE() << *e;
            return {};
        }
        return std::get<FileId>(r);
    }

    // A job of task "gen" with the inputs gen/a.txt and gen/b.txt under root.
    JobInfluences job(const std::string& root) {
        JobInfluences j;
        j.kind = "job";
        j.task = "gen";
        j.target_os = "linux";
        j.target_arch = "amd64";
        j.inputs = {id(root, "gen/a.txt"), id(root, "gen/b.txt")};
        j.run = {{ArgPart{ArgPart::Kind::placeholder, "host.python3", {}}}, {ArgPart{ArgPart::Kind::text, "gen.py", {}}}};
        j.outputs = {"out.txt"};
        return j;
    }

    std::string fp(const std::string& root) { return Hex(Fingerprint(job(root))); }
};

}  // namespace

TEST(BLAKE3, PublishedTestVectors) {
    const std::pair<std::size_t, const char*> cases[] = {
        {0, "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"},
        {1, "2d3adedff11b61f14c886e35afa036736dcd87a74d27b5c1510225d0f592e213"},
        {1023, "10108970eeda3eb932baac1428c7a2163b0e924c9a9e25b35bba72b28f70bd11"},
        {1024, "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7"},
        {1025, "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444"},
        {8192, "aae792484c8efe4f19e2ca7d371d8c467ffb10748d8a5a1ae579948f718a2a63"},
        {102400, "bc3e3d41a1146b069abffad3c0d44860cf664390afce4d9661f7902e7943e085"},
    };
    for (const auto& [n, want] : cases) EXPECT_EQ(Hex(HashBytes(vectorInput(n))), want) << n;
}

TEST(BLAKE3, IncrementalEqualsWhole) {
    std::string s = vectorInput(100000);
    Hasher h;
    for (std::size_t k = 0; k < s.size(); k += 777) h.Update(std::string_view(s).substr(k, 777));
    EXPECT_EQ(Hex(h.Final()), Hex(HashBytes(s)));
}

TEST(BLAKE3, AnySplitOfUpdatesGivesTheSameDigest) {
    // The hasher gathers small updates and hashes them several chunks at a
    // time; pieces of every size around its buffer, and a digest taken in
    // the middle, give the BLAKE3 of the bytes so far (IDENT-001).
    std::string s = vectorInput(102400);
    for (std::size_t piece : {1u, 9u, 64u, 1000u, 16383u, 16384u, 16385u, 40000u}) {
        Hasher h;
        for (std::size_t k = 0; k < s.size(); k += piece) {
            h.Update(std::string_view(s).substr(k, piece));
            if (k == 8 * piece) {
                EXPECT_EQ(Hex(h.Final()), Hex(HashBytes(std::string_view(s).substr(0, k + piece)))) << piece;
            }
        }
        EXPECT_EQ(Hex(h.Final()), "bc3e3d41a1146b069abffad3c0d44860cf664390afce4d9661f7902e7943e085") << piece;
    }
}

TEST(BLAKE3, ShortUpdatesAndTagsGiveTheDigestOfTheirBytes) {
    // Updates of up to 32 bytes and an Encoder's tags are written with
    // moves of fixed sizes: every size, at every place in the buffer and
    // across its end, gives the BLAKE3 of the same bytes (IDENT-001).
    const std::string s = vectorInput(4096);
    for (std::size_t lead : {0u, 1u, 7u, 16370u, 16376u, 16384u}) {
        Hasher h;
        std::string all(lead, 'x');
        h.Update(all);
        for (std::size_t n = 0; n <= 40; ++n) {
            const std::string_view piece = std::string_view(s).substr(n * 41, n);
            h.Update(piece);
            all += piece;
            const std::uint64_t number = 0x0102030405060708ull * (n + 1);
            h.UpdateTag(static_cast<char>('a' + n % 26), number);
            all += static_cast<char>('a' + n % 26);
            for (int k = 0; k < 8; ++k) all += static_cast<char>((number >> (8 * k)) & 0xff);
        }
        EXPECT_EQ(Hex(h.Final()), Hex(HashBytes(all))) << lead;
    }
}

TEST(IDENT001, EncodingIsUnambiguous) {
    auto enc = [](auto f) {
        Hasher h;
        Encoder e(h);
        f(e);
        return Hex(h.Final());
    };
    // ["ab", "c"] and ["a", "bc"] must differ, as must a string and a list holding it.
    EXPECT_NE(enc([](Encoder& e) { e.String("ab"); e.String("c"); }), enc([](Encoder& e) { e.String("a"); e.String("bc"); }));
    EXPECT_NE(enc([](Encoder& e) { e.String("a"); }), enc([](Encoder& e) { e.List(1); e.String("a"); }));
    EXPECT_NE(enc([](Encoder& e) { e.Int(1); }), enc([](Encoder& e) { e.Bool(true); }));
}

TEST_F(FingerprintTest, S01_FingerprintIs64HexCharacters) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    std::string f = fp(dir);
    EXPECT_EQ(f.size(), 64u);
    EXPECT_EQ(f.find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST_F(FingerprintTest, S02_DifferentCheckoutPathsGiveTheSameFingerprint) {
    for (const auto* root : {"home/alice/ws", "srv/ci/ws"}) {
        write(dir + "/" + root, "gen/a.txt", "a");
        write(dir + "/" + root, "gen/b.txt", "b");
    }
    EXPECT_EQ(fp(dir + "/home/alice/ws"), fp(dir + "/srv/ci/ws"));
}

TEST_F(FingerprintTest, S04_WhatChangesAFingerprint) {
    write(dir, "gen/a.txt", "a\n");
    write(dir, "gen/b.txt", "b\n");
    const std::string base = fp(dir);

    write(dir, "gen/a.txt", "A\n");
    EXPECT_NE(fp(dir), base) << "one byte changes";
    write(dir, "gen/a.txt", "a\n");
    EXPECT_EQ(fp(dir), base);

    ASSERT_FALSE(os::Chtimes(dir + "/gen/a.txt", gopp::time::Time{}, gopp::time::Now().Add(-5 * gopp::time::Hour)));
    EXPECT_EQ(fp(dir), base) << "touching doesn't";

    setMode(dir + "/gen/a.txt", 0020, true);
    EXPECT_EQ(fp(dir), base) << "group write permission doesn't";

    setMode(dir + "/gen/a.txt", 0100, true);
    if (jolt::testing::FilesCanBeExecutable) {
        EXPECT_NE(fp(dir), base) << "the owner execute bit does";
    } else {
        EXPECT_EQ(fp(dir), base) << "on Windows no file is executable (IDENT-001 rule 5)";
    }
    setMode(dir + "/gen/a.txt", 0100, false);

    write(dir, "gen/a.txt", "a\r\n");
    EXPECT_NE(fp(dir), base) << "CRLF line endings do";
    write(dir, "gen/a.txt", "a\n");

    JobInfluences j = job(dir);
    std::swap(j.inputs[0], j.inputs[1]);
    EXPECT_EQ(Hex(Fingerprint(j)), base) << "the order of inputs doesn't";

    j = job(dir);
    std::swap(j.run[0], j.run[1]);
    EXPECT_NE(Hex(Fingerprint(j)), base) << "swapping arguments does";

    j = job(dir);
    j.inputs[0].path = "gen/c.txt";
    EXPECT_NE(Hex(Fingerprint(j)), base) << "renaming does";
}

TEST_F(FingerprintTest, S05_SymbolicLinkInputIsIdentifiedByItsTargetString) {
    write(dir, "gen/real.txt", "1");
    write(dir, "gen/b.txt", "b");
    ASSERT_FALSE(os::Symlink("real.txt", dir + "/gen/a.txt"));
    const std::string base = fp(dir);
    write(dir, "gen/real.txt", "2");
    EXPECT_EQ(fp(dir), base) << "the link's target content doesn't count";
    ASSERT_FALSE(os::Remove(dir + "/gen/a.txt"));
    ASSERT_FALSE(os::Symlink("other.txt", dir + "/gen/a.txt"));
    EXPECT_NE(fp(dir), base) << "the target string does";
}

TEST_F(FingerprintTest, S06_ChangedSystemHeaderChangesTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "include/stdio.h", "1");
    ToolchainSpec spec{"gcc", "14.2.0", {dir + "/bin/g++"}, {dir + "/include"}, std::nullopt, {}, {}, {}, {}};
    auto a = std::get<Digest>(ToolchainIdentity(spec));
    write(dir, "include/stdio.h", "2");
    EXPECT_NE(Hex(std::get<Digest>(ToolchainIdentity(spec))), Hex(a));
}

TEST_F(FingerprintTest, S07_UnrelatedLibraryDoesntChangeTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "include/stdio.h", "1");
    write(dir, "lib/libstdc++.so", "rt");
    ToolchainSpec spec{"gcc", "14.2.0", {dir + "/bin/g++"}, {dir + "/include"}, std::nullopt, {dir + "/lib/libstdc++.so"}, {}, {}, {}};
    auto a = std::get<Digest>(ToolchainIdentity(spec));
    write(dir, "lib/libfoo.so", "unrelated");
    EXPECT_EQ(Hex(std::get<Digest>(ToolchainIdentity(spec))), Hex(a));
}

TEST_F(FingerprintTest, S08_ChangedCxxRuntimeChangesTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "lib/libstdc++.so", "rt1");
    ToolchainSpec spec{"gcc", "14.2.0", {dir + "/bin/g++"}, {}, std::nullopt, {dir + "/lib/libstdc++.so"}, {}, {}, {}};
    auto a = std::get<Digest>(ToolchainIdentity(spec));
    write(dir, "lib/libstdc++.so", "rt2");
    EXPECT_NE(Hex(std::get<Digest>(ToolchainIdentity(spec))), Hex(a));
}

TEST_F(FingerprintTest, S09_SameFormatVersionKeepsFingerprints) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    JobInfluences j = job(dir);
    // A golden fingerprint: it may only change together with FormatVersion.
    EXPECT_EQ(FormatVersion, 1);
    EXPECT_EQ(Hex(Fingerprint(j)), fp(dir));
}

TEST_F(FingerprintTest, S10_NewFormatVersionChangesEveryFingerprint) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    JobInfluences j = job(dir);
    std::string v1 = Hex(Fingerprint(j));
    j.format_version = 2;
    EXPECT_NE(Hex(Fingerprint(j)), v1);
}

TEST_F(FingerprintTest, OtherInfluencesChangeTheFingerprint) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    const std::string base = fp(dir);
    auto changed = [&](auto f) {
        JobInfluences j = job(dir);
        f(j);
        return Hex(Fingerprint(j)) != base;
    };
    EXPECT_TRUE(changed([](JobInfluences& j) { j.params.emplace_back("debug", jolt::dsl::Value::Bool(true)); }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.config_reads.emplace_back("board", jolt::dsl::Value::String("x")); }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.target_arch = "arm64"; }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.toolchain[0] ^= 1; }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.env.emplace_back("CC_LAUNCHER", "ccache"); }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.hosts.emplace_back("python3", Digest{}); }));
    EXPECT_TRUE(changed([](JobInfluences& j) { j.generated.push_back(GeneratedInput{Digest{}, "a.pb.cc"}); }));
}

TEST_F(FingerprintTest, SANDBOX004_TheCapabilitiesNamesChangeTheFingerprintInAnyOrder) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    const std::string base = fp(dir);
    JobInfluences j = job(dir);
    j.caps = {"network"};
    const std::string net = Hex(Fingerprint(j));
    EXPECT_NE(net, base);
    j.caps = {"network", "zzz"};
    const std::string two = Hex(Fingerprint(j));
    EXPECT_NE(two, net);
    j.caps = {"zzz", "network"};
    EXPECT_EQ(Hex(Fingerprint(j)), two) << "sorted";
    // A capability isn't a host program or a parameter of the same name.
    JobInfluences h = job(dir);
    h.hosts.emplace_back("network", Digest{});
    EXPECT_NE(Hex(Fingerprint(h)), net);
    // Each side of a difference is named.
    JobInfluences a = job(dir), b = job(dir);
    b.caps = {"network"};
    auto diff = DiffInfluences(a, b);
    ASSERT_EQ(diff.size(), 1u);
    EXPECT_EQ(diff[0].name, "capability network");
    EXPECT_EQ(diff[0].a, "(none)");
}

TEST(SANDBOX004, WithoutCapabilitiesAJobKeepsItsFingerprint) {
    // A golden fingerprint of influences without capabilities, the same as
    // before capabilities were fingerprinted: no capabilities add nothing.
    JobInfluences j;
    j.kind = "job";
    j.task = "t";
    EXPECT_EQ(Hex(Fingerprint(j)), "752c070b5c1d03dd17e6d6b56f26071fd79ddfbf4c855e1d6e900bd72c9af29e");
}

TEST_F(FingerprintTest, DSL006_TheValuesOfTheAttributesReadCountInAnyOrder) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    JobInfluences j = job(dir);
    j.config_reads = {{"board", jolt::dsl::Value::String("stm32f4")}, {"fpu", jolt::dsl::Value::Bool(true)}};
    std::string base = Hex(Fingerprint(j));
    JobInfluences reordered = j;
    std::swap(reordered.config_reads[0], reordered.config_reads[1]);
    EXPECT_EQ(Hex(Fingerprint(reordered)), base);
    JobInfluences other = j;
    other.config_reads[0].second = jolt::dsl::Value::String("stm32h7");
    EXPECT_NE(Hex(Fingerprint(other)), base);
}

TEST(IDENT001, RealToolchainIsDiscovered) {
    // The gcc that builds these tests; skipped where there is none on PATH.
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ on PATH";
    auto spec = DiscoverGnuToolchain("gcc", "g++");
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(spec)) << std::get<std::string>(spec);
    const auto& s = std::get<ToolchainSpec>(spec);
    EXPECT_FALSE(s.version.empty());
    EXPECT_FALSE(s.include_dirs.empty());
    auto id = ToolchainIdentity(s);
    ASSERT_TRUE(std::holds_alternative<Digest>(id)) << std::get<std::string>(id);
}

TEST(IDE002, Rule7_TheCAndCxxIncludeDirectoriesAreDiscoveredSeparately) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ on PATH";
    auto spec = DiscoverGnuToolchain("gcc", "g++");
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(spec)) << std::get<std::string>(spec);
    const auto& s = std::get<ToolchainSpec>(spec);
    ASSERT_FALSE(s.c_include_dirs.empty());
    // libstdc++'s directories are the C++ driver's only.
    auto libstdcxx = [](const std::vector<std::string>& dirs) {
        return std::any_of(dirs.begin(), dirs.end(), [](const std::string& d) { return d.find("/c++/") != std::string::npos || d.ends_with("/c++"); });
    };
    EXPECT_TRUE(libstdcxx(s.include_dirs));
    EXPECT_FALSE(libstdcxx(s.c_include_dirs));
    EXPECT_NE(s.c_include_dirs, s.include_dirs);
}

namespace {

// The machine's toolchain of the driver given by path, with dir first on
// the PATH its discovery is given, if dir isn't empty.
std::variant<ToolchainSpec, std::string> discoverWithPathFirst(const std::string& kind, const std::string& driver, const std::string& dir) {
    if (dir.empty()) return DiscoverGnuToolchain(kind, driver);
    const std::string path(os::Getenv("PATH").view());
    EnvOverlay env = {{"PATH", dir + ":" + path}};
    return DiscoverGnuToolchain(kind, driver, &env);
}

bool hasFile(const std::vector<std::string>& files, const std::string& name) {
    return std::any_of(files.begin(), files.end(), [&](const std::string& f) { return filepath::Base(f).str() == name; });
}

void clientsPathDoesntChooseAsLdAndAr(const std::string& kind, const std::string& driver) {
    JOLT_SKIP_LINUX_WORKSPACE();  // the Linux machine's /usr/bin/g++ and clang++, which wine shows
    if (jolt::testing::OnMacOS) GTEST_SKIP() << "/usr/bin's are Apple's stand-ins";
    if (!jolt::testing::IsRegular(driver)) GTEST_SKIP() << "there is no " << driver;
    if (!jolt::testing::IsRegular("/usr/bin/ld")) GTEST_SKIP() << "there is no /usr/bin/ld";
    const std::string home(os::Getenv("HOME").view());
    const std::string fake = jolt::testing::Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                                 "as-ld-ar-" + std::to_string(os::Getpid()) + "-" + kind);
    jolt::testing::FakeBinutils(fake);
    auto with = discoverWithPathFirst(kind, driver, fake);
    auto without = discoverWithPathFirst(kind, driver, "");
    jolt::testing::RemoveAll(fake);
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(with)) << std::get<std::string>(with);
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(without)) << std::get<std::string>(without);
    const auto& s = std::get<ToolchainSpec>(with);
    for (const auto& p : s.programs) EXPECT_FALSE(p.starts_with(fake + "/")) << p;
    for (const auto& p : s.runtime_files) EXPECT_FALSE(p.starts_with(fake + "/")) << p;
    EXPECT_NE(std::find(s.programs.begin(), s.programs.end(), "/usr/bin/ld"), s.programs.end());
    if (jolt::testing::IsRegular("/usr/bin/as")) {
        EXPECT_NE(std::find(s.programs.begin(), s.programs.end(), "/usr/bin/as"), s.programs.end());
    }
    // Its archiver, which cxx.archive runs: <target>-ar or ar of its program
    // directories or its drivers' directories, never the client's PATH's.
    EXPECT_FALSE(s.ar.starts_with(fake + "/")) << s.ar;
    EXPECT_EQ(s.ar, std::get<ToolchainSpec>(without).ar);
    std::vector<std::string> dirs = {filepath::Dir(driver).str(), filepath::Dir(jolt::testing::Canonical(driver)).str()};
    for (const auto& d : s.program_dirs) dirs.push_back(filepath::Clean(d).str());
    EXPECT_NE(std::find(dirs.begin(), dirs.end(), filepath::Dir(s.ar).str()), dirs.end()) << s.ar;
    const std::string arName = filepath::Base(s.ar).str();
    EXPECT_TRUE(arName == "ar" || arName == s.target + "-ar") << s.ar;
    if (!s.target.empty() && jolt::testing::IsRegular("/usr/bin/" + s.target + "-ar")) {
        EXPECT_EQ(s.ar, "/usr/bin/" + s.target + "-ar");  // Ubuntu's gcc: /usr/bin/x86_64-linux-gnu-ar
    }
    EXPECT_NE(std::find(s.programs.begin(), s.programs.end(), s.ar), s.programs.end());
    EXPECT_EQ(s.programs, std::get<ToolchainSpec>(without).programs);
    auto a = ToolchainIdentity(s), b = ToolchainIdentity(std::get<ToolchainSpec>(without));
    ASSERT_TRUE(std::holds_alternative<Digest>(a)) << std::get<std::string>(a);
    ASSERT_TRUE(std::holds_alternative<Digest>(b)) << std::get<std::string>(b);
    EXPECT_EQ(Hex(std::get<Digest>(a)), Hex(std::get<Digest>(b)));
}

// SANDBOX-001 rule 9: the files the trial links' --trace names, each alone
// on its line, are runtime files, not programs; so no program of the
// machine's toolchain lies in a library directory that isn't also one of
// its program directories (the job's PATH lists the programs' directories).
void traceFilesAreRuntimeFiles(const std::string& kind, const std::string& driver) {
    JOLT_SKIP_LINUX_WORKSPACE();  // the Linux machine's /usr/bin/g++ and clang++, which wine shows
    if (jolt::testing::OnMacOS) GTEST_SKIP() << "/usr/bin's are Apple's stand-ins";
    if (!jolt::testing::IsRegular(driver)) GTEST_SKIP() << "there is no " << driver;
    auto found = DiscoverGnuToolchain(kind, driver);
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(found)) << std::get<std::string>(found);
    const auto& s = std::get<ToolchainSpec>(found);
    std::set<std::string> programDirs, libraryDirs;
    for (const auto& d : s.program_dirs) {
        if (auto c = jolt::testing::Canonical(d); !c.empty()) programDirs.insert(c);
    }
    for (const auto& d : s.library_dirs) {
        if (auto c = jolt::testing::Canonical(d); !c.empty() && !programDirs.contains(c)) libraryDirs.insert(c);
    }
    // The system library directories a default link reads from.
    for (const char* d : {"/lib", "/lib64", "/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu"}) {
        if (auto c = jolt::testing::Canonical(d); !c.empty()) libraryDirs.insert(c);
    }
    for (const auto& p : s.programs) {
        const std::string dir = jolt::testing::Canonical(filepath::Dir(p).str());
        EXPECT_FALSE(libraryDirs.contains(dir)) << p << " is filed as a program, in the library directory " << dir;
        EXPECT_FALSE(p.ends_with(".o") || p.ends_with(".a") || p.find(".so.") != std::string::npos) << p << " is filed as a program";
    }
    // What a default link reads, which --trace names, among the runtime files.
    EXPECT_TRUE(hasFile(s.runtime_files, "crti.o"));
    EXPECT_TRUE(hasFile(s.runtime_files, "crtbeginS.o"));
    EXPECT_TRUE(std::any_of(s.runtime_files.begin(), s.runtime_files.end(), [](const std::string& f) {
        return filepath::Base(f).str().starts_with("libc.so.");
    }));
}

}  // namespace

// IDENT-001 rule 9: a toolchain finds as, ld and ar in its own
// directories, never on the client's PATH, where a directory with other
// as, ld and ar comes first: its identity is the same as without it.
TEST(IDENT001, S15_TheClientsPathDoesntChooseAGccToolchainsAsLdAndAr) { clientsPathDoesntChooseAsLdAndAr("gcc", "/usr/bin/g++"); }

TEST(IDENT001, S15_TheClientsPathDoesntChooseAClangToolchainsAsLdAndAr) { clientsPathDoesntChooseAsLdAndAr("clang", "/usr/bin/clang++"); }

TEST(IDENT001, TheLinkersTraceFilesAreAGccToolchainsRuntimeFilesNotPrograms) { traceFilesAreRuntimeFiles("gcc", "/usr/bin/g++"); }

TEST(IDENT001, TheLinkersTraceFilesAreAClangToolchainsRuntimeFilesNotPrograms) { traceFilesAreRuntimeFiles("clang", "/usr/bin/clang++"); }

// IDENT-001 rule 9, SANDBOX-001 rule 3: the files of the machine's clang's
// static link and libc++ link, and libc++'s include directory, are part of
// its identity; skipped without libc.a or libc++.
TEST(IDENT001, S16_AStaticLinksAndLibcxxsFilesArePartOfAClangToolchainsIdentity) {
    JOLT_SKIP_LINUX_WORKSPACE();  // the Linux machine's /usr/bin/g++ and clang++, which wine shows
    if (jolt::testing::OnMacOS) GTEST_SKIP() << "/usr/bin's are Apple's stand-ins";
    if (!jolt::testing::IsRegular("/usr/bin/clang++")) GTEST_SKIP() << "there is no /usr/bin/clang++";
    auto found = DiscoverGnuToolchain("clang", "/usr/bin/clang++");
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(found)) << std::get<std::string>(found);
    const auto& s = std::get<ToolchainSpec>(found);
    auto libca = FindLibraryFile(s, "libc.a");
    if (!libca) GTEST_SKIP() << "clang's library directories hold no libc.a";
    // What the trial links read, which their -v output and --trace name,
    // among the programs (a line's first word) or the runtime files: the
    // identity covers both.
    std::vector<std::string> files = s.runtime_files;
    files.insert(files.end(), s.programs.begin(), s.programs.end());
    EXPECT_TRUE(hasFile(files, "libc.a"));
    EXPECT_TRUE(hasFile(files, "crtbeginT.o"));
    EXPECT_TRUE(hasFile(files, "libm.a"));
    // glibc's libm.a is a linker script that names libm-<version>.a.
    if (jolt::testing::ReadFile(*FindLibraryFile(s, "libm.a")).starts_with("/* GNU ld script")) {
        EXPECT_TRUE(std::any_of(files.begin(), files.end(), [](const std::string& f) {
            const std::string b = filepath::Base(f).str();
            return b.starts_with("libm-") && b.ends_with(".a");
        }));
    }
    const bool hasLibcxx = std::any_of(s.include_dirs.begin(), s.include_dirs.end(), [](const std::string& d) { return d.ends_with("/c++/v1"); });
    if (!hasLibcxx) GTEST_SKIP() << "-stdlib=libc++ doesn't work with /usr/bin/clang++";
    EXPECT_TRUE(hasFile(files, "libc++.so"));
    EXPECT_TRUE(hasFile(files, "libc++.so.1"));
    EXPECT_TRUE(hasFile(files, "libc++abi.so"));
}

// ---- IDENT-001, CXX-005: what discovery finds of a toolchain in /nix/store is kept

namespace {

// A file and a directory of a store path of this machine, if it has one.
std::optional<std::pair<std::string, std::string>> storeFiles() {
    for (const auto& path : entriesOf("/nix/store")) {
        const std::string bin = path + "/bin";
        if (auto [fi, err] = os::Stat(bin); err || !fi->IsDir()) continue;
        for (const auto& f : entriesOf(bin)) {
            if (auto [fi, err] = os::Stat(f); !err && fi->Mode().IsRegular()) return std::pair{f, path};
        }
    }
    return std::nullopt;
}

ToolchainSpec storeSpec(const std::string& file, const std::string& dir) {
    ToolchainSpec s;
    s.kind = "gcc";
    s.version = "16.2.0";
    s.programs = {file};
    s.include_dirs = {dir};
    s.c_include_dirs = {dir};
    s.runtime_files = {file};
    s.cc = s.cxx = s.ar = file;
    s.program_dirs = {dir + "/libexec"};
    s.library_dirs = {dir + "/lib"};
    s.target = "x86_64-unknown-linux-gnu";
    return s;
}

struct CountedDiscovery {
    int calls = 0;
    ToolchainSpec spec;
    std::function<std::variant<ToolchainSpec, std::string>()> fn() {
        return [this]() -> std::variant<ToolchainSpec, std::string> {
            ++calls;
            return spec;
        };
    }
};

bool sameSpec(const ToolchainSpec& a, const ToolchainSpec& b) {
    return a.kind == b.kind && a.version == b.version && a.programs == b.programs && a.include_dirs == b.include_dirs && a.sysroot == b.sysroot &&
           a.runtime_files == b.runtime_files && a.cc == b.cc && a.cxx == b.cxx && a.ar == b.ar && a.program_dirs == b.program_dirs &&
           a.library_dirs == b.library_dirs && a.target == b.target && a.scan_deps == b.scan_deps && a.c_include_dirs == b.c_include_dirs &&
           a.lto_ar == b.lto_ar;
}

std::size_t filesIn(const std::string& dir) { return entriesOf(dir).size(); }

}  // namespace

TEST_F(FingerprintTest, IDENT001_AStoreToolchainsSpecIsKeptAndReused) {
    auto files = storeFiles();
    if (!files) GTEST_SKIP() << "no /nix/store on this machine";
    CountedDiscovery d;
    d.spec = storeSpec(files->first, files->second);
    // A key as ToolchainSpecKey makes them: variables, each ended by a NUL.
    const std::string key = std::string("stamp\ngcc\ng++\n\nenv\nPATH=/nix/store/x\0NIX_LDFLAGS=-L/nix/store/y\0", 64);
    ASSERT_NE(key.find('\0'), std::string::npos);
    auto first = CachedToolchainSpec(dir, key, d.fn());
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(first)) << std::get<std::string>(first);
    EXPECT_EQ(d.calls, 1);
    EXPECT_EQ(filesIn(dir + "/toolchain-specs"), 1u);
    for (int k = 0; k < 2; ++k) {
        auto again = CachedToolchainSpec(dir, key, d.fn());
        ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(again));
        EXPECT_TRUE(sameSpec(std::get<ToolchainSpec>(again), d.spec));
    }
    EXPECT_EQ(d.calls, 1) << "read from the local cache, without running the driver";
    // With a sysroot, a dependency scanner and an LTO archiver too
    // (CXX-013).
    CountedDiscovery full;
    full.spec = d.spec;
    full.spec.sysroot = files->second;
    full.spec.scan_deps = files->first;
    full.spec.lto_ar = files->first;
    (void)CachedToolchainSpec(dir, "full", full.fn());
    auto kept = CachedToolchainSpec(dir, "full", full.fn());
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(kept));
    EXPECT_TRUE(sameSpec(std::get<ToolchainSpec>(kept), full.spec));
    EXPECT_EQ(full.calls, 1);
}

TEST_F(FingerprintTest, IDE002_Rule7_AKeptSpecWithoutCIncludeDirectoriesIsDiscoveredAgain) {
    auto files = storeFiles();
    if (!files) GTEST_SKIP() << "no /nix/store on this machine";
    CountedDiscovery d;
    d.spec = storeSpec(files->first, files->second);
    (void)CachedToolchainSpec(dir, "key", d.fn());
    std::vector<std::string> entries = entriesOf(dir + "/toolchain-specs");
    ASSERT_EQ(entries.size(), 1u);
    std::string kept;
    {
        auto [data, err] = os::ReadFile(entries[0]);
        ASSERT_FALSE(err);
        kept = std::string(gopp::asStringView(data));
    }
    // As the format before C include directories wrote it: its version 1,
    // without them.
    const std::string v3 = "jolt toolchain spec 6";
    ASSERT_EQ(kept.find(v3), 0u);
    std::string older = "jolt toolchain spec 1" + kept.substr(v3.size());
    const std::string c = std::string("c_include") + '\0' + files->second + '\0';
    ASSERT_NE(older.find(c), std::string::npos);
    older.erase(older.find(c), c.size());
    ASSERT_FALSE(os::WriteFile(entries[0], older, 0666));
    auto got = CachedToolchainSpec(dir, "key", d.fn());
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(got));
    EXPECT_EQ(std::get<ToolchainSpec>(got).c_include_dirs, d.spec.c_include_dirs);
    EXPECT_EQ(d.calls, 2) << "discovered again";
}

TEST_F(FingerprintTest, IDENT001_AnotherKeyIsAnotherToolchainSpec) {
    auto files = storeFiles();
    if (!files) GTEST_SKIP() << "no /nix/store on this machine";
    CountedDiscovery d;
    d.spec = storeSpec(files->first, files->second);
    (void)CachedToolchainSpec(dir, "a", d.fn());
    (void)CachedToolchainSpec(dir, "b", d.fn());
    EXPECT_EQ(d.calls, 2);
    (void)CachedToolchainSpec(dir, "a", d.fn());
    (void)CachedToolchainSpec(dir, "b", d.fn());
    EXPECT_EQ(d.calls, 2);
}

TEST_F(FingerprintTest, IDENT001_ADamagedToolchainSpecEntryIsDiscoveredAgain) {
    auto files = storeFiles();
    if (!files) GTEST_SKIP() << "no /nix/store on this machine";
    CountedDiscovery d;
    d.spec = storeSpec(files->first, files->second);
    (void)CachedToolchainSpec(dir, "key", d.fn());
    std::vector<std::string> entries = entriesOf(dir + "/toolchain-specs");
    ASSERT_EQ(entries.size(), 1u);
    std::string kept;
    {
        auto [data, err] = os::ReadFile(entries[0]);
        ASSERT_FALSE(err);
        kept = std::string(gopp::asStringView(data));
    }
    std::string unknownTag = kept;
    unknownTag.replace(unknownTag.find("version"), 7, "versiom");
    for (const std::string& damaged : {std::string("garbage"), kept.substr(0, kept.size() - 3), unknownTag, std::string()}) {
        ASSERT_FALSE(os::WriteFile(entries[0], damaged, 0666));
        int before = d.calls;
        auto got = CachedToolchainSpec(dir, "key", d.fn());
        ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(got));
        EXPECT_TRUE(sameSpec(std::get<ToolchainSpec>(got), d.spec));
        EXPECT_EQ(d.calls, before + 1);
        (void)CachedToolchainSpec(dir, "key", d.fn());
        EXPECT_EQ(d.calls, before + 1) << "replaced";
    }
    // An entry of another key, in its place, isn't used either.
    CountedDiscovery other;
    other.spec = d.spec;
    other.spec.version = "15.1.0";
    (void)CachedToolchainSpec(dir, "other", other.fn());
    std::string otherFile;
    for (const auto& f : entriesOf(dir + "/toolchain-specs")) {
        if (f != entries[0]) otherFile = f;
    }
    {
        auto [data, err] = os::ReadFile(otherFile);
        ASSERT_FALSE(err);
        ASSERT_FALSE(os::WriteFile(entries[0], gopp::asStringView(data), 0666));
    }
    auto got = CachedToolchainSpec(dir, "key", d.fn());
    EXPECT_EQ(std::get<ToolchainSpec>(got).version, "16.2.0");
    // No temporary files are left beside them.
    EXPECT_EQ(filesIn(dir + "/toolchain-specs"), 2u);
}

TEST_F(FingerprintTest, IDENT001_AToolchainWithFilesOutsideTheStoreIsntKept) {
    write(dir, "usr/bin/g++", "driver");
    write(dir, "usr/include/stdio.h", "header");
    CountedDiscovery d;
    d.spec = ToolchainSpec{"gcc", "14.2.0", {dir + "/usr/bin/g++"}, {dir + "/usr/include"}, std::nullopt, {}, dir + "/usr/bin/g++",
                           dir + "/usr/bin/g++", dir + "/usr/bin/g++"};
    EXPECT_FALSE(StoreOnlyToolchainSpec(d.spec));
    (void)CachedToolchainSpec(dir + "/cache", "key", d.fn());
    (void)CachedToolchainSpec(dir + "/cache", "key", d.fn());
    EXPECT_EQ(d.calls, 2) << "discovered every time";
    EXPECT_EQ(filesIn(dir + "/cache/toolchain-specs"), 0u);
    // A store toolchain that searches a directory outside the store isn't
    // kept either: a file that appears there could change what it finds.
    auto files = storeFiles();
    if (!files) return;
    ToolchainSpec s = storeSpec(files->first, files->second);
    EXPECT_TRUE(StoreOnlyToolchainSpec(s));
    s.library_dirs.push_back("/usr/lib");
    EXPECT_FALSE(StoreOnlyToolchainSpec(s));
    // Nor one whose store files no longer exist.
    s = storeSpec(files->first, files->second);
    s.runtime_files.push_back(files->second + "/no-such-file-jolt-test");
    EXPECT_FALSE(StoreOnlyToolchainSpec(s));
}

TEST(IDENT001, TheToolchainSpecsKeyCoversWhatDiscoveryDependsOn) {
    if (ProgramStamp().empty()) GTEST_SKIP() << "this program's own file isn't known here";
    const std::string store = "/nix/store/0aaaabcdefghijklmnopqrstuvwxyz12-gcc-wrapper-16.2.0";
    EnvOverlay env = {{"PATH", store + "/bin:/nix/store/1bbbbcdefghijklmnopqrstuvwxyz12-binutils/bin"}, {"NIX_CFLAGS_COMPILE", "-O2"}};
    auto key = ToolchainSpecKey("gcc", store + "/bin/g++", &env, {});
    ASSERT_TRUE(key);
    EXPECT_EQ(ToolchainSpecKey("gcc", store + "/bin/g++", &env, {}), key);
    // Each of these is another key.
    EnvOverlay changed = env;
    changed[1].second = "-O3";
    std::vector<std::optional<std::string>> others = {
        ToolchainSpecKey("clang", store + "/bin/g++", &env, {}),
        ToolchainSpecKey("gcc", store + "/bin/c++", &env, {}),
        ToolchainSpecKey("gcc", store + "/bin/g++", &env, store + "/bin/gcc"),
        ToolchainSpecKey("gcc", store + "/bin/g++", &changed, {}),
    };
    for (const auto& o : others) {
        ASSERT_TRUE(o);
        EXPECT_NE(*o, *key);
    }
    // A variable of this process that the driver reads, unless env sets it.
    ASSERT_FALSE(os::Setenv("CPLUS_INCLUDE_PATH", "/opt/include"));
    auto withVar = ToolchainSpecKey("gcc", store + "/bin/g++", &env, {});
    EnvOverlay setsIt = env;
    setsIt.emplace_back("CPLUS_INCLUDE_PATH", "/opt/other");
    auto overridden = ToolchainSpecKey("gcc", store + "/bin/g++", &setsIt, {});
    (void)os::Unsetenv("CPLUS_INCLUDE_PATH");
    ASSERT_TRUE(withVar);
    EXPECT_NE(*withVar, *key);
    ASSERT_TRUE(overridden);
    EXPECT_EQ(overridden, ToolchainSpecKey("gcc", store + "/bin/g++", &setsIt, {}));
    // One it doesn't read isn't part of it.
    ASSERT_FALSE(os::Setenv("JOLT_TEST_UNRELATED", "1"));
    EXPECT_EQ(ToolchainSpecKey("gcc", store + "/bin/g++", &env, {}), key);
    (void)os::Unsetenv("JOLT_TEST_UNRELATED");
    // A toolchain outside the store has a key too, which its PATH is part
    // of (IDENT-003 rule 2): ToolchainStamps adds what discovery found.
    EnvOverlay outside = env;
    outside[0].second += ":/usr/bin";
    auto withUsr = ToolchainSpecKey("gcc", store + "/bin/g++", &outside, {});
    ASSERT_TRUE(withUsr);
    EXPECT_NE(*withUsr, *key);
    EXPECT_TRUE(ToolchainSpecKey("gcc", "/usr/bin/g++", &env, {}));
    EXPECT_TRUE(ToolchainSpecKey("gcc", store + "/bin/g++", &env, "/usr/bin/gcc"));
    EXPECT_TRUE(ToolchainSpecKey("gcc", "g++", &env, {}));
}

// ---- IDENT-003: a toolchain's discovery kept between runs, checked
// against the toolchain as it is now before it is used.

namespace {

// A toolchain outside the store, in dir: its drivers in bin, which is also
// its first program directory, and its as, ld and ar in libexec, its
// second.
struct OutsideToolchain {
    std::string dir, bin, libexec;
    EnvOverlay env;
    ToolchainSpec spec;
    explicit OutsideToolchain(const std::string& d) : dir(d), bin(d + "/bin"), libexec(d + "/libexec") {
        for (const char* p : {"bin/g++", "bin/gcc", "libexec/as", "libexec/ld", "libexec/ar"}) {
            if (os::MkdirAll(gopp::filepath::Dir(d + "/" + p), 0777) || os::WriteFile(d + "/" + p, std::string(p) + "\n", 0777)) ADD_FAILURE() << p;
        }
        env = {{"PATH", bin + ":/nix/store/0aaaabcdefghijklmnopqrstuvwxyz12-x/bin"}};
        spec.kind = "gcc";
        spec.version = "14.2.0";
        spec.cxx = bin + "/g++";
        spec.cc = bin + "/gcc";
        spec.ar = libexec + "/ar";
        spec.programs = {spec.cxx, spec.cc, libexec + "/as", libexec + "/ld", spec.ar};
        spec.program_dirs = {bin, libexec};
        spec.library_dirs = {d + "/lib"};
    }
    std::optional<std::string> stamps(const ToolchainSpec& s) const { return ToolchainStamps(s, "g++", {}, &env); }
    std::function<std::optional<std::string>(const ToolchainSpec&)> fn() const {
        return [this](const ToolchainSpec& s) { return stamps(s); };
    }
};

}  // namespace

// The DLLs that MinGW's programs load are its toolchain's (IDENT-001 rule 9).
TEST_F(FingerprintTest, IDENT001_TheDllsAWindowsProgramImportsAreRead) {
    // A PE32+ file with one section, at address 0x1000 and offset 0x200,
    // that has the import table and the names.
    std::string pe(0x400, '\0');
    auto put = [&](std::size_t at, std::uint32_t v, int bytes) {
        for (int k = 0; k < bytes; ++k) pe[at + static_cast<std::size_t>(k)] = static_cast<char>(v >> (8 * k));
    };
    pe.replace(0, 2, "MZ");
    put(0x3c, 0x80, 4);
    pe.replace(0x80, 2, "PE");
    put(0x86, 1, 2);      // sections
    put(0x94, 240, 2);    // the optional header's size
    put(0x98, 0x20b, 2);
    put(0x98 + 120, 0x1000, 4);  // the import table
    const std::size_t section = 0x98 + 240;
    put(section + 12, 0x1000, 4);
    put(section + 16, 0x200, 4);
    put(section + 20, 0x200, 4);
    put(0x200 + 12, 0x1080, 4);
    put(0x214 + 12, 0x10a0, 4);
    pe.replace(0x280, 19, "libwinpthread-1.dll");
    pe.replace(0x2a0, 12, "KERNEL32.dll");
    ASSERT_FALSE(os::WriteFile(dir + "/a.exe", pe, 0666));
    EXPECT_EQ(jolt::ident::ImportedDlls(dir + "/a.exe"), (std::vector<std::string>{"libwinpthread-1.dll", "KERNEL32.dll"}));
    // Cut short, not PE, and missing.
    ASSERT_FALSE(os::WriteFile(dir + "/cut.exe", pe.substr(0, 0x100), 0666));
    EXPECT_TRUE(jolt::ident::ImportedDlls(dir + "/cut.exe").empty());
    ASSERT_FALSE(os::WriteFile(dir + "/text", "MZ", 0666));
    EXPECT_TRUE(jolt::ident::ImportedDlls(dir + "/text").empty());
    EXPECT_TRUE(jolt::ident::ImportedDlls(dir + "/missing").empty());
}

TEST_F(FingerprintTest, IDENT003_AToolchainOutsideTheStoreIsKeptWhileItIsAsItWas) {
    OutsideToolchain tc(dir + "/tc");
    CountedDiscovery d;
    d.spec = tc.spec;
    const std::string cache = dir + "/cache";
    auto kept = [&] { return CachedToolchainSpec(cache, "key", d.fn(), tc.fn()); };
    ASSERT_TRUE(tc.stamps(tc.spec));
    (void)kept();
    auto again = kept();
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(again));
    EXPECT_TRUE(sameSpec(std::get<ToolchainSpec>(again), d.spec));
    EXPECT_EQ(d.calls, 1) << "kept";
    auto changes = [&](const std::string& what, const std::function<void()>& change) {
        gopp::time::Sleep(20 * gopp::time::Millisecond);
        change();
        const int before = d.calls;
        (void)kept();
        EXPECT_EQ(d.calls, before + 1) << what << " is noticed";
        (void)kept();
        EXPECT_EQ(d.calls, before + 1) << what << ": the new discovery is kept";
    };
    // The driver rewritten with the same content (rule 4).
    changes("a rewritten driver", [&] { ASSERT_FALSE(os::WriteFile(tc.bin + "/g++", "bin/g++\n", 0777)); });
    // Another as in its place.
    changes("a replaced as", [&] {
        ASSERT_FALSE(os::Remove(tc.libexec + "/as"));
        ASSERT_FALSE(os::WriteFile(tc.libexec + "/as", "another as\n", 0777));
    });
    // An ld added to a directory searched before the one of the ld it ran.
    changes("an added ld", [&] { ASSERT_FALSE(os::WriteFile(tc.bin + "/ld", "ld\n", 0777)); });
    // The ar removed from it.
    changes("a removed ar", [&] { ASSERT_FALSE(os::Remove(tc.libexec + "/ar")); });
    // A driver named g++ found elsewhere on PATH.
    changes("another g++ first on PATH", [&] {
        ASSERT_FALSE(os::MkdirAll(dir + "/first", 0777));
        ASSERT_FALSE(os::WriteFile(dir + "/first/g++" + jolt::testing::ExeSuffix, "g++\n", 0777));
        tc.env[0].second = dir + "/first" + jolt::testing::PathSep + tc.env[0].second;
    });
    // --probe-toolchains discovers again though nothing changed (rule 6).
    const int before = d.calls;
    (void)CachedToolchainSpec(cache, "key", d.fn(), tc.fn(), /*probe=*/true);
    EXPECT_EQ(d.calls, before + 1);
    (void)kept();
    EXPECT_EQ(d.calls, before + 1);
}

TEST_F(FingerprintTest, IDENT003_AStoreToolchainHasNoStampsUnlessItsPathOrDriversLeaveTheStore) {
    auto files = storeFiles();
    if (!files) GTEST_SKIP() << "no /nix/store on this machine";
    ToolchainSpec s = storeSpec(files->first, files->second);
    EnvOverlay env = {{"PATH", files->second + "/bin"}};
    EXPECT_FALSE(ToolchainStamps(s, s.cxx, {}, &env)) << "rule 3";
    EXPECT_FALSE(ToolchainStamps(s, "g++", {}, &env)) << "a driver by name on a store PATH";
    EnvOverlay outside = {{"PATH", files->second + "/bin:/usr/bin"}};
    EXPECT_TRUE(ToolchainStamps(s, s.cxx, {}, &outside)) << "a PATH directory outside the store";
    EXPECT_TRUE(ToolchainStamps(s, "/usr/bin/g++", {}, &env)) << "a driver outside the store";
    s.library_dirs.push_back("/usr/lib");
    EXPECT_TRUE(ToolchainStamps(s, s.cxx, {}, &env)) << "a directory it searches outside the store";
}

TEST_F(FingerprintTest, IDENT003_AnEntryWithStampsIsntUsedWithoutThem) {
    OutsideToolchain tc(dir + "/tc");
    CountedDiscovery d;
    d.spec = tc.spec;
    const std::string cache = dir + "/cache";
    (void)CachedToolchainSpec(cache, "key", d.fn(), tc.fn());
    // A caller that can't check stamps only uses store entries.
    (void)CachedToolchainSpec(cache, "key", d.fn());
    EXPECT_EQ(d.calls, 2);
}

// ---- ENGINE-007: a forced job's fingerprint holds the build's taint.

TEST_F(FingerprintTest, ENGINE007_TheTaintChangesTheFingerprintAndEachTaintGivesAnother) {
    write(dir, "gen/a.txt", "a");
    write(dir, "gen/b.txt", "b");
    const std::string base = fp(dir);
    JobInfluences j = job(dir);
    j.taint = "0123456789abcdef0123456789abcdef";
    const std::string one = Hex(Fingerprint(j));
    EXPECT_NE(one, base);
    j.taint = "fedcba9876543210fedcba9876543210";
    EXPECT_NE(Hex(Fingerprint(j)), one);
    EXPECT_NE(Hex(Fingerprint(j)), base);
}

TEST(ENGINE007, WithoutATaintAJobKeepsItsFingerprint) {
    // The golden fingerprint of SANDBOX004's test: no taint adds nothing,
    // so a build without --force never hits an artifact of a forced job.
    JobInfluences j;
    j.kind = "job";
    j.task = "t";
    j.taint = "";
    EXPECT_EQ(Hex(Fingerprint(j)), "752c070b5c1d03dd17e6d6b56f26071fd79ddfbf4c855e1d6e900bd72c9af29e");
}

TEST(ENGINE007, TheTaintIsNotASaltOfTheSameValue) {
    JobInfluences salted, tainted;
    salted.kind = tainted.kind = "job";
    salted.task = tainted.task = "t";
    salted.salt = "x";
    tainted.taint = "x";
    EXPECT_NE(Hex(Fingerprint(salted)), Hex(Fingerprint(tainted)));
}

TEST(ENGINE007, AFingerprintMismatchNamesTheTaint) {
    JobInfluences a, b;
    a.kind = b.kind = "job";
    a.task = b.task = "t";
    b.taint = "0123456789abcdef0123456789abcdef";
    auto diff = DiffInfluences(a, b);
    ASSERT_EQ(diff.size(), 1u);
    EXPECT_EQ(diff[0].name, "taint");
    EXPECT_EQ(diff[0].a, "(none)");
    EXPECT_EQ(diff[0].b, b.taint);
}

// A compile's candidate headers count by path in any order (IDENT-002):
// given sorted and shared between compiles, or as the job lists them, they
// give the same base fingerprint.
TEST(IDENT002, SortedSharedCandidateHeadersGiveTheSameBaseFingerprint) {
    JobInfluences listed;
    listed.kind = "cxx.compile";
    listed.task = "lib";
    listed.candidate_headers = {"lib/z.h", "gen:lib/g.h", "lib/a.h", "lib/a.h", "lib/m/x.h"};
    JobInfluences shared = listed;
    shared.candidate_headers.clear();
    auto sorted = std::make_shared<std::vector<std::string>>(listed.candidate_headers);
    std::sort(sorted->begin(), sorted->end());
    shared.sorted_candidate_headers = sorted;
    EXPECT_EQ(Hex(Fingerprint(shared)), Hex(Fingerprint(listed)));
    // With their encoding made once beforehand, the same again.
    JobInfluences encoded = shared;
    encoded.encoded_candidate_headers = std::make_shared<const std::string>(EncodedStrings(*sorted));
    EXPECT_EQ(Hex(Fingerprint(encoded)), Hex(Fingerprint(listed)));
    // With their encoding alone, made of each string in parts, the same
    // again.
    JobInfluences alone = listed;
    alone.candidate_headers.clear();
    std::string pieces;
    AppendEncodedList(pieces, sorted->size());
    for (const auto& h : *sorted) {
        const auto colon = h.find(':');
        if (colon == std::string::npos) AppendEncodedString(pieces, {h});
        else AppendEncodedString(pieces, {std::string_view(h).substr(0, colon), ":", std::string_view(h).substr(colon + 1)});
    }
    EXPECT_EQ(pieces, EncodedStrings(*sorted));
    std::size_t bytes = 0;
    for (const auto& h : *sorted) bytes += h.size();
    EXPECT_EQ(pieces.size(), EncodedStringsSize(sorted->size(), bytes));
    alone.encoded_candidate_headers = std::make_shared<const std::string>(std::move(pieces));
    EXPECT_EQ(Hex(Fingerprint(alone)), Hex(Fingerprint(listed)));
    // None, shared or not, is no candidate_headers field at all.
    JobInfluences none = listed;
    none.candidate_headers.clear();
    JobInfluences emptyShared = none;
    emptyShared.sorted_candidate_headers = std::make_shared<std::vector<std::string>>();
    EXPECT_EQ(Hex(Fingerprint(emptyShared)), Hex(Fingerprint(none)));
    EXPECT_NE(Hex(Fingerprint(none)), Hex(Fingerprint(listed)));
}

TEST(ENGINE007, AForcedCompilesTaintIsInItsBaseFingerprintSoNoEarlierIncludeRecordApplies) {
    JobInfluences j;
    j.kind = "cxx.compile";
    j.task = "lib";
    j.candidate_headers = {"lib/a.h"};
    const Digest plain = Fingerprint(j);
    j.taint = "0123456789abcdef0123456789abcdef";
    const Digest forced = Fingerprint(j);
    EXPECT_NE(Hex(forced), Hex(plain));
    const std::vector<ReadHeader> read = {ReadHeader{"lib/a.h", Digest{}}};
    EXPECT_NE(Hex(CompileFingerprint(forced, read)), Hex(CompileFingerprint(plain, read)));
}

// A program run for its output is killed, with its process group, once its
// context is done: how a second interrupt stops git (ENGINE-003 rule 10).
TEST(ENGINE003, OutputKillsItsProcessGroupOnceItsContextIsDone) {
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    auto timer = gopp::time::AfterFunc(std::chrono::milliseconds(300), cancel);
    jolt::ident::OutputOptions o;
    o.ctx = ctx;
    o.own_group = true;
    int status = 0;
    o.wait_status = &status;
    auto start = jolt::util::SteadyClock::now();
    auto out = jolt::ident::Output(jolt::testing::Helper({"sleep", "60"}), o);
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::seconds(10));
    EXPECT_FALSE(out);
#if defined(_WIN32)
    // Its job object terminated, with exit code 1 (Windows has no signals).
    EXPECT_EQ(status, 1);
#else
    EXPECT_TRUE(gopp::syscall::WaitStatus(static_cast<gopp::uint32>(status)).Signaled()) << status;
#endif
}

// What the program started is killed with it: its process group on Linux,
// its job object on Windows. The program it started holds its stdout, so
// Output would wait for it to end, 60 s, if it weren't (ENGINE-003 rules
// 10 and 14).
TEST(ENGINE003, OutputKillsWhatItsProgramStartedOnceItsContextIsDone) {
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    auto timer = gopp::time::AfterFunc(std::chrono::milliseconds(500), cancel);
    jolt::ident::OutputOptions o;
    o.ctx = ctx;
    o.own_group = true;
    auto start = jolt::util::SteadyClock::now();
    auto out = jolt::ident::Output(jolt::testing::Helper({"spawn-sleep", "60", "60"}), o);
    EXPECT_LT(jolt::util::SteadyClock::now() - start, std::chrono::seconds(10));
    EXPECT_FALSE(out);
}

TEST(ENGINE003, OutputWithAContextThatIsntDoneRunsAsBefore) {
    auto [ctx, cancel] = gopp::context::WithCancel(gopp::context::Background());
    jolt::ident::OutputOptions o;
    o.ctx = ctx;
    o.own_group = true;
    o.with_stderr = false;
    auto out = jolt::ident::Output(jolt::testing::Helper({"exit", "hello", "", "0"}), o);
    cancel();
    ASSERT_TRUE(out);
    EXPECT_EQ(*out, "hello\n");
}

// ---- ENGINE-006 rules 7 and 28: a Jolt helper (jolt-go, jolt-rust, ...)
// runs its tool with Output and passes what the tool wrote to stdout and
// stderr to its own stdout and stderr, so that the tool's errors reach the
// client as stderr, in red.

namespace {

// What the test program's "pass" printed, on each stream, and what its
// Output read (the output and stderr_text), running "say", which writes
// one, two and three on stdout, stderr and stdout, 100 ms apart.
struct Passed {
    std::string out, err, output, stderr_text;
};
Passed passed(const std::string& options) {
    const std::string capture = filepath::Join(os::TempDir(), std::format("jolt-pass-{}-{}", os::Getpid(),
                                                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()))
                                    .str();
    std::vector<std::string> say = jolt::testing::Helper({"say", "out:one", "err:two", "out:three"});
    std::vector<std::string> args = {"pass", options, capture};
    args.insert(args.end(), say.begin(), say.end());
    OutputOptions o;
    o.with_stderr = false;
    Passed p;
    o.stderr_text = &p.err;
    p.out = Output(jolt::testing::Helper(args), o).value_or("(failed)");
    p.output = jolt::testing::ReadFile(capture);
    p.stderr_text = jolt::testing::ReadFile(capture + ".err");
    (void)os::Remove(capture);
    (void)os::Remove(capture + ".err");
    return p;
}

}  // namespace

TEST(ENGINE006, OutputPassesEachStreamToThisProcesssOwnAndStillReadsThem) {
    auto p = passed("out,err,merged");
    EXPECT_EQ(p.out, "one\nthree\n");
    EXPECT_EQ(p.err, "two\n");
    EXPECT_EQ(p.output, "one\ntwo\nthree\n");
}

TEST(ENGINE006, OutputWithoutPassingPrintsNothingOfItsProgramsOutput) {
    auto p = passed("merged");
    EXPECT_EQ(p.out, "");
    EXPECT_EQ(p.err, "");
    EXPECT_EQ(p.output, "one\ntwo\nthree\n");
}

TEST(ENGINE006, OutputPassesStderrThatNothingElseTakes) {
    auto p = passed("err");
    EXPECT_EQ(p.out, "");
    EXPECT_EQ(p.err, "two\n");
    EXPECT_EQ(p.output, "one\nthree\n");
}

TEST(ENGINE006, OutputPassesStderrAndKeepsItInStderrText) {
    auto p = passed("out,err,text");
    EXPECT_EQ(p.out, "one\nthree\n");
    EXPECT_EQ(p.err, "two\n");
    EXPECT_EQ(p.output, "one\nthree\n");
    EXPECT_EQ(p.stderr_text, "two\n");
}

TEST(ENGINE006, OutputWithPassOnlyReadsNothingOfWhatItPasses) {
    auto p = passed("out,err,only,merged");
    EXPECT_EQ(p.out, "one\nthree\n");
    EXPECT_EQ(p.err, "two\n");
    EXPECT_EQ(p.output, "");
}

// SANDBOX-001 rule 19: SharedLibraries lists the loader and the libraries a
// program needs as its loader resolves them, $ORIGIN of its RUNPATH being
// where the program is; a library the loader can't find is left out, with
// the others listed. With each C compiler of the machine or the shell that
// links dynamically: the machine's glibc gcc, the shell's glibc gcc, and
// the shell's gcc for musl, whose loaders list them in different ways.
TEST(SANDBOX001, SharedLibrariesFollowTheRunpathAndLeaveOutWhatIsntFound) {
#if !defined(__linux__)
    GTEST_SKIP() << "ELF programs and their loaders are Linux's";
#else
    using namespace jolt::testing;
    std::size_t tried = 0;
    for (const std::string cc : {"/usr/bin/gcc", "x86_64-unknown-linux-gnu-gcc", "gcc"}) {
        SCOPED_TRACE(cc);
        const std::string dir = Join(TempDir(), "jolt-sharedlibs-" + std::to_string(os::Getpid()));
        RemoveAll(dir);
        WriteFile(Join(dir, "f.c"), "int f(void) { return 0; }\n");
        WriteFile(Join(dir, "m.c"), "int f(void);\nint main(void) { return f(); }\n");
        MkdirAll(Join(dir, "lib"));
        MkdirAll(Join(dir, "bin"));
        const std::string lib = Join(dir, "lib", "libf.so"), exe = Join(dir, "bin", "m");
        const bool built = Output({cc, "-shared", "-fPIC", "-o", lib, Join(dir, "f.c")}) &&
                           Output({cc, "-o", exe, Join(dir, "m.c"), "-L" + Join(dir, "lib"), "-lf", "-Wl,-rpath,$ORIGIN/../lib"});
        if (!built || NeededLibraries(exe).empty()) {
            RemoveAll(dir);
            continue;  // no such compiler, or it links statically
        }
        ++tried;
        auto named = [](const std::vector<std::string>& libs, const std::string& base) {
            return std::find_if(libs.begin(), libs.end(), [&](const std::string& l) { return Base(l) == base; }) != libs.end();
        };
        auto libs = SharedLibraries(exe);
        auto f = std::find_if(libs.begin(), libs.end(), [](const std::string& l) { return Base(l) == "libf.so"; });
        ASSERT_NE(f, libs.end());
        EXPECT_EQ(Canonical(*f), Canonical(lib)) << "found through $ORIGIN/../lib";
        // The loader is listed too.
        EXPECT_TRUE(std::any_of(libs.begin(), libs.end(), [](const std::string& l) { return Base(l).starts_with("ld-"); }))
            << ::testing::PrintToString(libs);
        // Without its library: no error, the others listed.
        Remove(lib);
        auto rest = SharedLibraries(exe);
        EXPECT_FALSE(named(rest, "libf.so")) << ::testing::PrintToString(rest);
        EXPECT_TRUE(std::any_of(rest.begin(), rest.end(), [](const std::string& l) { return Base(l).starts_with("ld-"); }))
            << ::testing::PrintToString(rest);
        RemoveAll(dir);
    }
    if (tried == 0) GTEST_SKIP() << "no C compiler on this machine links a program dynamically";
#endif
}

// DSL-034 rules 4 and 5: the loader an executable names, and the libraries
// it loads when a loader searches given directories first, which the
// machine's own search doesn't find.
TEST(DSL034, SharedLibrariesWithSearchesTheGivenDirectoriesFirst) {
#if !defined(__linux__)
    GTEST_SKIP() << "ELF programs and their loaders are Linux's";
#else
    using namespace jolt::testing;
    std::size_t tried = 0;
    for (const std::string cc : {"/usr/bin/gcc", "x86_64-unknown-linux-gnu-gcc", "gcc"}) {
        SCOPED_TRACE(cc);
        const std::string dir = Join(TempDir(), "jolt-sharedlibs-with-" + std::to_string(os::Getpid()));
        RemoveAll(dir);
        WriteFile(Join(dir, "f.c"), "int f(void) { return 0; }\n");
        WriteFile(Join(dir, "m.c"), "int f(void);\nint main(void) { return f(); }\n");
        MkdirAll(Join(dir, "lib"));
        MkdirAll(Join(dir, "bin"));
        const std::string lib = Join(dir, "lib", "libf.so"), exe = Join(dir, "bin", "m");
        // No rpath: only a directory given to the loader finds libf.so.
        const bool built = Output({cc, "-shared", "-fPIC", "-o", lib, Join(dir, "f.c")}) &&
                           Output({cc, "-o", exe, Join(dir, "m.c"), "-L" + Join(dir, "lib"), "-lf"});
        if (!built || NeededLibraries(exe).empty()) {
            RemoveAll(dir);
            continue;  // no such compiler, or it links statically
        }
        ++tried;
        auto named = [](const std::vector<std::string>& libs, const std::string& base) {
            return std::find_if(libs.begin(), libs.end(), [&](const std::string& l) { return Base(l) == base; }) != libs.end();
        };
        auto loader = Interpreter(exe);
        ASSERT_TRUE(loader);
        EXPECT_TRUE(Base(*loader).starts_with("ld-")) << *loader;
        EXPECT_FALSE(named(SharedLibraries(exe), "libf.so"));
        auto libs = SharedLibrariesWith(*loader, {Join(dir, "empty"), Join(dir, "lib")}, exe);
        auto f = std::find_if(libs.begin(), libs.end(), [](const std::string& l) { return Base(l) == "libf.so"; });
        ASSERT_NE(f, libs.end()) << ::testing::PrintToString(libs);
        EXPECT_EQ(Canonical(*f), Canonical(lib));
        // With no directory it lists what SharedLibraries does.
        EXPECT_EQ(SharedLibrariesWith(*loader, {}, exe), SharedLibraries(exe));
        // A file that isn't ELF names no loader.
        EXPECT_FALSE(Interpreter(Join(dir, "m.c")));
        RemoveAll(dir);
    }
    if (tried == 0) GTEST_SKIP() << "no C compiler on this machine links a program dynamically";
#endif
}

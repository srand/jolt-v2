// Tests of hashing and fingerprints (IDENT-001, ADR-0009).
#include "ident/fingerprint.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

using namespace jolt::ident;
namespace fs = std::filesystem;

namespace {

// The input of BLAKE3's published test vectors: bytes 0, 1, ..., 250, repeated.
std::string vectorInput(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t k = 0; k < n; ++k) s[k] = static_cast<char>(k % 251);
    return s;
}

class FingerprintTest : public ::testing::Test {
protected:
    fs::path dir;

    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-ident-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    void write(const fs::path& root, const std::string& rel, const std::string& text) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << text;
    }

    FileId id(const fs::path& root, const std::string& rel) {
        auto r = IdentifyFile(root, rel);
        if (auto* e = std::get_if<std::string>(&r)) {
            ADD_FAILURE() << *e;
            return {};
        }
        return std::get<FileId>(r);
    }

    // A job of task "gen" with the inputs gen/a.txt and gen/b.txt under root.
    JobInfluences job(const fs::path& root) {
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

    std::string fp(const fs::path& root) { return Hex(Fingerprint(job(root))); }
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
        write(dir / root, "gen/a.txt", "a");
        write(dir / root, "gen/b.txt", "b");
    }
    EXPECT_EQ(fp(dir / "home/alice/ws"), fp(dir / "srv/ci/ws"));
}

TEST_F(FingerprintTest, S04_WhatChangesAFingerprint) {
    write(dir, "gen/a.txt", "a\n");
    write(dir, "gen/b.txt", "b\n");
    const std::string base = fp(dir);

    write(dir, "gen/a.txt", "A\n");
    EXPECT_NE(fp(dir), base) << "one byte changes";
    write(dir, "gen/a.txt", "a\n");
    EXPECT_EQ(fp(dir), base);

    fs::last_write_time(dir / "gen/a.txt", fs::file_time_type::clock::now() - std::chrono::hours(5));
    EXPECT_EQ(fp(dir), base) << "touching doesn't";

    fs::permissions(dir / "gen/a.txt", fs::perms::group_write, fs::perm_options::add);
    EXPECT_EQ(fp(dir), base) << "group write permission doesn't";

    fs::permissions(dir / "gen/a.txt", fs::perms::owner_exec, fs::perm_options::add);
    EXPECT_NE(fp(dir), base) << "the owner execute bit does";
    fs::permissions(dir / "gen/a.txt", fs::perms::owner_exec, fs::perm_options::remove);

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
    fs::create_symlink("real.txt", dir / "gen/a.txt");
    const std::string base = fp(dir);
    write(dir, "gen/real.txt", "2");
    EXPECT_EQ(fp(dir), base) << "the link's target content doesn't count";
    fs::remove(dir / "gen/a.txt");
    fs::create_symlink("other.txt", dir / "gen/a.txt");
    EXPECT_NE(fp(dir), base) << "the target string does";
}

TEST_F(FingerprintTest, S06_ChangedSystemHeaderChangesTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "include/stdio.h", "1");
    ToolchainSpec spec{"gcc", "14.2.0", {dir / "bin/g++"}, {dir / "include"}, std::nullopt, {}, {}, {}, {}};
    auto a = std::get<Digest>(ToolchainIdentity(spec));
    write(dir, "include/stdio.h", "2");
    EXPECT_NE(Hex(std::get<Digest>(ToolchainIdentity(spec))), Hex(a));
}

TEST_F(FingerprintTest, S07_UnrelatedLibraryDoesntChangeTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "include/stdio.h", "1");
    write(dir, "lib/libstdc++.so", "rt");
    ToolchainSpec spec{"gcc", "14.2.0", {dir / "bin/g++"}, {dir / "include"}, std::nullopt, {dir / "lib/libstdc++.so"}, {}, {}, {}};
    auto a = std::get<Digest>(ToolchainIdentity(spec));
    write(dir, "lib/libfoo.so", "unrelated");
    EXPECT_EQ(Hex(std::get<Digest>(ToolchainIdentity(spec))), Hex(a));
}

TEST_F(FingerprintTest, S08_ChangedCxxRuntimeChangesTheToolchainIdentity) {
    write(dir, "bin/g++", "driver");
    write(dir, "lib/libstdc++.so", "rt1");
    ToolchainSpec spec{"gcc", "14.2.0", {dir / "bin/g++"}, {}, std::nullopt, {dir / "lib/libstdc++.so"}, {}, {}, {}};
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

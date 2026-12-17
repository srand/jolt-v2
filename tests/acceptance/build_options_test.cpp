// End-to-end tests of cxx.lto, cxx.hardening and cxx.frame_pointers
// (CXX-013) with the builtin presets preset.cxx.lto, preset.cxx.hardened
// and preset.cxx.profiling (DSL-032 rule 7), with the configuration's gcc;
// S03 with the clang on PATH, which links only where ld.lld is on PATH too
// (its commands are checked either way). msvc's flags (S06) are checked at
// the argument level, in tests/cxx/build_options_test.cpp.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of CXX-013, with the configurations of its scenarios.
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}

config lto {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.lto
}

config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
  use preset.cxx.lto
}

config profiling {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.cxx.profiling
}

config stm32 {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

const char* buildText = R"(task lib {
  use rule.cxx.library
  cxx.sources = ["lib/lib.cpp", "lib/util.c"]
  cxx.headers = ["lib/lib.h"]
  export headers { incpaths = ["lib"] }
}

task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["app/main.cpp"]
}
)";

// The fields of an ELF file of 64 bits, little-endian, that S04 checks:
// whether it is position-independent (e_type ET_DYN), has a PT_GNU_RELRO
// segment, and binds immediately (DT_FLAGS with DF_BIND_NOW, or DT_FLAGS_1
// with DF_1_NOW).
struct ElfFacts {
    bool dyn = false, relro = false, now = false;
};

std::optional<ElfFacts> elfFacts(const std::string& b) {
    auto u16 = [&](std::size_t at) { return std::uint16_t(std::uint8_t(b[at]) | std::uint8_t(b[at + 1]) << 8); };
    auto u32 = [&](std::size_t at) { return std::uint32_t(u16(at)) | std::uint32_t(u16(at + 2)) << 16; };
    auto u64 = [&](std::size_t at) { return std::uint64_t(u32(at)) | std::uint64_t(u32(at + 4)) << 32; };
    if (b.size() < 64 || b.compare(0, 4, "\x7f" "ELF") != 0 || b[4] != 2 || b[5] != 1) return std::nullopt;
    ElfFacts f;
    f.dyn = u16(16) == 3;  // ET_DYN
    const std::uint64_t phoff = u64(32);
    const std::uint16_t phentsize = u16(54), phnum = u16(56);
    for (std::uint16_t k = 0; k < phnum; ++k) {
        const std::size_t ph = phoff + std::size_t(k) * phentsize;
        if (ph + 56 > b.size()) return std::nullopt;
        const std::uint32_t type = u32(ph);
        if (type == 0x6474e552) f.relro = true;  // PT_GNU_RELRO
        if (type != 2) continue;                 // PT_DYNAMIC
        const std::uint64_t off = u64(ph + 8), size = u64(ph + 32);
        for (std::uint64_t d = off; d + 16 <= off + size && d + 16 <= b.size(); d += 16) {
            const std::uint64_t tag = u64(d), val = u64(d + 8);
            if (tag == 30 && (val & 0x8)) f.now = true;          // DT_FLAGS, DF_BIND_NOW
            if (tag == 0x6ffffffb && (val & 0x1)) f.now = true;  // DT_FLAGS_1, DF_1_NOW
        }
    }
    return f;
}

class BuildOptionsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "build-options-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspaceText);
        write("jolt.build", buildText);
        write("lib/lib.h", "#pragma once\n#ifdef __cplusplus\nextern \"C\" int util(int);\n#endif\nint lib();\n");
        write("lib/lib.cpp", "#include \"lib.h\"\nint lib() { return util(1); }\n");
        write("lib/util.c", "int util(int x) { return x; }\n");
        write("app/main.cpp", "#include \"lib.h\"\nint main() { return lib() == 1 ? 0 : 1; }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
    }
    SessionResult session(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.stage_after = std::chrono::hours(1);
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    SessionResult run(std::vector<std::string> requests) { return session(std::move(requests), true); }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    // The command of each of the instance's jobs of kind, as one string:
    // text as is, ${placeholder} and <path>.
    static std::vector<std::string> commands(const SessionResult& r, const std::string& name, const std::string& kind) {
        std::vector<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind != kind) continue;
            std::string s;
            for (const auto& a : j.run) {
                s += " ";
                for (const auto& seg : a.segments) {
                    if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                    if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                    if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
                }
            }
            out.push_back(s + " ");
        }
        return out;
    }
    static bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }
    // The jobs of kind of the instance that ran.
    static std::size_t ranOf(const SessionResult& r, const std::string& instanceName, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(instanceName + " " + kind + " ")) ++n;
        }
        return n;
    }
    std::string program(const std::string& config, const std::string& name) const { return Join(ws, ".jolt/out", config, name, "bin", name); }
    // Whether the program exits with status 0.
    static bool runs(const std::string& p) { return jolt::ident::Output({p}).has_value(); }
};

}  // namespace

TEST_F(BuildOptionsTest, CXX013_S01_PresetCxxLtoOptimizesAtLinkTimeWithGcc) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"app@lto"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& [name, kind] : std::vector<std::pair<std::string, std::string>>{
             {"lib@lto", "cxx.compile"}, {"app@lto", "cxx.compile"}, {"app@lto", "cxx.link"}}) {
        auto cs = commands(r, name, kind);
        ASSERT_FALSE(cs.empty()) << name << kind;
        for (const auto& c : cs) EXPECT_TRUE(has(c, "-flto=auto")) << name << c;
    }
    auto archives = commands(r, "lib@lto", "cxx.archive");
    ASSERT_EQ(archives.size(), 1u);
    EXPECT_NE(archives[0].find(" ${toolchain.lto_ar} rcsD "), std::string::npos) << archives[0];
    EXPECT_TRUE(runs(program("lto", "app"))) << printed;
}

TEST_F(BuildOptionsTest, CXX013_S02_AnLtoLibraryLinksIntoAnExecutableWithoutLto) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    replace("jolt.build", "  cxx.headers = [\"lib/lib.h\"]\n", "  cxx.headers = [\"lib/lib.h\"]\n  cxx.lto     = true\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& c : commands(r, "app@linux-amd64-gcc", "cxx.compile")) EXPECT_FALSE(has(c, "-flto=auto")) << c;
    auto links = commands(r, "app@linux-amd64-gcc", "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_TRUE(has(links[0], "-flto=auto")) << links[0];
    EXPECT_TRUE(runs(program("linux-amd64-gcc", "app"))) << printed;
}

TEST_F(BuildOptionsTest, CXX013_S03_ClangUsesThinLtoAndLld) {
    if (!OnPath("clang++") || !OnPath("clang")) GTEST_SKIP() << "clang++ or clang isn't on PATH";
    auto r = evaluate({"app@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const char* name : {"lib@linux-amd64-clang", "app@linux-amd64-clang"}) {
        for (const auto& c : commands(r, name, "cxx.compile")) EXPECT_TRUE(has(c, "-flto=thin")) << c;
    }
    auto archives = commands(r, "lib@linux-amd64-clang", "cxx.archive");
    ASSERT_EQ(archives.size(), 1u);
    EXPECT_NE(archives[0].find(" ${toolchain.lto_ar} rcsD "), std::string::npos) << archives[0];
    auto links = commands(r, "app@linux-amd64-clang", "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_NE(links[0].find(" -flto=thin -fuse-ld=lld "), std::string::npos) << links[0];
    // Built, the archive with llvm-ar, where clang can link with lld.
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!OnPath("ld.lld") || !OnPath("llvm-ar")) GTEST_SKIP() << "ld.lld or llvm-ar isn't on PATH: the clang LTO build isn't run";
    auto built = run({"app@linux-amd64-clang"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    EXPECT_TRUE(runs(program("linux-amd64-clang", "app"))) << printed;
}

TEST_F(BuildOptionsTest, CXX013_S04_PresetCxxHardenedHardensALinuxExecutable) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    replace("jolt.build", "  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"app/main.cpp\"]\n",
            "  use preset.cxx.hardened\n  use rule.cxx.executable\n  requires     = [lib]\n  cxx.sources  = [\"app/main.cpp\"]\n"
            "  cxx.optimize = \"speed\"\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto compiles = commands(r, "app@linux-amd64-gcc", "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_NE(compiles[0].find(" -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -D_GLIBCXX_ASSERTIONS -fcf-protection=full -fPIE "),
              std::string::npos)
        << compiles[0];
    auto links = commands(r, "app@linux-amd64-gcc", "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_NE(links[0].find(" -pie -Wl,-z,relro,-z,now "), std::string::npos) << links[0];
    // lib isn't hardened: the preset is app's.
    for (const auto& c : commands(r, "lib@linux-amd64-gcc", "cxx.compile")) EXPECT_FALSE(has(c, "-fstack-protector-strong")) << c;
    // Position-independent with immediate binding, by its ELF headers.
    auto facts = elfFacts(ReadFile(program("linux-amd64-gcc", "app")));
    ASSERT_TRUE(facts) << "not a 64-bit little-endian ELF file";
    EXPECT_TRUE(facts->dyn);
    EXPECT_TRUE(facts->relro);
    EXPECT_TRUE(facts->now);
    EXPECT_TRUE(runs(program("linux-amd64-gcc", "app"))) << printed;
}

TEST_F(BuildOptionsTest, CXX013_S05_HardeningWithoutOptimizationLeavesOutFortifySource) {
    replace("jolt.build", "  requires    = [lib]\n  cxx.sources = [\"app/main.cpp\"]\n",
            "  requires      = [lib]\n  cxx.sources   = [\"app/main.cpp\"]\n  cxx.hardening = true\n  cxx.optimize  = \"none\"\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = commands(r, "app@linux-amd64-gcc", "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_TRUE(has(compiles[0], "-fstack-protector-strong")) << compiles[0];
    EXPECT_EQ(compiles[0].find("_FORTIFY_SOURCE"), std::string::npos) << compiles[0];
}

TEST_F(BuildOptionsTest, CXX013_S07_HardeningABareMetalProgramIsAnError) {
    write("jolt.build", "task fw {\n  use rule.cxx.executable\n  cxx.sources   = [\"fw/main.c\"]\n  cxx.hardening = true\n}\n");
    write("fw/main.c", "int main(void) { return 0; }\n");
    auto r = evaluate({"fw@stm32"});
    ASSERT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* name : {"\"fw\"", "\"stm32\""}) EXPECT_NE(e.find(name), std::string::npos) << name << e;
}

TEST_F(BuildOptionsTest, CXX013_S08_PresetCxxProfilingKeepsFramePointersAndDebugInformation) {
    auto r = evaluate({"app@profiling"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const char* name : {"lib@profiling", "app@profiling"}) {
        auto cs = commands(r, name, "cxx.compile");
        ASSERT_FALSE(cs.empty()) << name;
        for (const auto& c : cs) EXPECT_NE(c.find(" -g -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer "), std::string::npos) << name << c;
    }
}

TEST_F(BuildOptionsTest, CXX013_S09_HardenedAndUnhardenedBuildsDontShareObjects) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto first = run({"app"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    replace("jolt.build", "  use rule.cxx.executable\n", "  use preset.cxx.hardened\n  use rule.cxx.executable\n");
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.compile"), 1u) << printed;
    EXPECT_EQ(ranOf(again, "app@linux-amd64-gcc", "cxx.link"), 1u) << printed;
    EXPECT_EQ(ranOf(again, "lib@linux-amd64-gcc", "cxx.compile"), 0u) << printed;
    EXPECT_EQ(ranOf(again, "lib@linux-amd64-gcc", "cxx.archive"), 0u) << printed;
}

// Rule 11: the params don't reach the projects of rule.cmake and
// rule.meson, whose families don't have them: a configuration's preset
// leaves them out (DSL-020 rule 8).
TEST_F(BuildOptionsTest, CXX013_TheParamsDontReachCmakeOrMeson) {
    write("jolt.build", "task ext {\n  use rule.cmake\n}\n");
    write("CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(ext C)\n");
    replace("jolt.workspace", "  use preset.cxx.lto\n}\n\nconfig linux-amd64-clang", "  use preset.cxx.lto\n  use preset.cxx.hardened\n}\n\nconfig linux-amd64-clang");
    auto r = evaluate({"ext@lto"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "ext@lto");
    ASSERT_TRUE(i);
    for (const auto& j : i->jobs) {
        std::string all;
        for (const auto& a : j.run) {
            for (const auto& seg : a.segments) all += seg.text + " ";
        }
        EXPECT_EQ(all.find("-flto"), std::string::npos) << j.kind << all;
        EXPECT_EQ(all.find("stack-protector"), std::string::npos) << j.kind << all;
    }
}

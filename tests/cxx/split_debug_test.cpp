// cxx.split_debug and cxx.compress_debug in cxx.link's command for gcc,
// clang and msvc on ELF, PE and macOS (CXX-015 rules 3 to 8, CXX-004 rule
// 14), and the split helper's pieces: the build ID of an ELF file, its
// .build-id path and objcopy's zstd support.
#include "cxx/primitives.hpp"
#include "cxx/splitdebug.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "gcc", std::string os = "linux", std::string arch = "amd64") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = std::move(os);
    c.target_arch = std::move(arch);
    c.exec_os = c.target_os == "none" ? std::string("linux") : c.target_os;
    c.task_dir = "app";
    c.task_name = "app";
    c.config_name = c.target_os + "-" + c.target_arch + "-" + c.toolchain;
    return c;
}

std::string shown(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) {
        if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
        if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        if (seg.kind == dsl::Segment::Kind::path) s += "<" + seg.text + ">";
    }
    return s;
}

// Each step of the command as one string; one step for a command without
// steps.
std::vector<std::string> steps(const cxx::Command& c) {
    std::vector<std::string> out;
    std::size_t at = 0;
    auto take = [&](std::size_t n) {
        std::string s;
        for (std::size_t k = at; k < at + n && k < c.run.size(); ++k) s += " " + shown(c.run[k]);
        at += n;
        out.push_back(s + " ");
    };
    if (c.steps.empty()) take(c.run.size());
    for (const auto& [name, n] : c.steps) take(n);
    return out;
}

std::vector<std::string> names(const cxx::Command& c) {
    std::vector<std::string> out;
    for (const auto& [name, n] : c.steps) out.push_back(name);
    return out;
}

cxx::Command link(const cxx::Context& ctx, bool split, bool compress = true, bool debug = true, const std::string& type = "executable") {
    cxx::FieldValues f{{"objects", Value::List({Value::Path("app/a.o")})},
                       {"type", Value::String(type)},
                       {"debug_info", Value::Bool(debug)},
                       {"split_debug", Value::Bool(split)},
                       {"compress_debug", Value::Bool(compress)},
                       {"ldflags", Value::List({Value::String("-Wl,--as-needed")})}};
    auto r = cxx::Translate("cxx.link", f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) ADD_FAILURE() << *e;
    return std::get_if<cxx::Command>(&r) ? std::get<cxx::Command>(r) : cxx::Command{};
}

bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }

}  // namespace

// Rule 4: an ELF link gets --build-id=sha1, then the helper's step, which
// runs objcopy into app.debug and its copy below .build-id.
TEST(CxxSplitDebug, CXX015_S01_AnElfLinkSplitsWithObjcopyAndABuildId) {
    for (const char* tc : {"gcc", "clang"}) {
        SCOPED_TRACE(tc);
        auto c = link(context(tc), true);
        EXPECT_EQ(names(c), (std::vector<std::string>{"link", "split"}));
        auto s = steps(c);
        ASSERT_EQ(s.size(), 2u);
        EXPECT_TRUE(has(s[0], "-Wl,--build-id=sha1")) << s[0];
        // The link's ldflags stay last in its own step (CXX-004 rule 14).
        EXPECT_TRUE(s[0].ends_with(" -Wl,--as-needed ")) << s[0];
        EXPECT_EQ(s[1], " ${cxx.split_helper} --objcopy=${toolchain.objcopy} --compress --build-id-dir=${out}/.build-id ${out}/app ${out}/app.debug ");
        EXPECT_EQ(c.outputs, (std::vector<std::string>{"app", "app.debug", ".build-id/"}));
        // The link group and the libraries of pkg-config go before the
        // link's ldflags, in its own step.
        auto at = cxx::LinkLibsAt(std::span<const Value>(c.run).first(c.steps[0].second), 1);
        ASSERT_TRUE(at);
        EXPECT_EQ(at->at, c.steps[0].second - 1);
    }
}

TEST(CxxSplitDebug, CXX015_S03_ASharedLibrarySplitsIntoItsOwnDebugFile) {
    auto c = link(context(), true, true, true, "shared");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"libapp.so", "libapp.so.debug", ".build-id/"}));
    auto s = steps(c);
    ASSERT_EQ(s.size(), 2u);
    EXPECT_TRUE(s[1].ends_with(" ${out}/libapp.so ${out}/libapp.so.debug ")) << s[1];
    // A bare-metal ELF program too (rule 4: os none).
    auto fw = link(context("gcc", "none", "armv7em"), true);
    EXPECT_TRUE(has(steps(fw)[0], "-Wl,--build-id=sha1"));
    EXPECT_EQ(fw.outputs, (std::vector<std::string>{"app", "app.debug", ".build-id/"}));
}

// Rule 2: without debug information, nothing to split; rule 1: without
// split_debug, compress_debug changes nothing.
TEST(CxxSplitDebug, CXX015_S05_NoDebugInformationOrNoSplitDebugLeavesTheLinkAsItIs) {
    const auto plain = steps(link(context(), false));
    ASSERT_EQ(plain.size(), 1u);
    EXPECT_EQ(plain[0].find("build-id"), std::string::npos);
    EXPECT_EQ(steps(link(context(), false, false)), plain);
    auto nodebug = link(context(), true, true, false);
    EXPECT_TRUE(nodebug.steps.empty());
    EXPECT_EQ(nodebug.outputs, (std::vector<std::string>{"app"}));
    EXPECT_EQ(steps(nodebug), steps(link(context(), false, true, false)));
}

TEST(CxxSplitDebug, CXX015_S06_CompressDebugFalseLeavesOutCompress) {
    auto s = steps(link(context(), true, false));
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[1], " ${cxx.split_helper} --objcopy=${toolchain.objcopy} --build-id-dir=${out}/.build-id ${out}/app ${out}/app.debug ");
}

// Rule 5: a PE file of MinGW's gcc or clang, without a build ID; a DLL's
// import library unchanged.
TEST(CxxSplitDebug, CXX015_WindowsWithGccSplitsWithoutABuildId) {
    auto exe = link(context("gcc", "windows"), true);
    auto s = steps(exe);
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(s[0].find("build-id"), std::string::npos) << s[0];
    EXPECT_EQ(s[1], " ${cxx.split_helper} --objcopy=${toolchain.objcopy} --compress ${out}/app.exe ${out}/app.exe.debug ");
    EXPECT_EQ(exe.outputs, (std::vector<std::string>{"app.exe", "app.exe.debug"}));
    auto dll = link(context("clang", "windows"), true, true, true, "shared");
    EXPECT_EQ(dll.outputs, (std::vector<std::string>{"app.dll", "app.lib", "app.dll.debug"}));
}

// Rule 6, S08 at the argument level: dsymutil into app.dSYM, then strip
// -S; the link records its objects' paths relative to its directory.
TEST(CxxSplitDebug, CXX015_S08_OnMacosTheDebugInformationIsADsymBundle) {
    auto c = link(context("clang", "macos", "arm64"), true);
    EXPECT_EQ(names(c), (std::vector<std::string>{"link", "dsymutil", "strip"}));
    auto s = steps(c);
    ASSERT_EQ(s.size(), 3u);
    EXPECT_TRUE(has(s[0], "-Wl,-oso_prefix,.")) << s[0];
    EXPECT_TRUE(has(s[0], "-Wl,-reproducible")) << s[0];
    EXPECT_EQ(s[0].find("build-id"), std::string::npos) << s[0];
    EXPECT_EQ(s[1], " ${toolchain.dsymutil} ${out}/app -o ${out}/app.dSYM ");
    EXPECT_EQ(s[2], " ${toolchain.strip} -S ${out}/app ");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"app", "app.dSYM/"}));
    // compress_debug doesn't change the bundle (rule 8).
    EXPECT_EQ(steps(link(context("clang", "macos", "arm64"), true, false)), s);
    auto lib = link(context("clang", "macos", "arm64"), true, true, true, "shared");
    EXPECT_EQ(lib.outputs, (std::vector<std::string>{"libapp.dylib", "libapp.dylib.dSYM/"}));
}

// Rule 7: with msvc the link's PDB is the debug information; the rules
// move it into the debug artifact, and the command doesn't change.
TEST(CxxSplitDebug, CXX015_S07_MsvcKeepsItsPdbAndCommand) {
    auto split = link(context("msvc", "windows"), true);
    auto plain = link(context("msvc", "windows"), false, false);
    EXPECT_TRUE(split.steps.empty());
    EXPECT_EQ(steps(split), steps(plain));
    EXPECT_EQ(split.outputs, (std::vector<std::string>{"app.exe", "app.pdb"}));
    EXPECT_TRUE(has(steps(split)[0], "/PDBALTPATH:%_PDB%"));
}

// Rule 9: the programs a split needs of the toolchain.
TEST(CxxSplitDebug, CXX015_S11_TheProgramsASplitNeeds) {
    cxx::FieldValues split{{"split_debug", Value::Bool(true)}, {"debug_info", Value::Bool(true)}};
    cxx::FieldValues nodebug{{"split_debug", Value::Bool(true)}, {"debug_info", Value::Bool(false)}};
    EXPECT_EQ(cxx::SplitDebugPrograms("gcc", "linux", split), (std::vector<std::string>{"objcopy"}));
    EXPECT_EQ(cxx::SplitDebugPrograms("clang", "windows", split), (std::vector<std::string>{"objcopy"}));
    EXPECT_EQ(cxx::SplitDebugPrograms("clang", "macos", split), (std::vector<std::string>{"dsymutil", "strip"}));
    EXPECT_TRUE(cxx::SplitDebugPrograms("msvc", "windows", split).empty());
    EXPECT_TRUE(cxx::SplitDebugPrograms("gcc", "linux", nodebug).empty());
    EXPECT_TRUE(cxx::SplitDebugPrograms("gcc", "linux", {}).empty());
}

namespace {

// A minimal ELF file with one SHT_NOTE section holding notes, 64 bits
// little-endian or 32 bits big-endian.
std::string elfWithNotes(const std::string& notes, bool wide, bool big) {
    auto put = [&](std::string& b, std::size_t at, std::uint64_t v, int n) {
        if (b.size() < at + n) b.resize(at + n);
        for (int k = 0; k < n; ++k) b[at + (big ? n - 1 - k : k)] = static_cast<char>(v >> (8 * k) & 0xff);
    };
    std::string f = std::string("\x7f" "ELF", 4) + char(wide ? 2 : 1) + char(big ? 2 : 1) + char(1);
    const std::size_t ehsize = wide ? 64 : 52, shentsize = wide ? 64 : 40;
    f.resize(ehsize);
    const std::size_t notesAt = ehsize, shoff = notesAt + notes.size();
    f += notes;
    f.resize(shoff + 2 * shentsize);
    put(f, wide ? 0x28 : 0x20, shoff, wide ? 8 : 4);
    put(f, wide ? 0x3a : 0x2e, shentsize, 2);
    put(f, wide ? 0x3c : 0x30, 2, 2);
    const std::size_t h = shoff + shentsize;  // section 1; section 0 is null
    put(f, h + 4, 7, 4);                      // SHT_NOTE
    put(f, h + (wide ? 24 : 16), notesAt, wide ? 8 : 4);
    put(f, h + (wide ? 32 : 20), notes.size(), wide ? 8 : 4);
    return f;
}

std::string note(const std::string& name, std::uint32_t type, const std::string& desc, bool big) {
    std::string n;
    auto word = [&](std::uint32_t v) {
        for (int k = 0; k < 4; ++k) n += static_cast<char>(v >> (8 * (big ? 3 - k : k)) & 0xff);
    };
    word(static_cast<std::uint32_t>(name.size() + 1));
    word(static_cast<std::uint32_t>(desc.size()));
    word(type);
    n += name + '\0';
    while (n.size() % 4) n += '\0';
    n += desc;
    while (n.size() % 4) n += '\0';
    return n;
}

}  // namespace

TEST(CxxSplitDebug, CXX015_TheBuildIdIsTheGnuBuildIdNote) {
    const std::string id = "\x12\x34\xab\xcd\xef";
    for (bool wide : {true, false}) {
        for (bool big : {false, true}) {
            SCOPED_TRACE(std::to_string(wide) + std::to_string(big));
            // An ABI tag note first, then the build ID.
            const std::string f = elfWithNotes(note("GNU", 1, std::string(16, '\0'), big) + note("GNU", 3, id, big), wide, big);
            EXPECT_EQ(cxx::ElfBuildId(f), std::optional<std::string>("1234abcdef"));
        }
    }
    EXPECT_EQ(cxx::ElfBuildId(elfWithNotes(note("GNU", 1, "abcd", false), true, false)), std::nullopt);
    EXPECT_EQ(cxx::ElfBuildId("MZ not ELF"), std::nullopt);
    EXPECT_EQ(cxx::BuildIdPath("1234abcdef"), std::optional<std::string>("12/34abcdef.debug"));
    EXPECT_EQ(cxx::BuildIdPath("12"), std::nullopt);
}

// Rule 8: zstd when objcopy's --help lists it among the formats of
// --compress-debug-sections.
TEST(CxxSplitDebug, CXX015_S06_ObjcopyReportsZstdInItsHelp) {
    EXPECT_TRUE(cxx::ObjcopySupportsZstd("  --compress-debug-sections[={none|zlib|zlib-gnu|zlib-gabi|zstd}]\n"
                                         "                                   Compress DWARF debug sections\n"));
    EXPECT_FALSE(cxx::ObjcopySupportsZstd("  --compress-debug-sections[={none|zlib|zlib-gnu|zlib-gabi}]\n"
                                          "                                   Compress DWARF debug sections\n"
                                          "  --decompress-debug-sections   Decompress DWARF debug sections using zlib\n"
                                          "  --elf-stt-common=[yes|no]     Generate ELF common symbols with STT_COMMON\n"));
    EXPECT_TRUE(cxx::ObjcopySupportsZstd("  --compress-debug-sections=<format>\n"
                                         "                          Compress DWARF debug sections using specified format. Supported formats: zlib, zstd. "
                                         "Select zlib if <format> is omitted\n"));
    EXPECT_FALSE(cxx::ObjcopySupportsZstd("usage: objcopy <in> <out>\n"));
}

TEST(CxxSplitDebug, SANDBOX001_S39_OnlyDsymutilsSearchForABundleIsNoViolation) {
    const std::string linked = "/Users/u/cache/jobs/1/out/app";
    for (const char* d : {"/", "/Users", "/Users/u/cache", "/Users/u/cache/jobs/1", "/Users/u/cache/jobs/1/out"}) {
        EXPECT_TRUE(cxx::IsBundleSearch("list", d, linked)) << d;
        EXPECT_FALSE(cxx::IsBundleSearch("read", d, linked)) << d;
    }
    for (const char* d : {"/Users/u/cach", "/Users/u/cache/jobs/2", "/Users/u/ws", "/Users/u/cache/jobs/1/out/app"}) {
        EXPECT_FALSE(cxx::IsBundleSearch("list", d, linked)) << d;
    }
}

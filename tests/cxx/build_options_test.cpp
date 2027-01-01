// cxx.lto, cxx.hardening and cxx.frame_pointers in the C/C++ primitives'
// commands for gcc, clang and msvc: their flags, where they go, the LTO
// archiver, and the error of hardening on a bare-metal configuration
// (CXX-013, CXX-004 rules 11, 13 and 14).
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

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

// The command as one string: text as is, ${placeholder} and <path>.
std::string args(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) {
        s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == dsl::Segment::Kind::path) s += "<" + seg.text + ">";
        }
    }
    return s + " ";
}

std::string translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) return "(error " + *e + ")";
    return args(std::get<cxx::Command>(r));
}

struct Options {
    bool lto = false, hardening = false, frame_pointers = false;
};

Options lto() { return {.lto = true}; }
Options hardened() { return {.hardening = true}; }
Options profiling() { return {.frame_pointers = true}; }

void set(cxx::FieldValues& f, const Options& o) {
    f["lto"] = Value::Bool(o.lto);
    f["hardening"] = Value::Bool(o.hardening);
    f["frame_pointers"] = Value::Bool(o.frame_pointers);
}

// A compile of source as rule.cxx.executable gives it (executable), or as
// rule.cxx.library does, with pic for a shared library's.
cxx::FieldValues compileOf(const std::string& source, const Options& o, bool executable = true, const std::string& optimize = "speed") {
    cxx::FieldValues f{{"source", Value::Path(source)}, {"optimize", Value::String(optimize)}, {"executable", Value::Bool(executable)},
                       {"defines", Value::List({Value::String("APP")})}};
    set(f, o);
    return f;
}

cxx::FieldValues linkOf(const Options& o, const std::string& type = "executable") {
    cxx::FieldValues f{{"objects", Value::List({Value::Path("app/a.o")})},
                       {"type", Value::String(type)},
                       {"libs", Value::List({Value::String("m")})},
                       {"ldflags", Value::List({Value::String("-Wl,--as-needed")})}};
    set(f, o);
    return f;
}

cxx::FieldValues archiveOf(bool withLto) {
    return {{"objects", Value::List({Value::Path("lib/a.o")})}, {"name", Value::String("lib")}, {"lto", Value::Bool(withLto)}};
}

bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }

// Where arg is in command; npos if it isn't.
std::size_t at(const std::string& command, const std::string& arg) { return command.find(" " + arg + " "); }

}  // namespace

// Rule 2: gcc compiles and links with -flto=auto.
TEST(CXX013, S01_LtoWithGcc) {
    std::string c = translate("cxx.compile", compileOf("app/main.cpp", lto()));
    EXPECT_TRUE(has(c, "-flto=auto")) << c;
    std::string l = translate("cxx.link", linkOf(lto()));
    EXPECT_TRUE(has(l, "-flto=auto")) << l;
    EXPECT_FALSE(has(l, "-fuse-ld=lld")) << l;
    // Shared libraries too.
    EXPECT_TRUE(has(translate("cxx.link", linkOf(lto(), "shared")), "-flto=auto"));
    EXPECT_FALSE(has(l, "-flto-partition=none")) << l;
}

// Rule 2 on macOS: GCC's link runs neither make nor dsymutil, which no job
// of its toolchain may run.
TEST(CXX013, LtoWithGccOnMacosRunsNoMakeAndNoDsymutil) {
    auto f = linkOf(lto());
    f["debug_info"] = Value::Bool(true);
    std::string l = translate("cxx.link", f, context("gcc", "macos", "arm64"));
    EXPECT_NE(l.find(" -flto=auto -flto-partition=none "), std::string::npos) << l;
    EXPECT_FALSE(has(l, "-g")) << l;
    EXPECT_EQ(l.find("-oso_prefix"), std::string::npos) << l;
    EXPECT_TRUE(has(l, "-Wl,-reproducible")) << l;
    // Without LTO, and with clang, the debug information's as before.
    f["lto"] = Value::Bool(false);
    EXPECT_TRUE(has(translate("cxx.link", f, context("gcc", "macos", "arm64")), "-g"));
    f["lto"] = Value::Bool(true);
    l = translate("cxx.link", f, context("clang", "macos", "arm64"));
    EXPECT_TRUE(has(l, "-g")) << l;
    EXPECT_NE(l.find("-oso_prefix"), std::string::npos) << l;
}

// Rule 3: the archive of LTO objects with the LTO archiver, gcc-ar or
// llvm-ar, which the machine substitutes, in deterministic mode; without
// lto, ar.
TEST(CXX013, S01_LtoArchivesWithTheLtoArchiver) {
    for (const char* tc : {"gcc", "clang"}) {
        std::string a = translate("cxx.archive", archiveOf(true), context(tc));
        EXPECT_NE(a.find(" ${toolchain.lto_ar} rcsD "), std::string::npos) << tc << a;
        std::string plain = translate("cxx.archive", archiveOf(false), context(tc));
        EXPECT_NE(plain.find(" ${toolchain.ar} rcsD "), std::string::npos) << tc << plain;
    }
}

// Rule 2: clang compiles and links with ThinLTO, and links with lld on
// Linux and Windows.
TEST(CXX013, S03_ClangUsesThinLtoAndLld) {
    std::string c = translate("cxx.compile", compileOf("app/main.cpp", lto()), context("clang"));
    EXPECT_TRUE(has(c, "-flto=thin")) << c;
    for (const char* os : {"linux", "windows"}) {
        std::string l = translate("cxx.link", linkOf(lto()), context("clang", os));
        EXPECT_NE(l.find(" -flto=thin -fuse-ld=lld "), std::string::npos) << os << l;
    }
    std::string mac = translate("cxx.link", linkOf(lto()), context("clang", "macos", "arm64"));
    EXPECT_TRUE(has(mac, "-flto=thin")) << mac;
    EXPECT_FALSE(has(mac, "-fuse-ld=lld")) << mac;
}

// Rule 2: msvc /GL, /LTCG to the link and to lib.exe.
TEST(CXX013, LtoWithMsvc) {
    const auto msvc = context("msvc", "windows");
    EXPECT_TRUE(has(translate("cxx.compile", compileOf("app/main.cpp", lto()), msvc), "/GL"));
    EXPECT_TRUE(has(translate("cxx.link", linkOf(lto()), msvc), "/LTCG"));
    EXPECT_TRUE(has(translate("cxx.archive", archiveOf(true), msvc), "/LTCG"));
    EXPECT_FALSE(has(translate("cxx.archive", archiveOf(false), msvc), "/LTCG"));
}

// Rule 4 with gcc on Linux amd64: an executable's compile, in the order of
// the scenario, and its link.
TEST(CXX013, S04_HardeningALinuxExecutable) {
    std::string c = translate("cxx.compile", compileOf("app/main.cpp", hardened()));
    EXPECT_NE(c.find(" -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3 -D_GLIBCXX_ASSERTIONS -fcf-protection=full -fPIE "),
              std::string::npos)
        << c;
    EXPECT_FALSE(has(c, "-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST")) << c;
    std::string l = translate("cxx.link", linkOf(hardened()));
    EXPECT_NE(l.find(" -pie -Wl,-z,relro,-z,now "), std::string::npos) << l;
}

// Rule 4: a static library's compiles -fPIC, a shared library's (pic) get
// it once from pic; a shared library's link relro but no -pie; C sources
// no _GLIBCXX_ASSERTIONS; clang adds libc++'s hardening mode.
TEST(CXX013, HardeningLibrariesCAndClang) {
    std::string st = translate("cxx.compile", compileOf("app/lib.cpp", hardened(), false));
    EXPECT_TRUE(has(st, "-fPIC")) << st;
    EXPECT_FALSE(has(st, "-fPIE")) << st;
    auto sharedCompile = compileOf("app/lib.cpp", hardened(), false);
    sharedCompile["pic"] = Value::Bool(true);
    std::string sh = translate("cxx.compile", sharedCompile);
    EXPECT_EQ(sh.find("-fPIC"), sh.rfind("-fPIC")) << sh;
    std::string sl = translate("cxx.link", linkOf(hardened(), "shared"));
    EXPECT_TRUE(has(sl, "-Wl,-z,relro,-z,now")) << sl;
    EXPECT_FALSE(has(sl, "-pie")) << sl;
    std::string c = translate("cxx.compile", compileOf("app/util.c", hardened()));
    EXPECT_TRUE(has(c, "-fstack-protector-strong")) << c;
    EXPECT_FALSE(has(c, "-D_GLIBCXX_ASSERTIONS")) << c;
    std::string clang = translate("cxx.compile", compileOf("app/main.cpp", hardened()), context("clang"));
    EXPECT_NE(clang.find(" -D_GLIBCXX_ASSERTIONS -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST -fcf-protection=full -fPIE "), std::string::npos)
        << clang;
}

// Rule 4: arm64 Linux gets branch protection, not cf-protection; macOS and
// Windows get no PIE or relro flag.
TEST(CXX013, HardeningByArchAndOs) {
    std::string arm = translate("cxx.compile", compileOf("app/main.cpp", hardened()), context("gcc", "linux", "arm64"));
    EXPECT_TRUE(has(arm, "-mbranch-protection=standard")) << arm;
    EXPECT_FALSE(has(arm, "-fcf-protection=full")) << arm;
    for (auto ctx : {context("clang", "macos", "arm64"), context("gcc", "windows")}) {
        std::string c = translate("cxx.compile", compileOf("app/main.cpp", hardened()), ctx);
        EXPECT_TRUE(has(c, "-fstack-protector-strong")) << c;
        EXPECT_FALSE(has(c, "-fPIE")) << c;
        EXPECT_FALSE(has(c, "-mbranch-protection=standard")) << c;
        std::string l = translate("cxx.link", linkOf(hardened()), ctx);
        EXPECT_FALSE(has(l, "-pie")) << l;
        EXPECT_EQ(l.find("relro"), std::string::npos) << l;
    }
    EXPECT_TRUE(has(translate("cxx.compile", compileOf("app/main.cpp", hardened()), context("gcc", "windows")), "-fcf-protection=full"));
}

// Rule 4: with optimize off, no _FORTIFY_SOURCE.
TEST(CXX013, S05_HardeningWithoutOptimizationLeavesOutFortifySource) {
    std::string c = translate("cxx.compile", compileOf("app/main.cpp", hardened(), true, "off"));
    EXPECT_TRUE(has(c, "-fstack-protector-strong")) << c;
    EXPECT_EQ(c.find("_FORTIFY_SOURCE"), std::string::npos) << c;
    EXPECT_TRUE(has(translate("cxx.compile", compileOf("app/main.cpp", hardened(), true, "debug")), "-D_FORTIFY_SOURCE=3"));
}

// Rule 5: msvc's compile and link flags, /CETCOMPAT on amd64 only.
TEST(CXX013, S06_HardeningWithMsvc) {
    const auto msvc = context("msvc", "windows");
    std::string c = translate("cxx.compile", compileOf("app/main.cpp", hardened()), msvc);
    EXPECT_NE(c.find(" /GS /guard:cf "), std::string::npos) << c;
    std::string l = translate("cxx.link", linkOf(hardened()), msvc);
    EXPECT_NE(l.find(" /guard:cf /DYNAMICBASE /HIGHENTROPYVA /CETCOMPAT "), std::string::npos) << l;
    std::string arm = translate("cxx.link", linkOf(hardened()), context("msvc", "windows", "arm64"));
    EXPECT_NE(arm.find(" /guard:cf /DYNAMICBASE /HIGHENTROPYVA "), std::string::npos) << arm;
    EXPECT_FALSE(has(arm, "/CETCOMPAT")) << arm;
}

// Rule 6: an evaluation error naming the task and the configuration.
TEST(CXX013, S07_HardeningABareMetalProgramIsAnError) {
    auto ctx = context("gcc", "none", "armv7em");
    ctx.task_name = "fw";
    ctx.config_name = "stm32";
    for (const auto& [kind, f] : {std::pair{std::string("cxx.compile"), compileOf("fw/main.c", hardened())}, {"cxx.link", linkOf(hardened())}}) {
        std::string e = translate(kind, f, ctx);
        EXPECT_TRUE(e.starts_with("(error ")) << kind << e;
        EXPECT_NE(e.find("\"fw\""), std::string::npos) << e;
        EXPECT_NE(e.find("\"stm32\""), std::string::npos) << e;
    }
    // lto and frame pointers are fine there.
    Options both{.lto = true, .frame_pointers = true};
    EXPECT_FALSE(translate("cxx.compile", compileOf("fw/main.c", both), ctx).starts_with("(error "));
}

// Rule 7: frame pointers, the leaf ones on amd64 and arm64; once with
// sanitizers; nothing with msvc.
TEST(CXX013, S08_FramePointers) {
    auto f = compileOf("app/main.cpp", profiling());
    f["debug_info"] = Value::Bool(true);
    std::string c = translate("cxx.compile", f);
    EXPECT_NE(c.find(" -g -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer "), std::string::npos) << c;
    std::string riscv = translate("cxx.compile", compileOf("app/main.cpp", profiling()), context("gcc", "linux", "riscv64"));
    EXPECT_TRUE(has(riscv, "-fno-omit-frame-pointer")) << riscv;
    EXPECT_FALSE(has(riscv, "-mno-omit-leaf-frame-pointer")) << riscv;
    auto sanitized = compileOf("app/main.cpp", profiling());
    sanitized["sanitizers"] = Value::List({Value::String("address")});
    std::string s = translate("cxx.compile", sanitized);
    EXPECT_EQ(s.find("-fno-omit-frame-pointer"), s.rfind("-fno-omit-frame-pointer")) << s;
    EXPECT_TRUE(has(s, "-mno-omit-leaf-frame-pointer")) << s;
    std::string msvc = translate("cxx.compile", compileOf("app/main.cpp", profiling()), context("msvc", "windows"));
    EXPECT_EQ(msvc.find("omit"), std::string::npos) << msvc;
    EXPECT_EQ(msvc.find("/Oy"), std::string::npos) << msvc;
    // The links get nothing.
    EXPECT_EQ(translate("cxx.link", linkOf(profiling())), translate("cxx.link", linkOf({})));
}

// Rule 8 and CXX-004 rules 11 and 14: compile flags after pic, visibility
// and the sanitizers, before the defines and flags; link flags after the
// libs and before the ldflags.
TEST(CXX013, FlagsComeWhereCxx004PutsThem) {
    auto f = compileOf("app/main.cpp", {.lto = true, .hardening = true, .frame_pointers = true});
    f["visibility"] = Value::String("hidden");
    f["flags"] = Value::List({Value::String("-U_FORTIFY_SOURCE")});
    std::string c = translate("cxx.compile", f);
    EXPECT_LT(at(c, "-fvisibility=hidden"), at(c, "-flto=auto")) << c;
    EXPECT_LT(at(c, "-flto=auto"), at(c, "-fstack-protector-strong")) << c;
    EXPECT_LT(at(c, "-fPIE"), at(c, "-fno-omit-frame-pointer")) << c;
    EXPECT_LT(at(c, "-mno-omit-leaf-frame-pointer"), at(c, "-DAPP")) << c;
    EXPECT_LT(at(c, "-D_FORTIFY_SOURCE=3"), c.rfind(" -U_FORTIFY_SOURCE ")) << c;
    std::string l = translate("cxx.link", linkOf({.lto = true, .hardening = true}));
    EXPECT_LT(at(l, "-Wl,--end-group"), at(l, "-flto=auto")) << l;
    EXPECT_LT(at(l, "-lm"), at(l, "-flto=auto")) << l;
    EXPECT_LT(at(l, "-Wl,-z,relro,-z,now"), at(l, "-Wl,--as-needed")) << l;
    std::string ml = translate("cxx.link", linkOf({.lto = true, .hardening = true}), context("msvc", "windows"));
    EXPECT_LT(at(ml, "m.lib"), at(ml, "/LTCG")) << ml;
    EXPECT_LT(at(ml, "/CETCOMPAT"), at(ml, "-Wl,--as-needed")) << ml;
}

// Rule 9: they are part of the commands, so of the fingerprints; with all
// three false nothing changes.
TEST(CXX013, S09_TheyCountInTheCommands) {
    cxx::FieldValues none{{"source", Value::Path("app/main.cpp")}, {"optimize", Value::String("speed")}, {"executable", Value::Bool(true)},
                          {"defines", Value::List({Value::String("APP")})}};
    EXPECT_EQ(translate("cxx.compile", compileOf("app/main.cpp", {})), translate("cxx.compile", none));
    for (const auto& o : {lto(), hardened(), profiling()}) {
        EXPECT_NE(translate("cxx.compile", compileOf("app/main.cpp", o)), translate("cxx.compile", compileOf("app/main.cpp", {})));
    }
    EXPECT_NE(translate("cxx.link", linkOf(lto())), translate("cxx.link", linkOf({})));
    EXPECT_NE(translate("cxx.link", linkOf(hardened())), translate("cxx.link", linkOf({})));
    EXPECT_NE(translate("cxx.archive", archiveOf(true)), translate("cxx.archive", archiveOf(false)));
}

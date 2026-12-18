// The C/C++ primitives' commands for msvc (CXX-004), with a toolchain from a
// task (DSL-016), and what depends on its programs (CXX-001 rule 3).
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context msvc(const std::string& task = "lib") {
    cxx::Context c;
    c.toolchain = "msvc";
    c.target_os = "windows";
    c.exec_os = "linux";
    c.task_dir = "lib";
    c.task_name = task;
    c.toolchain_incpaths = {Value::Generated("sdk/tree#0", "tree/VC/include"), Value::Generated("sdk/tree#0", "tree/ucrt")};
    c.toolchain_libpaths = {Value::Generated("sdk/tree#0", "tree/VC/lib/x64")};
    return c;
}

// The command as one string: text as is, ${placeholder} and <path>.
std::string args(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) {
        if (!s.empty()) s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == dsl::Segment::Kind::path) s += "<" + seg.text + ">";
        }
    }
    return s;
}

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

std::string error(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    ADD_FAILURE() << "no error";
    return {};
}

cxx::FieldValues compileFields() {
    return {
        {"source", Value::Path("lib/src/a.cpp")},
        {"std", Value::String("c++20")},
        {"optimize", Value::String("speed")},
        {"debug_info", Value::Bool(true)},
        {"warnings", Value::String("error")},
        {"defines", Value::List({Value::String("X=1")})},
        {"incpaths", Value::List({Value::Path("lib/include")})},
        {"flags", Value::List({Value::String("/GR-")})},
    };
}

}  // namespace

TEST(CXX004, S01_TheSameSettingsBecomeMsvcsArgumentsInOrder) {
    auto c = translate("cxx.compile", compileFields(), msvc());
    EXPECT_EQ(args(c),
              "${toolchain.cl} /nologo /TP /std:c++20 /O2 /Z7 /W4 /WX /DX=1 /I<lib/include> ${toolchain.sysinclude}<tree/VC/include> "
              "${toolchain.sysinclude}<tree/ucrt> /showIncludes ${toolchain.pathmap}${ws}=/jolt/ws ${toolchain.pathmap}${out}=/jolt/out "
              "${toolchain.pathmap}${deps}=/jolt/deps ${toolchain.pathmap}${tmp}=/jolt/tmp ${toolchain.pathmap}${home}=/jolt/home "
              "${toolchain.no_command_line} ${toolchain.object_name}/jolt/out/src/a.cpp.obj /Brepro /GR- /c /Fo${out}/src/a.cpp.obj ${toolchain.inputs} <lib/src/a.cpp>");
    // The object is named after the source with .obj (CXX-004 rule 2).
    EXPECT_EQ(c.outputs, std::vector<std::string>{"src/a.cpp.obj"});
    // The flags of system libraries go before the raw flags (CXX-002 rule 5).
    auto at = cxx::FlagsAt("cxx.compile", c.run, 1);
    ASSERT_TRUE(at.has_value());
    EXPECT_EQ(c.run[*at].Plain(), "/GR-");
}

TEST(CXX001, MsvcOnAWindowsMachineMapsToJ) {
    auto ctx = msvc();
    ctx.exec_os = "windows";
    std::string a = args(translate("cxx.compile", compileFields(), ctx));
    EXPECT_NE(a.find("${toolchain.pathmap}${ws}=J:\\ws"), std::string::npos) << a;
    EXPECT_NE(a.find("${toolchain.pathmap}${out}=J:\\out"), std::string::npos) << a;
    EXPECT_NE(a.find("${toolchain.object_name}J:\\out\\src\\a.cpp.obj"), std::string::npos) << a;
    cxx::FieldValues link{{"objects", Value::List({Value::Generated("lib/cxx.compile#0", "a.cpp.obj")})}, {"debug_info", Value::Bool(true)}};
    a = args(translate("cxx.link", link, ctx));
    EXPECT_NE(a.find("${toolchain.pdbsourcepath}J:\\ws\\lib"), std::string::npos) << a;
}

TEST(CXX004, MsvcStdOptimizeDebugInfoAndWarnings) {
    auto f = compileFields();
    f["source"] = Value::Path("lib/a.c");
    f["std"] = Value::String("c17");
    f["optimize"] = Value::String("debug");
    f["warnings"] = Value::String("all");
    f["debug_info"] = Value::Bool(false);
    std::string a = args(translate("cxx.compile", f, msvc()));
    EXPECT_NE(a.find("/TC /std:c17 /Od /W4 /DX=1"), std::string::npos) << a;
    EXPECT_EQ(a.find("/Z7"), std::string::npos) << a;
    EXPECT_EQ(a.find("/WX"), std::string::npos) << a;
    f["std"] = Value::String("c11");
    f["optimize"] = Value::String("none");
    a = args(translate("cxx.compile", f, msvc()));
    EXPECT_NE(a.find("/TC /std:c11 /Od"), std::string::npos) << a;
    f = compileFields();
    f["std"] = Value::String("c++26");
    f["optimize"] = Value::String("size");
    a = args(translate("cxx.compile", f, msvc()));
    EXPECT_NE(a.find("/TP /std:c++latest /O1 /Z7"), std::string::npos) << a;
    f["std"] = Value::String("c++17");
    a = args(translate("cxx.compile", f, msvc()));
    EXPECT_NE(a.find("/TP /std:c++17"), std::string::npos) << a;
}

TEST(CXX004, S07_C23WithMsvcIsAnError) {
    auto f = compileFields();
    f["source"] = Value::Path("lib/a.c");
    f["std"] = Value::String("c23");
    std::string e = error("cxx.compile", f, msvc());
    EXPECT_NE(e.find("c23"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

TEST(CXX002, AssemblyWithMsvcIsAnErrorNamingTheFileAndTheToolchain) {
    auto f = compileFields();
    f["source"] = Value::Path("lib/start.S");
    f.erase("std");
    std::string e = error("cxx.compile", f, msvc());
    EXPECT_NE(e.find("start.S"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
}

TEST(CXX004, S08_MsvcLinksArchivesAndLibsWithoutALinkGroup) {
    cxx::FieldValues f{{"objects", Value::List({Value::Generated("app/cxx.compile#0", "main.cpp.obj")})},
                       {"archives", Value::List({Value::Generated("lib/cxx.archive#0", "lib.lib")})},
                       {"libs", Value::List({Value::String("z")})},
                       {"debug_info", Value::Bool(true)}};
    auto c = translate("cxx.link", f, msvc("app"));
    // An executable is <name>.exe on Windows (CXX-003 rule 2); with debug
    // information, its PDB follows (CXX-001 rule 3).
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"app.exe", "app.pdb"}));
    EXPECT_EQ(args(c), "${toolchain.link} /nologo /DEBUG /PDBALTPATH:%_PDB% ${toolchain.pdbsourcepath}/jolt/ws/lib /Brepro ${toolchain.link_pathmap}${ws}=/jolt/ws "
                       "${toolchain.link_pathmap}${out}=/jolt/out ${toolchain.link_pathmap}${deps}=/jolt/deps ${toolchain.link_pathmap}${tmp}=/jolt/tmp "
                       "${toolchain.link_pathmap}${home}=/jolt/home /LIBPATH:<tree/VC/lib/x64> /OUT:${out}/app.exe <main.cpp.obj> <lib.lib> z.lib");
}

TEST(CXX002, MsvcBuildsADllWithItsImportLibraryAndLinksDllsThroughTheirs) {
    cxx::FieldValues f{{"type", Value::String("shared")},
                       {"objects", Value::List({Value::Generated("util/cxx.compile#0", "u.cpp.obj")})},
                       {"shared_libs", Value::List({Value::Generated("base/cxx.link#0", "base.dll"), Value::Generated("base/cxx.link#0", "base.lib")})}};
    auto c = translate("cxx.link", f, msvc("util"));
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"util.dll", "util.lib"}));
    std::string a = args(c);
    EXPECT_NE(a.find("/DLL /IMPLIB:${out}/util.lib"), std::string::npos) << a;
    EXPECT_NE(a.find("/OUT:${out}/util.dll <u.cpp.obj> <base.lib>"), std::string::npos) << a;
    EXPECT_EQ(a.find("<base.dll>"), std::string::npos) << a;
}

TEST(CXX004, S06_MsvcArchivesWithLib) {
    cxx::FieldValues f{{"objects", Value::List({Value::Generated("lib/cxx.compile#0", "a.cpp.obj")})}};
    auto c = translate("cxx.archive", f, msvc());
    // <name>.lib (CXX-002 rule 7).
    EXPECT_EQ(c.outputs, std::vector<std::string>{"lib.lib"});
    EXPECT_EQ(args(c), "${toolchain.lib} /nologo ${toolchain.lib_brepro} /OUT:${out}/lib.lib <a.cpp.obj>");
}

TEST(CXX004, MsvcOptionsDependOnTheToolchainsPrograms) {
    cxx::MsvcFlavor microsoft, llvm{true, true, true};
    // CXX-001 rule 3: /pathmap, or clang-cl's prefix map.
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcPathmap, microsoft), "/pathmap:");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcPathmap, llvm), "/clang:-ffile-prefix-map=");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcSysInclude, microsoft), "/I");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcSysInclude, llvm), "/imsvc");
    // CXX-004 rule 13: no /Brepro for llvm-lib.
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcLibRepro, microsoft), "/Brepro");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcLibRepro, llvm), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcLinkPathmap, microsoft), "/pathmap:");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcLinkPathmap, llvm), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcNoCommandLine, microsoft), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcNoCommandLine, llvm), "/clang:-gno-codeview-command-line");
    // clang-cl's debug information names the object by the option's path,
    // which its prefix maps don't map.
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcObjectName, microsoft), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcObjectName, llvm), "/clang:-object-file-name=");
    // CXX-001 rule 3: lld-link records the fixed path of the link's
    // directory; Microsoft's link maps it with /pathmap.
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcPdbSourcePath, microsoft), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcPdbSourcePath, llvm), "/pdbsourcepath:");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcInputs, microsoft), "");
    EXPECT_EQ(cxx::MsvcOption(cxx::MsvcInputs, llvm), "--");
    EXPECT_EQ(cxx::MsvcOption("toolchain.cc", llvm), std::nullopt);
}

TEST(CXX004, S05_ShowIncludesLinesAreTakenOutOfTheOutput) {
    std::string out = "a.cpp\nNote: including file: /jolt/ws/lib/a.h\nNote: including file:  /sdk/VC/include/vcruntime.h\r\n"
                      "a.cpp(3,5): warning: unused variable 'x'\nNote: including file:   /sdk/VC/include/sal.h";
    auto files = cxx::TakeShowIncludes(out);
    EXPECT_EQ(files, (std::vector<std::string>{"/jolt/ws/lib/a.h", "/sdk/VC/include/vcruntime.h", "/sdk/VC/include/sal.h"}));
    EXPECT_EQ(out, "a.cpp\na.cpp(3,5): warning: unused variable 'x'\n");
}

// Coverage with msvc is an error of the task's evaluation, naming the task
// and the toolchain (COVERAGE-001 rule 2).
TEST(COVERAGE001, S12_CoverageWithMsvcIsAnEvaluationError) {
    auto ctx = msvc("lib");
    ctx.config_name = "windows-amd64-msvc-cov";
    auto f = compileFields();
    f["coverage"] = Value::Bool(true);
    const std::string e = error("cxx.compile", f, ctx);
    EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("windows-amd64-msvc-cov"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc has no coverage support in Jolt"), std::string::npos) << e;
    // Without coverage, the same compile is msvc's.
    f["coverage"] = Value::Bool(false);
    EXPECT_TRUE(std::holds_alternative<cxx::Command>(cxx::Translate("cxx.compile", f, ctx)));
}

// CXX-018 rule 2: msvc has no line-tables-only mode; debug_level = "lines"
// compiles with /Z7 and links with /DEBUG as "full" does.
TEST(CXX018, WithMsvcLinesIsFull) {
    auto f = compileFields();
    f["debug_level"] = Value::String("lines");
    EXPECT_EQ(args(translate("cxx.compile", f, msvc())), args(translate("cxx.compile", compileFields(), msvc())));
    EXPECT_NE(args(translate("cxx.compile", f, msvc())).find(" /Z7 "), std::string::npos);
}

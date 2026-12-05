// The C/C++ primitives' commands for gcc and clang (CXX-004).
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "gcc") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = "linux";
    c.task_dir = "lib";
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

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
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
        {"flags", Value::List({Value::String("-O3")})},
    };
}

}  // namespace

TEST(CXX004, S01_TheSameSettingsBecomeGccsArgumentsInOrder) {
    auto c = translate("cxx.compile", compileFields());
    EXPECT_EQ(args(c),
              "${toolchain.cxx} -x c++ -std=c++20 -O2 -g -Wall -Wextra -Werror -DX=1 -I<lib/include> -MD -MF ${tmp}/deps.d "
              "-ffile-prefix-map=${ws}=/jolt/ws -ffile-prefix-map=${out}=/jolt/out -ffile-prefix-map=${deps}=/jolt/deps -ffile-prefix-map=${tmp}=/jolt/tmp -ffile-prefix-map=${home}=/jolt/home -O3 -c <lib/src/a.cpp> -o ${out}/src/a.cpp.o");
}

TEST(CXX004, S01_ClangGetsTheSameArguments) {
    EXPECT_EQ(args(translate("cxx.compile", compileFields(), context("clang"))), args(translate("cxx.compile", compileFields())));
}

TEST(CXX004, S02_RawFlagsComeLast) {
    std::string a = args(translate("cxx.compile", compileFields()));
    EXPECT_LT(a.find("-O2"), a.find("-O3"));
    EXPECT_LT(a.find("-I<lib/include>"), a.find("-O3"));
}

TEST(CXX004, S03_ObjectsOfSameNamedSourcesDontCollide) {
    auto net = translate("cxx.compile", {{"source", Value::Path("lib/src/net/util.cpp")}});
    auto io = translate("cxx.compile", {{"source", Value::Path("lib/src/io/util.cpp")}});
    EXPECT_EQ(net.outputs, std::vector<std::string>{"src/net/util.cpp.o"});
    EXPECT_EQ(io.outputs, std::vector<std::string>{"src/io/util.cpp.o"});
}

TEST(CXX004, AGeneratedSourceIsNamedByItsPathInItsProducersOutput) {
    auto c = translate("cxx.compile", {{"source", Value::Generated("api/pb#0", "a.pb.cc")}});
    EXPECT_EQ(c.outputs, std::vector<std::string>{"a.pb.cc.o"});
}

TEST(CXX004, TheLanguageFollowsTheExtensionUnlessSet) {
    EXPECT_EQ(translate("cxx.compile", {{"source", Value::Path("lib/a.c")}}).language, "c");
    EXPECT_EQ(translate("cxx.compile", {{"source", Value::Path("lib/a.cc")}}).language, "c++");
    EXPECT_EQ(translate("cxx.compile", {{"source", Value::Path("lib/a.S")}}).language, "asm");
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/a.c")}});
    EXPECT_EQ(args(c).substr(0, 24), "${toolchain.cc} -x c -MD");
    auto set = translate("cxx.compile", {{"source", Value::Path("lib/a.inc")}, {"language", Value::String("c++")}});
    EXPECT_EQ(set.language, "c++");
}

TEST(CXX004, AssemblyIsCompiledAsAssemblerWithCpp) {
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/start.S")}, {"std", Value::String("c17")}});
    EXPECT_NE(args(c).find("${toolchain.cc} -x assembler-with-cpp -MD"), std::string::npos) << args(c);
}

TEST(CXX004, AnUnknownExtensionIsAnErrorNamingTheFile) {
    auto r = cxx::Translate("cxx.compile", {{"source", Value::Path("lib/a.inc")}}, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("lib/a.inc"), std::string::npos);
}

TEST(CXX004, PicOnlyOnLinuxAndHiddenVisibility) {
    cxx::FieldValues f{{"source", Value::Path("lib/a.cpp")}, {"pic", Value::Bool(true)}, {"visibility", Value::String("hidden")}};
    EXPECT_NE(args(translate("cxx.compile", f)).find("-fPIC -fvisibility=hidden"), std::string::npos);
    auto mac = context("clang");
    mac.target_os = "macos";
    EXPECT_EQ(args(translate("cxx.compile", f, mac)).find("-fPIC"), std::string::npos);
}

TEST(CXX004, CandidateHeadersAreInputs) {
    auto ctx = context();
    ctx.candidate_headers = {Value::Path("lib/include/a.h"), Value::Generated("gen/x#0", "x.h")};
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/a.cpp")}}, ctx);
    ASSERT_EQ(c.inputs.size(), 3u);
    EXPECT_EQ(c.inputs[1], Value::Path("lib/include/a.h"));
    EXPECT_EQ(c.inputs[2].producer, "gen/x#0");
}

// Each candidate header is an input once, after the source, in the order
// first listed; the source is never listed again (IDENT-002).
TEST(IDENT002, CandidateHeadersAreInputsOnceInTheOrderFirstListed) {
    auto ctx = context();
    ctx.candidate_headers = {Value::Path("lib/b.h"), Value::Path("lib/a.h"), Value::Generated("gen/x#0", "lib/b.h"), Value::Path("lib/b.h"),
                             Value::Path("lib/a.h"), Value::Path("lib/c.h")};
    EXPECT_EQ(ctx.candidate_headers.size(), 4u);
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/a.cpp")}}, ctx);
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Path("lib/a.cpp"), Value::Path("lib/b.h"), Value::Path("lib/a.h"),
                                            Value::Generated("gen/x#0", "lib/b.h"), Value::Path("lib/c.h")}));
    // A source that is also a candidate header: once, first.
    auto h = translate("cxx.compile", {{"source", Value::Path("lib/a.h")}, {"language", Value::String("c++")}}, ctx);
    EXPECT_EQ(h.inputs, (std::vector<Value>{Value::Path("lib/a.h"), Value::Path("lib/b.h"), Value::Generated("gen/x#0", "lib/b.h"),
                                            Value::Path("lib/c.h")}));
}

// The compiles of a task share one list of its candidate headers rather than
// a copy each (BASELINE.md hotspot 11): memory grows with tasks, not with
// compiles times candidates.
TEST(IDENT002, CompilesShareTheCandidateHeaders) {
    auto ctx = context();
    std::vector<Value> headers;
    for (int k = 0; k < 1000; ++k) headers.push_back(Value::Path("lib/h" + std::to_string(k) + ".h"));
    ctx.candidate_headers = cxx::CandidateHeaders(headers);
    auto a = translate("cxx.compile", {{"source", Value::Path("lib/a.cpp")}}, ctx);
    auto b = translate("cxx.compile", {{"source", Value::Path("lib/b.cpp")}}, ctx);
    ASSERT_EQ(a.inputs.size(), 1001u);
    ASSERT_NE(a.inputs.Shared(), nullptr);
    EXPECT_EQ(a.inputs.Shared(), b.inputs.Shared());
    EXPECT_EQ(a.inputs[0], Value::Path("lib/a.cpp"));
    EXPECT_EQ(b.inputs[1000], Value::Path("lib/h999.h"));
    EXPECT_TRUE(ctx.candidate_headers.Contains(Value::Path("lib/h500.h")));
    EXPECT_FALSE(ctx.candidate_headers.Contains(Value::Generated("x#1", "lib/h500.h")));
}

TEST(CXX004, S06_ArchivesAreBuiltInDeterministicMode) {
    auto c = translate("cxx.archive", {{"objects", Value::List({Value::Generated("lib/c#0", "a.o")})}, {"output", Value::String("liblib.a")}});
    EXPECT_EQ(args(c), "${toolchain.ar} rcsD ${out}/liblib.a <a.o>");
    EXPECT_EQ(c.outputs, std::vector<std::string>{"liblib.a"});
}

TEST(CXX004, LinkUsesTheCxxDriverIfAnyObjectIsCxx) {
    auto ctx = context();
    ctx.object_language = [](const Value& o) -> std::optional<std::string> { return o.text == "b.o" ? "c++" : "c"; };
    cxx::FieldValues f{{"objects", Value::List({Value::Generated("app/c#0", "a.o")})}, {"output", Value::String("app")}};
    EXPECT_EQ(args(translate("cxx.link", f, ctx)).substr(0, 15), "${toolchain.cc}");
    f["objects"].items.push_back(Value::Generated("app/c#1", "b.o"));
    EXPECT_EQ(args(translate("cxx.link", f, ctx)).substr(0, 16), "${toolchain.cxx}");
}

TEST(CXX004, LinkOrderIsObjectsArchivesSharedLibsLibsLdflags) {
    cxx::FieldValues f{
        {"objects", Value::List({Value::Generated("app/c#0", "main.o")})},
        {"archives", Value::List({Value::Generated("util/a#1", "libutil.a"), Value::Generated("base/a#1", "libbase.a")})},
        {"shared_libs", Value::List({Value::Generated("net/l#1", "libnet.so")})},
        {"libs", Value::List({Value::String("pthread")})},
        {"ldflags", Value::List({Value::String("-static-libgcc")})},
        {"output", Value::String("app")},
    };
    EXPECT_EQ(args(translate("cxx.link", f)),
              "${toolchain.cc} -Wl,-rpath,$ORIGIN -ffile-prefix-map=${ws}=/jolt/ws -ffile-prefix-map=${out}=/jolt/out -ffile-prefix-map=${deps}=/jolt/deps -ffile-prefix-map=${tmp}=/jolt/tmp -ffile-prefix-map=${home}=/jolt/home -o ${out}/app <main.o> <libutil.a> <libbase.a> <libnet.so> -lpthread "
              "-static-libgcc");
}

TEST(CXX004, ASharedLibraryHasItsSoname) {
    cxx::FieldValues f{{"type", Value::String("shared")}, {"objects", Value::List({})}, {"output", Value::String("libutil.so")}};
    EXPECT_NE(args(translate("cxx.link", f)).find("-shared -Wl,-soname,libutil.so"), std::string::npos);
}

// CXX-002-S11: on Windows a shared library is <name>.dll and its import
// library <name>.lib, in that order; with gcc or clang (MinGW) the linker
// writes the import library, and a DLL has no soname. msvc's link.exe isn't
// translated yet (CXX-004), so only gcc and clang are checked.
TEST(CXX002, S11_OnWindowsASharedLibraryIsItsDllAndItsImportLibrary) {
    for (const char* toolchain : {"gcc", "clang"}) {
        SCOPED_TRACE(toolchain);
        auto ctx = context(toolchain);
        ctx.target_os = "windows";
        ctx.task_name = "util";
        cxx::FieldValues f{{"type", Value::String("shared")}, {"objects", Value::List({})}};
        auto c = translate("cxx.link", f, ctx);
        EXPECT_EQ(c.outputs, (std::vector<std::string>{"util.dll", "util.lib"}));
        std::string a = args(c);
        EXPECT_NE(a.find("-shared -Wl,--out-implib,${out}/util.lib"), std::string::npos) << a;
        EXPECT_EQ(a.find("-soname"), std::string::npos) << a;
        EXPECT_NE(a.find("-o ${out}/util.dll"), std::string::npos) << a;
    }
    // Named apart from its task, and on Linux still lib<name>.so alone.
    auto ctx = context();
    ctx.target_os = "windows";
    cxx::FieldValues f{{"type", Value::String("shared")}, {"objects", Value::List({})}, {"name", Value::String("jolt")}};
    EXPECT_EQ(translate("cxx.link", f, ctx).outputs, (std::vector<std::string>{"jolt.dll", "jolt.lib"}));
    EXPECT_EQ(translate("cxx.link", f).outputs, (std::vector<std::string>{"libjolt.so"}));
}

TEST(CXX001, CompilesAndLinksMapTheJobsDirectoriesToFixedPaths) {
    for (const char* kind : {"cxx.compile", "cxx.link"}) {
        cxx::FieldValues f = std::string(kind) == "cxx.compile" ? cxx::FieldValues{{"source", Value::Path("lib/a.cpp")}}
                                                                 : cxx::FieldValues{{"objects", Value::List({})}, {"output", Value::String("a")}};
        std::string a = args(translate(kind, f));
        for (const char* m : {"-ffile-prefix-map=${ws}=/jolt/ws", "-ffile-prefix-map=${out}=/jolt/out", "-ffile-prefix-map=${deps}=/jolt/deps",
                              "-ffile-prefix-map=${tmp}=/jolt/tmp", "-ffile-prefix-map=${home}=/jolt/home"}) {
            EXPECT_NE(a.find(m), std::string::npos) << kind << ": " << a;
        }
    }
}

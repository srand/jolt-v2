// The C/C++ primitives' commands for gcc and clang (CXX-004).
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <tuple>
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

// CXX-012 rule 1: the extensions of a header source, and no others.
TEST(CXX012, HeaderSourcesAreTheHeaderExtensions) {
    for (const char* p : {"a.h", "a.hh", "a.hpp", "a.hxx", "a.h++", "a.inl", "a.ipp", "a.tpp", "lib/src/token.hpp", "x.y/a.h"}) {
        EXPECT_TRUE(cxx::IsHeaderSource(p)) << p;
        EXPECT_FALSE(cxx::LanguageOf(p)) << p;
    }
    for (const char* p : {"a.c", "a.cc", "a.cpp", "a.cxx", "a.c++", "a.S", "a.s", "a.cppm", "a.H", "a.HPP", "a.inc", "a.txt", ".h", "h", "a.h/b",
                          "lib/a.h.cpp"}) {
        EXPECT_FALSE(cxx::IsHeaderSource(p)) << p;
    }
}

TEST(CXX004, PicOnlyOnLinuxAndHiddenVisibility) {
    cxx::FieldValues f{{"source", Value::Path("lib/a.cpp")}, {"pic", Value::Bool(true)}, {"visibility", Value::String("hidden")}};
    EXPECT_NE(args(translate("cxx.compile", f)).find("-fPIC -fvisibility=hidden"), std::string::npos);
    auto mac = context("clang");
    mac.target_os = "macos";
    EXPECT_EQ(args(translate("cxx.compile", f, mac)).find("-fPIC"), std::string::npos);
}

// What Apple's assembler and linker add of the machine that the prefix maps
// don't map (CXX-001 rules 3 and 5): the working directory, and the paths and
// times of the objects with debug information.
TEST(CXX001, OnMacosTheWorkingDirectoryAndTheObjectsPathsAreFixedToo) {
    auto mac = context("gcc");
    mac.target_os = "macos";
    mac.task_dir = "lib/a, b";
    const cxx::FieldValues compile{{"source", Value::Path("lib/a.cpp")}};
    EXPECT_NE(args(translate("cxx.compile", compile, mac)).find(" -Xassembler -fdebug-compilation-dir=/jolt/ws/lib/a, b "), std::string::npos)
        << args(translate("cxx.compile", compile, mac));
    // clang has an assembler of its own.
    mac.toolchain = "clang";
    EXPECT_EQ(args(translate("cxx.compile", compile, mac)).find("-Xassembler"), std::string::npos);
    EXPECT_EQ(args(translate("cxx.compile", compile)).find("-Xassembler"), std::string::npos);
    cxx::FieldValues link{{"objects", Value::List({Value::Generated("app/c#0", "main.cpp.o")})}, {"output", Value::String("app")},
                          {"runtime", Value::List({Value::Generated("lib/l#0", "liblib.dylib")})}};
    const std::string l = args(translate("cxx.link", link, mac));
    EXPECT_NE(l.find(" -Wl,-oso_prefix,${deps}/ -Wl,-reproducible "), std::string::npos) << l;
    EXPECT_EQ(l.find("-rpath-link"), std::string::npos) << l;
    const std::string onLinux = args(translate("cxx.link", link));
    EXPECT_EQ(onLinux.find("-oso_prefix"), std::string::npos) << onLinux;
    EXPECT_NE(onLinux.find("-rpath-link"), std::string::npos) << onLinux;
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

// A list in runs of other lists' values, as the headers of a task with
// many dependencies are, is the candidate headers' list as it is: it isn't
// made for it, nor for a compile's inputs, which it is the tail of.
TEST(IDENT002, AListInRunsStaysInRuns) {
    auto headers = [](const std::string& of) {
        std::vector<Value> out;
        for (int k = 0; k < 40; ++k) out.push_back(Value::Path(of + "/h" + std::to_string(k) + ".h"));
        return dsl::CowVector<Value>(std::move(out));
    };
    const dsl::CowVector<Value> a = headers("a"), b = headers("b");
    const dsl::CowVector<Value> listed = dsl::JoinLater({a, b});
    ASSERT_NE(listed.Pieces(), nullptr);
    cxx::CandidateHeaders candidates(listed);
    EXPECT_TRUE(candidates.List().SharesWith(listed));
    EXPECT_EQ(candidates.size(), 80u);
    EXPECT_TRUE(candidates.Contains(Value::Path("a/h0.h")));
    EXPECT_TRUE(candidates.Contains(Value::Path("b/h39.h")));
    EXPECT_FALSE(candidates.Contains(Value::Path("b/h40.h")));
    EXPECT_FALSE(candidates.Contains(Value::Generated("gen#0", "a/h0.h")));
    auto ctx = context();
    ctx.candidate_headers = candidates;
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/a.cpp")}}, ctx);
    EXPECT_TRUE(c.inputs.Tail().SharesWith(listed));
    EXPECT_EQ(c.inputs.size(), 81u);
    EXPECT_FALSE(listed.Pieces()->Made());
    // A source that is a candidate header too is once in its inputs, first.
    auto h = translate("cxx.compile", {{"source", Value::Path("a/h3.h")}, {"language", Value::String("c++")}}, ctx);
    EXPECT_EQ(h.inputs.size(), 80u);
    EXPECT_EQ(h.inputs[0], Value::Path("a/h3.h"));
    EXPECT_EQ(h.inputs[4], Value::Path("a/h4.h"));
    EXPECT_FALSE(listed.Pieces()->Made());

    // One that lists a header again is copied without the repeats.
    const dsl::CowVector<Value> twice = dsl::JoinLater({a, b, a});
    cxx::CandidateHeaders copied(twice);
    EXPECT_EQ(copied.size(), 80u);
    EXPECT_FALSE(copied.List().SharesWith(twice));
    EXPECT_EQ(copied.Values(), listed.Get());
    EXPECT_TRUE(copied.Contains(Value::Path("a/h7.h")));
}

// A list that others hold too, as the headers of a task's dependencies
// are, is the candidate headers' list itself when it lists no header
// twice: a task without headers of its own copies none. One that lists a
// header again is copied without the repeats.
TEST(IDENT002, AListWithoutRepeatsIsSharedNotCopied) {
    auto listed = std::make_shared<const std::vector<Value>>(
        std::vector<Value>{Value::Path("lib/b.h"), Value::Path("lib/a.h"), Value::Generated("gen/x#0", "lib/b.h")});
    cxx::CandidateHeaders shared(listed);
    EXPECT_EQ(shared.Shared(), listed);
    EXPECT_EQ(&shared.Values(), listed.get());
    EXPECT_EQ(shared.size(), 3u);
    EXPECT_TRUE(shared.Contains(Value::Path("lib/a.h")));
    EXPECT_TRUE(shared.Contains(Value::Generated("gen/x#0", "lib/b.h")));
    EXPECT_FALSE(shared.Contains(Value::Path("lib/c.h")));
    auto ctx = context();
    ctx.candidate_headers = shared;
    auto c = translate("cxx.compile", {{"source", Value::Path("lib/a.cpp")}}, ctx);
    EXPECT_EQ(c.inputs.Shared(), listed);

    auto twice = std::make_shared<const std::vector<Value>>(
        std::vector<Value>{Value::Path("lib/b.h"), Value::Path("lib/a.h"), Value::Path("lib/b.h"), Value::Path("lib/c.h"), Value::Path("lib/b.h")});
    cxx::CandidateHeaders copied(twice);
    EXPECT_NE(copied.Shared(), twice);
    EXPECT_EQ(copied.Values(), (std::vector<Value>{Value::Path("lib/b.h"), Value::Path("lib/a.h"), Value::Path("lib/c.h")}));
    for (const char* h : {"lib/a.h", "lib/b.h", "lib/c.h"}) EXPECT_TRUE(copied.Contains(Value::Path(h))) << h;
    EXPECT_EQ(twice->size(), 5u);

    EXPECT_TRUE(cxx::CandidateHeaders(std::shared_ptr<const std::vector<Value>>()).empty());
    EXPECT_TRUE(cxx::CandidateHeaders(std::make_shared<const std::vector<Value>>()).empty());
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
              "${toolchain.cc} -Wl,-rpath,$ORIGIN/../lib -ffile-prefix-map=${ws}=/jolt/ws -ffile-prefix-map=${out}=/jolt/out -ffile-prefix-map=${deps}=/jolt/deps -ffile-prefix-map=${tmp}=/jolt/tmp -ffile-prefix-map=${home}=/jolt/home -o ${out}/app <main.o> -Wl,--start-group <libutil.a> <libbase.a> <libnet.so> -lpthread -Wl,--end-group "
              "-static-libgcc");
}

TEST(CXX004, ASharedLibraryHasItsSoname) {
    cxx::FieldValues f{{"type", Value::String("shared")}, {"objects", Value::List({})}, {"output", Value::String("libutil.so")}};
    EXPECT_NE(args(translate("cxx.link", f)).find("-shared -Wl,-soname,libutil.so"), std::string::npos);
}

// CXX-002-S11: on Windows a shared library is <name>.dll and its import
// library <name>.lib, in that order; with gcc or clang (MinGW) the linker
// writes the import library, and a DLL has no soname. msvc's link.exe is
// checked in msvc_primitives_test.cpp.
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

// CXX-003 rule 2: an executable is <name>.exe on Windows, with gcc or clang
// (MinGW) as with msvc, and <name> elsewhere.
TEST(CXX003, OnWindowsAnExecutableIsItsNameDotExe) {
    for (const char* toolchain : {"gcc", "clang"}) {
        SCOPED_TRACE(toolchain);
        auto ctx = context(toolchain);
        ctx.target_os = "windows";
        ctx.task_name = "app";
        cxx::FieldValues f{{"objects", Value::List({})}};
        auto c = translate("cxx.link", f, ctx);
        EXPECT_EQ(c.outputs, (std::vector<std::string>{"app.exe"}));
        EXPECT_NE(args(c).find("-o ${out}/app.exe"), std::string::npos) << args(c);
        cxx::FieldValues named{{"objects", Value::List({})}, {"name", Value::String("jolt")}};
        EXPECT_EQ(translate("cxx.link", named, ctx).outputs, (std::vector<std::string>{"jolt.exe"}));
        ctx.target_os = "linux";
        EXPECT_EQ(translate("cxx.link", f, ctx).outputs, (std::vector<std::string>{"app"}));
    }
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

// ---- link groups (CXX-004 rule 14)

namespace {

cxx::FieldValues groupedLink() {
    return {
        {"objects", Value::List({Value::Generated("app/c#0", "main.cpp.o")})},
        {"archives", Value::List({Value::Generated("lib/a#1", "liblib.a")})},
        {"libs", Value::List({Value::String("z")})},
        {"output", Value::String("app")},
    };
}

}  // namespace

// CXX-004-S08, by the command: gcc and clang group the archives, shared
// libraries and libs on Linux, Windows (MinGW) and bare metal, not on
// macOS. msvc's link.exe isn't translated yet, so its row is unchecked.
TEST(CXX004, S08_GccAndClangLinkInALinkGroupExceptOnMacos) {
    for (const auto& [toolchain, os, want] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"gcc", "linux", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"clang", "linux", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"gcc", "windows", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"gcc", "none", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"clang", "macos", " <main.cpp.o> <liblib.a> -lz"}}) {
        SCOPED_TRACE(toolchain + " " + os);
        auto ctx = context(toolchain);
        ctx.target_os = os;
        EXPECT_TRUE(args(translate("cxx.link", groupedLink(), ctx)).ends_with(want)) << args(translate("cxx.link", groupedLink(), ctx));
    }
    EXPECT_TRUE(cxx::LinkGroups("gcc", "linux"));
    EXPECT_FALSE(cxx::LinkGroups("clang", "macos"));
    EXPECT_FALSE(cxx::LinkGroups("msvc", "windows"));
}

// The objects before the group, the ldflags after it, whichever linker
// they choose (CXX-004-S09).
TEST(CXX004, S09_TheLdflagsComeAfterTheLinkGroup) {
    auto f = groupedLink();
    f["ldflags"] = Value::List({Value::String("-fuse-ld=lld")});
    std::string a = args(translate("cxx.link", f, context("clang")));
    EXPECT_TRUE(a.ends_with(" <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group -fuse-ld=lld")) << a;
}

TEST(CXX004, S10_ALinkWithoutArchivesSharedLibrariesOrLibsHasNoLinkGroup) {
    cxx::FieldValues f{{"objects", Value::List({Value::Generated("solo/c#0", "main.cpp.o")})},
                       {"ldflags", Value::List({Value::String("-static")})},
                       {"output", Value::String("solo")}};
    std::string a = args(translate("cxx.link", f));
    EXPECT_EQ(a.find("--start-group"), std::string::npos) << a;
    EXPECT_EQ(a.find("--end-group"), std::string::npos) << a;
    // A shared library alone, or a lib alone, makes one.
    f["shared_libs"] = Value::List({Value::Generated("net/l#1", "libnet.so")});
    EXPECT_TRUE(args(translate("cxx.link", f)).ends_with(" <main.cpp.o> -Wl,--start-group <libnet.so> -Wl,--end-group -static"));
}

// Where Jolt adds the libs of a link's pkg-config system libraries: inside
// its group, before its ldflags (PKGCONFIG-002, CXX-004 rule 14).
TEST(CXX004, TheLibsOfSystemLibrariesGoInsideTheLinkGroupBeforeTheLdflags) {
    auto f = groupedLink();
    f["ldflags"] = Value::List({Value::String("-static")});
    auto c = translate("cxx.link", f);
    auto at = cxx::LinkLibsAt(c.run, 1);
    ASSERT_TRUE(at.has_value());
    EXPECT_TRUE(at->grouped);
    EXPECT_EQ(c.run[at->at].Plain(), "-Wl,--end-group");
    // Without a group, before the ldflags.
    cxx::FieldValues solo{{"objects", Value::List({Value::Generated("solo/c#0", "main.cpp.o")})},
                          {"ldflags", Value::List({Value::String("-static")})},
                          {"output", Value::String("solo")}};
    auto s = translate("cxx.link", solo);
    at = cxx::LinkLibsAt(s.run, 1);
    ASSERT_TRUE(at.has_value());
    EXPECT_FALSE(at->grouped);
    EXPECT_EQ(at->at, s.run.size() - 1);
}

// ---- candidates (CXX-002 rule 13, CXX-004 rule 2, IDENT-002 rules 2 and 15)

TEST(CXX004, ACompilesCandidatesAreCandidateHeadersAfterItsSource) {
    auto ctx = context();
    ctx.candidate_headers = {Value::Path("lib/include/a.h"), Value::Path("lib/src/shared.h")};
    auto f = compileFields();
    f["candidates"] = Value::List({Value::Path("lib/src/detail.h"), Value::Path("lib/src/shared.h"), Value::Path("lib/data/logo.bin"),
                                   Value::Path("lib/src/detail.h"), Value::Path("lib/src/a.cpp")});
    auto c = translate("cxx.compile", f, ctx);
    // Once each, and the task's candidate headers stay one shared list.
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Path("lib/src/a.cpp"), Value::Path("lib/src/detail.h"), Value::Path("lib/data/logo.bin"),
                                            Value::Path("lib/include/a.h"), Value::Path("lib/src/shared.h")}));
    EXPECT_EQ(c.inputs.Shared(), ctx.candidate_headers.Shared());
    // The command doesn't name them.
    EXPECT_EQ(args(c).find("logo.bin"), std::string::npos) << args(c);
    // Without candidate headers of the task, too.
    auto alone = translate("cxx.compile", f);
    EXPECT_EQ(alone.inputs, (std::vector<Value>{Value::Path("lib/src/a.cpp"), Value::Path("lib/src/detail.h"), Value::Path("lib/src/shared.h"),
                                                Value::Path("lib/data/logo.bin")}));
}

// IDENT-002-S17 and S18, by the rule: an assembly source's candidates, and
// every msvc compile's, count by content; a C or C++ compile's with gcc or
// clang only by path, and by content once its dependency file names them.
TEST(IDENT002, S17_S18_AssemblyAndMsvcCandidatesCountByContent) {
    EXPECT_TRUE(cxx::CandidatesCountByContent("asm", "gcc"));
    EXPECT_TRUE(cxx::CandidatesCountByContent("asm", "clang"));
    EXPECT_TRUE(cxx::CandidatesCountByContent("c++", "msvc"));
    EXPECT_TRUE(cxx::CandidatesCountByContent("c", "msvc"));
    EXPECT_FALSE(cxx::CandidatesCountByContent("c++", "gcc"));
    EXPECT_FALSE(cxx::CandidatesCountByContent("c", "clang"));
}

// Where Jolt adds the cflags of a compile's pkg-config system libraries:
// right before its flags (CXX-002 rule 5, PKGCONFIG-002 rule 3).
TEST(CXX002, SystemLibrariesCflagsGoBeforeTheFlags) {
    auto c = translate("cxx.compile", compileFields());
    auto at = cxx::FlagsAt("cxx.compile", c.run, 1);
    ASSERT_TRUE(at.has_value());
    EXPECT_EQ(c.run[*at].Plain(), "-O3");
    EXPECT_EQ(c.run[*at + 1].Plain(), "-c");
    // A compile with no flags: right before -c.
    auto none = translate("cxx.compile", {{"source", Value::Path("lib/a.c")}});
    at = cxx::FlagsAt("cxx.compile", none.run, 0);
    ASSERT_TRUE(at.has_value());
    EXPECT_EQ(none.run[*at].Plain(), "-c");
    // gcc's and clang's scans (CXX-006).
    auto f = compileFields();
    f["std"] = Value::String("c++26");
    for (const char* toolchain : {"gcc", "clang"}) {
        SCOPED_TRACE(toolchain);
        auto scan = translate("cxx.scan", f, context(toolchain));
        at = cxx::FlagsAt("cxx.scan", scan.run, 1);
        ASSERT_TRUE(at.has_value()) << args(scan);
        EXPECT_EQ(scan.run[*at].Plain(), "-O3") << args(scan);
    }
}

// CXX-018 rule 2: with debug_info, debug_level = lines compiles with -g1
// with gcc and -gline-tables-only with clang, in place of -g; "full" and
// no debug_level are -g, and without debug_info there is no -g option.
TEST(CXX018, LinesIsG1WithGccAndGlineTablesOnlyWithClang) {
    auto f = compileFields();
    f["debug_level"] = Value::String("lines");
    std::string gcc = args(translate("cxx.compile", f));
    EXPECT_NE(gcc.find(" -O2 -g1 -Wall"), std::string::npos) << gcc;
    EXPECT_EQ(gcc.find(" -g "), std::string::npos) << gcc;
    std::string clang = args(translate("cxx.compile", f, context("clang")));
    EXPECT_NE(clang.find(" -O2 -gline-tables-only -Wall"), std::string::npos) << clang;
    EXPECT_EQ(clang.find(" -g "), std::string::npos) << clang;
    EXPECT_EQ(clang.find(" -g1 "), std::string::npos) << clang;
    // A precompiled header gets the same option as its compiles.
    auto pch = f;
    pch["source"] = Value::Path("lib/pch.hpp");
    pch["language"] = Value::String("c++");
    EXPECT_NE(args(translate("cxx.pch", pch)).find(" -g1 "), std::string::npos) << args(translate("cxx.pch", pch));
    f["debug_level"] = Value::String("full");
    EXPECT_EQ(args(translate("cxx.compile", f)), args(translate("cxx.compile", compileFields())));
    EXPECT_EQ(args(translate("cxx.compile", f, context("clang"))), args(translate("cxx.compile", compileFields(), context("clang"))));
    // Ignored without debug information (rule 1).
    f["debug_info"] = Value::Bool(false);
    f["debug_level"] = Value::String("lines");
    for (const char* tc : {"gcc", "clang"}) {
        std::string a = " " + args(translate("cxx.compile", f, context(tc))) + " ";
        EXPECT_EQ(a.find(" -g"), std::string::npos) << a;
    }
}

// Rules 2 and 4: debug_level is a field of the compile, and of no link
// or archive, which read only the objects.
TEST(CXX018, DebugLevelIsAFieldOfTheCompileOnly) {
    bool known = false;
    for (const auto& d : cxx::Fields("cxx.link")) known |= d.name == "debug_level";
    EXPECT_FALSE(known);
    for (const auto& d : cxx::Fields("cxx.archive")) known |= d.name == "debug_level";
    EXPECT_FALSE(known);
    for (const auto& d : cxx::Fields("cxx.compile")) known |= d.name == "debug_level" && d.type.String() == "enum { full, lines }";
    EXPECT_TRUE(known);
}

// DSL-037 rule 11 (CXX-003 rule 4, CXX-002 rule 8): an executable finds its
// shared libraries in ../lib, a shared library those it needs beside it;
// on windows the DLLs are beside the .exe as before.
TEST(DSL037, CXX_ExecutablesFindTheLibArtifactThroughTheirRunPath) {
    EXPECT_EQ(cxx::RunPath("linux", true), "-Wl,-rpath,$ORIGIN/../lib");
    EXPECT_EQ(cxx::RunPath("linux", false), "-Wl,-rpath,$ORIGIN");
    EXPECT_EQ(cxx::RunPath("macos", true), "-Wl,-rpath,@loader_path/../lib");
    EXPECT_EQ(cxx::RunPath("macos", false), "-Wl,-rpath,@loader_path");
    cxx::FieldValues f{{"objects", Value::List({Value::Generated("app/c#0", "main.o")})}, {"type", Value::String("shared")}, {"name", Value::String("core")}};
    EXPECT_NE(args(translate("cxx.link", f)).find(" -Wl,-rpath,$ORIGIN "), std::string::npos) << args(translate("cxx.link", f));
}

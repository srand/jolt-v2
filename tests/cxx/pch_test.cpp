// The commands of precompiled headers (CXX-016): the cxx.pch job of gcc,
// clang and msvc, and the options of a compile that uses one or
// force-includes its header, in the order of rule 9.
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(const std::string& toolchain) {
    cxx::Context c;
    c.toolchain = toolchain;
    c.target_os = toolchain == "msvc" ? "windows" : "linux";
    c.exec_os = "linux";
    c.task_dir = "core";
    c.task_name = "core";
    c.candidate_headers = cxx::CandidateHeaders({Value::Path("core/src/config.hpp")});
    return c;
}

// The command as one string: text as is, ${placeholder} and <path>, a
// generated path as <producer:path>.
std::string args(const std::vector<Value>& run) {
    std::string s;
    for (const auto& a : run) {
        if (!s.empty()) s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == dsl::Segment::Kind::path) s += "<" + (seg.producer.empty() ? "" : seg.producer + ":") + seg.text + ">";
        }
    }
    return s;
}
std::string args(const cxx::Command& c) { return args(c.run); }

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

// A compile of core/src/a.cpp with the header core/src/pch.hpp.
cxx::FieldValues compileFields(bool use = true) {
    return {
        {"source", Value::Path("core/src/a.cpp")},
        {"std", Value::String("c++20")},
        {"optimize", Value::String("speed")},
        {"defines", Value::List({Value::String("X=1")})},
        {"incpaths", Value::List({Value::Path("core/include")})},
        {"flags", Value::List({Value::String("-fno-rtti")})},
        {"pch", Value::Path("core/src/pch.hpp")},
        {"pch_use", Value::Bool(use)},
    };
}

// The cxx.pch job of that header, with the same task-scope settings.
cxx::FieldValues pchFields(const std::string& language = "c++") {
    auto f = compileFields();
    f.erase("pch");
    f.erase("pch_use");
    f["source"] = Value::Path(language == "c" ? "core/src/pch.h" : "core/src/pch.hpp");
    f["language"] = Value::String(language);
    if (language == "c") f["std"] = Value::String("c17");
    return f;
}

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST(CXX016, S01_GccPrecompilesTheHeaderIntoItsGchAndACompileIncludesItsStem) {
    auto pch = translate("cxx.pch", pchFields(), context("gcc"));
    EXPECT_EQ(pch.outputs, std::vector<std::string>{"pch.hpp.gch"});
    EXPECT_EQ(pch.language, "c++");
    const std::string p = args(pch);
    EXPECT_TRUE(p.starts_with("${toolchain.cxx} -x c++-header -std=c++20 -O2 -DX=1 -I<core/include>")) << p;
    EXPECT_TRUE(p.ends_with("-fno-rtti -c <core/src/pch.hpp> -o ${out}/pch.hpp.gch")) << p;
    // Its source is the header, then the candidate headers (rule 10).
    ASSERT_GE(pch.inputs.size(), 2u);
    EXPECT_EQ(pch.inputs[0], Value::Path("core/src/pch.hpp"));
    EXPECT_EQ(pch.inputs[1], Value::Path("core/src/config.hpp"));

    auto f = compileFields();
    f[cxx::PrecompiledField] = Value::Generated("core#0", "pch.hpp.gch");
    const std::string c = args(translate("cxx.compile", f, context("gcc")));
    EXPECT_TRUE(has(c, "-I<core/include> -include <core#0:pch.hpp.gch>${cxx.gch_stem} -Winvalid-pch -MD")) << c;
    EXPECT_TRUE(c.ends_with("-fno-rtti -c <core/src/a.cpp> -o ${out}/src/a.cpp.o")) << c;
}

TEST(CXX016, S02_ClangPrecompilesWithoutATimestampAndACompileGetsIncludePch) {
    auto pch = translate("cxx.pch", pchFields(), context("clang"));
    EXPECT_EQ(pch.outputs, std::vector<std::string>{"pch.hpp.pch"});
    EXPECT_TRUE(has(args(pch), "-x c++-header -Xclang -fno-pch-timestamp -std=c++20")) << args(pch);
    auto f = compileFields();
    f[cxx::PrecompiledField] = Value::Generated("core#0", "pch.hpp.pch");
    const std::string c = args(translate("cxx.compile", f, context("clang")));
    EXPECT_TRUE(has(c, "-I<core/include> -include-pch <core#0:pch.hpp.pch> -MD")) << c;
    EXPECT_FALSE(has(c, "-Winvalid-pch")) << c;
}

TEST(CXX016, S03_MsvcCreatesThePrecompiledHeaderFromAStubAndCompilesUseIt) {
    auto pch = translate("cxx.pch", pchFields(), context("msvc"));
    // The precompiled header and its object, named after the header and the
    // language (rule 8).
    EXPECT_EQ(pch.outputs, (std::vector<std::string>{"pch.hpp.cxx.pch", "pch.hpp.cxx.pch.obj"}));
    ASSERT_EQ(pch.files.size(), 1u);
    EXPECT_EQ(pch.files[0].first, "pch.cpp");
    EXPECT_TRUE(pch.files[0].second.empty());
    const std::string p = args(pch);
    EXPECT_TRUE(has(p, "/nologo /TP /std:c++20")) << p;
    EXPECT_TRUE(has(p, "/I<core/include> ${toolchain.msvc_includes} /Yc<core/src/pch.hpp> /FI<core/src/pch.hpp> /Fp${out}/pch.hpp.cxx.pch ${toolchain.pch_no_timestamp} /showIncludes")) << p;
    EXPECT_TRUE(p.ends_with("-fno-rtti /c /Fo${out}/pch.hpp.cxx.pch.obj ${toolchain.inputs} ${tmp}/pch.cpp")) << p;
    EXPECT_EQ(pch.inputs[0], Value::Path("core/src/pch.hpp"));

    auto f = compileFields();
    f[cxx::PrecompiledField] = Value::Generated("core#0", "pch.hpp.cxx.pch");
    auto compile = translate("cxx.compile", f, context("msvc"));
    const std::string c = args(compile);
    EXPECT_TRUE(has(c, "/I<core/include> ${toolchain.msvc_includes} /Yu<core/src/pch.hpp> /FI<core/src/pch.hpp> /Fp<core#0:pch.hpp.cxx.pch> /showIncludes")) << c;
    // The empty source the precompiled header was made from, at the same
    // fixed path, which clang-cl checks.
    ASSERT_EQ(compile.files.size(), 1u);
    EXPECT_EQ(compile.files[0].first, "pch.cpp");
    // A C header's names don't collide with the C++ header's.
    auto cpch = translate("cxx.pch", pchFields("c"), context("msvc"));
    EXPECT_EQ(cpch.outputs, (std::vector<std::string>{"pch.h.c.pch", "pch.h.c.pch.obj"}));
    EXPECT_TRUE(has(args(cpch), "/TC")) << args(cpch);
    EXPECT_TRUE(args(cpch).ends_with("${tmp}/pch.c")) << args(cpch);
}

TEST(CXX016, S04_ACompileWithoutThePrecompiledHeaderForceIncludesTheHeader) {
    for (const char* tc : {"gcc", "clang"}) {
        const std::string c = args(translate("cxx.compile", compileFields(false), context(tc)));
        EXPECT_TRUE(has(c, "-I<core/include> -include <core/src/pch.hpp> -MD")) << tc << ": " << c;
        EXPECT_FALSE(has(c, "pch.hpp.gch") || has(c, "-include-pch") || has(c, "-Winvalid-pch")) << tc << ": " << c;
    }
    const std::string m = args(translate("cxx.compile", compileFields(false), context("msvc")));
    EXPECT_TRUE(has(m, "/I<core/include> ${toolchain.msvc_includes} /FI<core/src/pch.hpp> /showIncludes")) << m;
    EXPECT_FALSE(has(m, "/Yu") || has(m, "/Fp")) << m;
}

TEST(CXX016, S05_ACHeaderIsPrecompiledAsCHeader) {
    auto pch = translate("cxx.pch", pchFields("c"), context("gcc"));
    EXPECT_EQ(pch.outputs, std::vector<std::string>{"pch.h.gch"});
    EXPECT_TRUE(has(args(pch), "${toolchain.cc} -x c-header -std=c17")) << args(pch);
}

TEST(CXX016, S09_ACompileWithoutAHeaderGetsNoForceInclude) {
    auto f = compileFields();
    f["pch"] = Value::None();
    const std::string c = args(translate("cxx.compile", f, context("gcc")));
    EXPECT_FALSE(has(c, "-include")) << c;
}

TEST(CXX016, S10_TheCompilationDatabaseForceIncludesTheHeader) {
    for (const auto& [tc, pre] : {std::pair{"gcc", "pch.hpp.gch"}, std::pair{"clang", "pch.hpp.pch"}, std::pair{"msvc", "pch.hpp.cxx.pch"}}) {
        auto f = compileFields();
        f[cxx::PrecompiledField] = Value::Generated("core#0", pre);
        auto with = translate("cxx.compile", f, context(tc));
        auto plain = cxx::WithoutPrecompiledHeader(f, with.run);
        ASSERT_TRUE(plain) << tc;
        // As the compile without the precompiled header (rule 15).
        EXPECT_EQ(args(*plain), args(translate("cxx.compile", compileFields(false), context(tc)))) << tc;
    }
    // A compile that uses none is left as it is.
    auto none = translate("cxx.compile", compileFields(false), context("gcc"));
    EXPECT_FALSE(cxx::WithoutPrecompiledHeader(compileFields(false), none.run));
}

TEST(CXX016, S11_TidyForceIncludesTheHeader) {
    cxx::FieldValues f{{"source", Value::Path("core/src/a.cpp")},
                       {"std", Value::String("c++20")},
                       {"incpaths", Value::List({Value::Path("core/include")})},
                       {"flags", Value::List({Value::String("-Wall")})},
                       {"pch", Value::Path("core/src/pch.hpp")}};
    auto ctx = context("clang");
    ctx.read_file = [](const std::string&) { return std::nullopt; };
    auto t = translate("cxx.tidy", f, ctx);
    const std::string s = args(t);
    EXPECT_TRUE(has(s, "-I<core/include> -include <core/src/pch.hpp> -Wall")) << s;
    EXPECT_FALSE(has(s, "-include-pch")) << s;
    // The header is read as one it includes: a candidate.
    EXPECT_NE(std::find(t.inputs.begin(), t.inputs.end(), Value::Path("core/src/pch.hpp")), t.inputs.end());
}

TEST(CXX016, PchNamesAndTheFlagsPositionOfAPchJob) {
    EXPECT_EQ(cxx::PchName("a/b/pch.hpp", "c++", "gcc"), "pch.hpp.gch");
    EXPECT_EQ(cxx::PchName("a/b/pch.hpp", "c++", "clang"), "pch.hpp.pch");
    EXPECT_EQ(cxx::PchName("a/b/pch.hpp", "c++", "msvc"), "pch.hpp.cxx.pch");
    EXPECT_EQ(cxx::PchName("a/b/pch.h", "c", "msvc"), "pch.h.c.pch");
    // pkg-config's cflags go before its flags, as a compile's (rule 4).
    for (const char* tc : {"gcc", "clang", "msvc"}) {
        auto pch = translate("cxx.pch", pchFields(), context(tc));
        auto at = cxx::FlagsAt("cxx.pch", pch.run, 1);
        ASSERT_TRUE(at) << tc;
        EXPECT_EQ(args({pch.run[*at]}), "-fno-rtti") << tc;
    }
    // A compile's candidates hold the header it force-includes.
    auto c = translate("cxx.compile", compileFields(), context("gcc"));
    EXPECT_NE(std::find(c.inputs.begin(), c.inputs.end(), Value::Path("core/src/pch.hpp")), c.inputs.end());
}

// The primitive cxx.resource (CXX-017): its commands with gcc (windres),
// clang (llvm-rc after clang's preprocessor) and msvc (rc.exe, or llvm-rc
// after cl /P), the script it generates for cxx.version, cxx.version_info
// and cxx.manifest, and the checks of rules 2 and 7.
#include "cxx/primitives.hpp"
#include "cxx/resources.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "gcc", std::string os = "windows") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = std::move(os);
    c.target_arch = "amd64";
    c.exec_os = "linux";
    c.task_dir = "app";
    c.task_name = "app";
    c.config_name = c.target_os + "-amd64-" + c.toolchain;
    c.candidate_headers = cxx::CandidateHeaders({Value::Path("app/resource.h")});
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

// Each step of the command as one string, its arguments separated and
// surrounded by spaces.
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

cxx::FieldValues script(const std::string& type = "executable") {
    return {{"source", Value::Path("app/app.rc")},
            {"defines", Value::List({Value::String("X=1")})},
            {"incpaths", Value::List({Value::Path("app/include")})},
            {"candidates", Value::List({Value::Path("app/app.ico")})},
            {"type", Value::String(type)}};
}

cxx::FieldValues generated(const std::string& version, std::vector<std::pair<std::string, Value>> info = {}, bool manifest = false,
                           const std::string& type = "executable") {
    cxx::FieldValues f{{"type", Value::String(type)}, {"version", Value::String(version)}, {"version_info", Value::Map(std::move(info))}};
    f["manifest"] = manifest ? Value::List({Value::Path("app/app.manifest")}) : Value::List({});
    return f;
}

cxx::Command command(const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = cxx::Translate("cxx.resource", f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) ADD_FAILURE() << *e;
    return std::get_if<cxx::Command>(&r) ? std::get<cxx::Command>(r) : cxx::Command{};
}

std::string error(const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = cxx::Translate("cxx.resource", f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    return "";
}

bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }

std::string joined(const std::vector<std::string>& lines) {
    std::string s;
    for (const auto& l : lines) s += l + "\n";
    return s;
}

}  // namespace

// Rules 3 to 5: windres -O coff on the script, preprocessed by the
// toolchain's C driver with RC_INVOKED, with the C compile's defines and
// include directories; the object is the script's path with .o.
TEST(CXX017, S01_WindresCompilesTheScriptToACoffObject) {
    auto c = command(script(), context());
    ASSERT_EQ(c.outputs, std::vector<std::string>{"app.rc.o"});
    auto s = steps(c);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_TRUE(s[0].starts_with(" ${toolchain.rc} --use-temp-file --preprocessor=${toolchain.cc} --preprocessor-arg=-E --preprocessor-arg=-xc "
                                 "--preprocessor-arg=-DRC_INVOKED "))
        << s[0];
    EXPECT_TRUE(has(s[0], "--define=X=1")) << s[0];
    EXPECT_TRUE(has(s[0], "--include-dir=<app/include>")) << s[0];
    EXPECT_TRUE(s[0].ends_with(" -O coff -i <app/app.rc> -o ${out}/app.rc.o ")) << s[0];
    // Its inputs: the script, its candidates and the task's headers.
    std::vector<std::string> inputs;
    for (const auto& v : c.inputs) inputs.push_back(v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"app/app.rc", "app/app.ico", "app/resource.h"}));
    // No compile settings, and no dependency file.
    EXPECT_TRUE(c.language.empty());
    EXPECT_TRUE(c.depfile.empty());
}

TEST(CXX017, WindresGetsTheSysroot) {
    auto ctx = context();
    ctx.sysroot = true;
    auto s = steps(command(script(), ctx));
    EXPECT_TRUE(has(s[0], "--preprocessor-arg=--sysroot=${toolchain.sysroot}")) << s[0];
}

// Rule 3: clang's driver preprocesses, then llvm-rc writes <script>.res.
TEST(CXX017, LlvmRcCompilesWithClang) {
    auto c = command(script(), context("clang"));
    ASSERT_EQ(c.outputs, std::vector<std::string>{"app.rc.res"});
    auto s = steps(c);
    ASSERT_EQ(s.size(), 2u);
    EXPECT_EQ(c.steps[1].first, cxx::RcStep);
    EXPECT_EQ(s[0], " ${toolchain.cc} -E -xc -DRC_INVOKED -DX=1 -I<app/include> <app/app.rc> -o ${tmp}/preprocessed.rc ");
    EXPECT_EQ(s[1], " ${toolchain.rc} /no-preprocess /I <app> /I <app/include> /FO ${out}/app.rc.res ${tmp}/preprocessed.rc ");
}

// Rule 3: msvc's rc.exe gets the script with the toolchain's include
// directories; with llvm-rc, cl preprocesses it first. Each argument that
// only one of them gets is marked.
TEST(CXX017, S08_MsvcRunsRcExeOrLlvmRcAfterCl) {
    auto ctx = context("msvc");
    ctx.toolchain_incpaths = {Value::Generated("sdk/tree#0", "tree/include")};
    auto c = command(script(), ctx);
    ASSERT_EQ(c.outputs, std::vector<std::string>{"app.rc.res"});
    auto s = steps(c);
    ASSERT_EQ(s.size(), 2u);
    const std::string llvm = "${" + std::string(cxx::MsvcIfLlvmRc) + "}", exe = "${" + std::string(cxx::MsvcIfRcExe) + "}";
    EXPECT_EQ(s[0], " " + llvm + "${toolchain.cl} " + llvm + "/nologo " + llvm + "/P " + llvm + "/TC " + llvm + "/DRC_INVOKED " + llvm + "/DX=1 " + llvm +
                        "/I<app/include> " + llvm + "${toolchain.sysinclude}<tree/include> " + llvm + "/Fi${tmp}/preprocessed.rc " + llvm +
                        "${toolchain.inputs} " + llvm + "<app/app.rc> ");
    EXPECT_EQ(s[1], " ${toolchain.rc} /nologo " + llvm + "/no-preprocess " + exe + "/DX=1 /I <app> /I <app/include> " + exe + "/I " + exe +
                        "<tree/include> /FO ${out}/app.rc.res " + llvm + "${tmp}/preprocessed.rc " + exe + "<app/app.rc> ");
}

// Rule 9: the link of a program with a manifest writes none of its own
// (/MANIFEST:NO with msvc).
TEST(CXX017, MsvcLinkWithAManifestWritesNone) {
    cxx::FieldValues f{{"objects", Value::List({Value::Path("app/a.obj")})}, {"manifest", Value::Bool(true)}};
    auto r = cxx::Translate("cxx.link", f, context("msvc"));
    ASSERT_TRUE(std::get_if<cxx::Command>(&r));
    auto s = steps(std::get<cxx::Command>(r));
    EXPECT_TRUE(has(s[0], "/MANIFEST:NO")) << s[0];
    f["manifest"] = Value::Bool(false);
    s = steps(std::get<cxx::Command>(cxx::Translate("cxx.link", f, context("msvc"))));
    EXPECT_FALSE(has(s[0], "/MANIFEST:NO")) << s[0];
}

// Rules 6 and 8: the generated script, written in the job's temporary
// directory, holds VERSIONINFO and the manifest by its file name, which
// the job finds in the manifest's directory.
TEST(CXX017, S04_TheGeneratedScriptHoldsVersionInfo) {
    auto c = command(generated("2.5.1", {{"CompanyName", Value::String("Acme AB")}, {"FileDescription", Value::String("Acme app")}}, true), context());
    ASSERT_EQ(c.outputs, std::vector<std::string>{"jolt-resources.rc.o"});
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, cxx::GeneratedScriptName);
    std::vector<std::string> lines;
    for (const auto& l : c.files[0].second) lines.push_back(shown(l));
    const std::string text = joined(lines);
    for (const char* want : {"#pragma code_page(65001)\n", "1 VERSIONINFO\n", "FILEVERSION 2,5,1,0\n", "PRODUCTVERSION 2,5,1,0\n", "FILEFLAGSMASK 0x3F\n",
                             "FILEFLAGS 0x0\n", "FILEOS 0x40004", "FILETYPE 0x1", "BLOCK \"040904B0\"\n",
                             "      VALUE \"CompanyName\", \"Acme AB\"\n      VALUE \"FileDescription\", \"Acme app\"\n      VALUE \"FileVersion\", \"2.5.1\"\n"
                             "      VALUE \"ProductVersion\", \"2.5.1\"\n",
                             "VALUE \"Translation\", 0x0409, 1200\n", "1 24 \"app.manifest\"\n"}) {
        EXPECT_NE(text.find(want), std::string::npos) << want << "\n" << text;
    }
    auto s = steps(c);
    EXPECT_TRUE(has(s[0], "--include-dir=<app>")) << s[0];
    EXPECT_TRUE(has(s[0], "-i ${tmp}/jolt-resources.rc")) << s[0];
    // Its input: the manifest, counted by content.
    ASSERT_EQ(c.inputs.size(), 1u);
    EXPECT_EQ(c.inputs[0].text, "app/app.manifest");
}

TEST(CXX017, GeneratedScriptOfADll) {
    auto lines = cxx::GeneratedScript(generated("10.0.19041.1", {{"FileVersion", Value::String("10.0 (build)")}}, true, "shared"));
    const std::string text = joined(lines);
    EXPECT_NE(text.find("FILEVERSION 10,0,19041,1\n"), std::string::npos) << text;
    EXPECT_NE(text.find("FILETYPE 0x2"), std::string::npos) << text;
    // version_info's FileVersion over cxx.version's.
    EXPECT_NE(text.find("VALUE \"FileVersion\", \"10.0 (build)\"\n"), std::string::npos) << text;
    EXPECT_NE(text.find("VALUE \"ProductVersion\", \"10.0.19041.1\"\n"), std::string::npos) << text;
    EXPECT_NE(text.find("2 24 \"app.manifest\"\n"), std::string::npos) << text;
}

// A manifest without a version: no VERSIONINFO.
TEST(CXX017, AManifestAloneHasNoVersionInfo) {
    const std::string text = joined(cxx::GeneratedScript(generated("", {}, true)));
    EXPECT_EQ(text.find("VERSIONINFO"), std::string::npos) << text;
    EXPECT_NE(text.find("1 24 \"app.manifest\""), std::string::npos) << text;
}

// Values of any Unicode text, quoted for the resource compiler.
TEST(CXX017, VersionStringsAreQuoted) {
    const std::string text = joined(cxx::GeneratedScript(generated("1", {{"Comments", Value::String("Å \"q\" \\ x\ty")}})));
    EXPECT_NE(text.find("VALUE \"Comments\", \"Å \"\"q\"\" \\\\ x\\ty\"\n"), std::string::npos) << text;
    EXPECT_NE(text.find("FILEVERSION 1,0,0,0\n"), std::string::npos) << text;
}

TEST(CXX017, GeneratedJobWithClangAndMsvcSetsUtf8) {
    auto s = steps(command(generated("1.2"), context("clang")));
    EXPECT_TRUE(has(s[1], "/no-preprocess /C 65001")) << s[1];
    s = steps(command(generated("1.2"), context("msvc")));
    EXPECT_NE(s[1].find("${" + std::string(cxx::MsvcIfLlvmRc) + "}/C ${" + std::string(cxx::MsvcIfLlvmRc) + "}65001"), std::string::npos) << s[1];
}

// Rule 7: one to four parts of decimal digits, each from 0 to 65535.
TEST(CXX017, S05_VersionsAreParsed) {
    EXPECT_EQ(cxx::ParseVersion("1"), (std::array<unsigned, 4>{1, 0, 0, 0}));
    EXPECT_EQ(cxx::ParseVersion("1.2"), (std::array<unsigned, 4>{1, 2, 0, 0}));
    EXPECT_EQ(cxx::ParseVersion("10.0.19041.1"), (std::array<unsigned, 4>{10, 0, 19041, 1}));
    EXPECT_EQ(cxx::ParseVersion("65535.0"), (std::array<unsigned, 4>{65535, 0, 0, 0}));
    for (const char* bad : {"", "1.70000", "65536", "1.2.3.4.5", "1..2", ".1", "1.", "1.x", "-1", "1 .2", "v1"}) {
        EXPECT_FALSE(cxx::ParseVersion(bad)) << bad;
    }
    const std::string e = error(generated("1.70000"), context());
    for (const char* name : {"\"app\"", "cxx.version", "\"1.70000\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
}

TEST(CXX017, S06_UnknownVersionInfoKeysAreErrors) {
    const std::string e = error(generated("1.0", {{"CompanyNmae", Value::String("Acme AB")}}), context());
    EXPECT_NE(e.find("\"CompanyNmae\""), std::string::npos) << e;
    for (const auto& n : cxx::VersionInfoNames()) EXPECT_NE(e.find(n), std::string::npos) << n << "\n" << e;
    // Every standard name is a key.
    std::vector<std::pair<std::string, Value>> all;
    for (const auto& n : cxx::VersionInfoNames()) all.emplace_back(n, Value::String("x"));
    EXPECT_EQ(error(generated("1.0", all), context()), "");
}

// Rule 2: resources and a manifest only for os windows, and not for a
// static library.
TEST(CXX017, S09_ResourcesOnlyForWindowsExecutablesAndDlls) {
    std::string e = error(script(), context("gcc", "linux"));
    for (const char* name : {"\"app\"", "cxx.resources", "\"linux-amd64-gcc\""}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    e = error(generated("", {}, true), context("gcc", "linux"));
    EXPECT_NE(e.find("cxx.manifest"), std::string::npos) << e;
    e = error(script("static"), context());
    for (const char* name : {"\"app\"", "cxx.resources", "static library"}) EXPECT_NE(e.find(name), std::string::npos) << name << "\n" << e;
    e = error(generated("", {}, true, "static"), context());
    EXPECT_NE(e.find("cxx.manifest"), std::string::npos) << e;
    EXPECT_EQ(error(script("shared"), context()), "");
}

TEST(CXX017, ResourceCompilerNames) {
    EXPECT_EQ(cxx::ResourceCompilerName("gcc"), "windres");
    EXPECT_EQ(cxx::ResourceCompilerName("clang"), "llvm-rc");
    EXPECT_EQ(cxx::ResourceCompilerName("msvc"), "rc");
}

// Rule 3: a field cxx.resource doesn't know isn't among its fields.
TEST(CXX017, TheFieldsOfCxxResource) {
    EXPECT_TRUE(cxx::IsPrimitive("cxx.resource"));
    std::vector<std::string> names;
    for (const auto& f : cxx::Fields("cxx.resource")) names.push_back(f.name);
    EXPECT_EQ(names, (std::vector<std::string>{"source", "defines", "incpaths", "candidates", "type", "version", "version_info", "manifest"}));
}

// Rule 11: a program for Windows linked by gcc or clang has no time stamp
// in its header.
TEST(CXX017, S11_AWindowsLinkWritesNoTimeStamp) {
    cxx::FieldValues f{{"objects", Value::List({Value::Path("app/a.o")})}};
    for (const char* toolchain : {"gcc", "clang"}) {
        auto s = steps(std::get<cxx::Command>(cxx::Translate("cxx.link", f, context(toolchain))));
        EXPECT_TRUE(has(s[0], "-Wl,--no-insert-timestamp")) << s[0];
        s = steps(std::get<cxx::Command>(cxx::Translate("cxx.link", f, context(toolchain, "linux"))));
        EXPECT_FALSE(has(s[0], "-Wl,--no-insert-timestamp")) << s[0];
    }
}

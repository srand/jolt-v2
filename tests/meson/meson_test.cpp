// Unit tests of rule.meson's primitives (MESON-001, MESON-002): their
// commands, the settings configure passes, and the import of a Meson
// project's Ninja graph.
#include "cmake/native.hpp"
#include "cmake/ninja.hpp"
#include "meson/meson.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "gcc") {
    cxx::Context c;
    c.config_name = toolchain == "msvc" ? "windows-amd64-msvc" : "linux-amd64-gcc";
    c.toolchain = std::move(toolchain);
    c.target_os = "linux";
    c.target_arch = "amd64";
    c.exec_os = "linux";
    c.exec_arch = "amd64";
    c.task_name = "pix";
    c.files_below = [](const std::string&) { return std::vector<std::string>{"pix/src/a.c", "pix/src/meson.build"}; };
    return c;
}

std::string text(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) s += seg.kind == dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
    return s;
}

std::string joined(const std::vector<Value>& run) {
    std::string a;
    for (const auto& v : run) a += (a.empty() ? "" : " ") + text(v);
    return a;
}

cxx::FieldValues pix() {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("pix/src"));
    f.emplace("libs", Value::List({Value::String("pix")}));
    return f;
}

cmake::ninja::Graph parse(const std::string& text) {
    auto g = cmake::ninja::Parse("build.ninja", [&](const std::string& p) -> std::optional<std::string> {
        if (p == "build.ninja") return text;
        return std::nullopt;
    });
    if (auto* e = std::get_if<std::string>(&g)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cmake::ninja::Graph>(g);
}

cmake::ninja::ImportOptions options(const cmake::ninja::Graph& g) {
    cmake::ninja::ImportOptions o;
    o.source_dir = cmake::native::SourceDir;
    o.build_dir = cmake::native::BuildDir;
    o.programs = meson::ConfiguredPrograms("[binaries]\nc = ['/usr/bin/gcc']\ncpp = ['/usr/bin/g++']\nar = ['/usr/bin/ar']\n", g);
    o.allowed = {"/bin/sh"};
    o.default_targets = g.defaults;
    o.configured = [](const std::string& p) { return p == "build.ninja" || p.starts_with("meson-private/"); };
    return o;
}

// A graph as Meson writes it: compiles, an archive, a custom target, and
// Meson's own edges.
const char* pixNinja = R"(ninja_required_version = 1.8.2
rule c_COMPILER
 command = /usr/bin/gcc $ARGS -MD -MQ $out -MF $DEPFILE -o $out -c $in
 deps = gcc
 depfile = $DEPFILE_UNQUOTED
 description = Compiling C object $out
rule STATIC_LINKER
 command = rm -f $out && /usr/bin/ar $LINK_ARGS $out $in
 description = Linking static target $out
rule CUSTOM_COMMAND
 command = $COMMAND
 description = $DESC
 restat = 1
rule REGENERATE_BUILD
 command = /opt/py/bin/python3.14 /opt/meson/bin/meson --internal regenerate /jolt/src .
 description = Regenerating build files
 generator = 1
build PHONY: phony
build version.h: CUSTOM_COMMAND ../src/gen.py | /bin/sh
 COMMAND = /bin/sh -c 'python3 "$$0" "$$1"' ../src/gen.py version.h
 description = Generating$ version$ with$ a$ custom$ command
build libpix.a.p/a.c.o: c_COMPILER ../src/a.c || version.h
 DEPFILE = libpix.a.p/a.c.o.d
 DEPFILE_UNQUOTED = libpix.a.p/a.c.o.d
 ARGS = -Ilibpix.a.p -I. -I../src -O3
build libpix.a: STATIC_LINKER libpix.a.p/a.c.o
 LINK_ARGS = csrD
build libpix.a.p/libpix.so.symbols: CUSTOM_COMMAND libpix.a
 COMMAND = /opt/py/bin/python3.14 /opt/meson/bin/meson --internal symbolextractor /jolt/build libpix.a libpix.a libpix.a.p/libpix.so.symbols
build install: phony meson-internal__install
build meson-internal__install: CUSTOM_COMMAND PHONY | all
 COMMAND = /opt/py/bin/python3.14 /opt/meson/bin/meson install --no-rebuild
build all: phony libpix.a libpix.a.p/libpix.so.symbols
build build.ninja: REGENERATE_BUILD ../src/meson.build meson-private/coredata.dat
build reconfigure: REGENERATE_BUILD PHONY
build ../src/meson.build meson-private/coredata.dat: phony
default all
)";

}  // namespace

// ---- the opaque job (MESON-001)

TEST(MESON001, S01_OneMesonJobConfiguresBuildsAndInstallsInThatOrder) {
    auto r = meson::Translate("meson", pix(), context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    ASSERT_EQ(c.steps.size(), 3u);
    EXPECT_EQ(c.steps[0].first, "configure");
    EXPECT_EQ(c.steps[1].first, "build");
    EXPECT_EQ(c.steps[2].first, "install");
    std::vector<Value> install(c.run.end() - static_cast<std::ptrdiff_t>(c.steps[2].second), c.run.end());
    EXPECT_EQ(joined(install), "<host.meson> install -C <tmp>/build --no-rebuild --destdir <out>");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libpix.a"}));
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Path("pix/src/a.c"), Value::Path("pix/src/meson.build")}));
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"meson", "ninja"}));
    EXPECT_EQ(c.system_programs, (std::vector<std::string>{"/bin/sh"}));
}

TEST(MESON001, TheSettingsInOrderAndTheNativeFile) {
    auto f = pix();
    f.emplace("prefix_path", Value::List({Value::Generated("zlib#2", "install/"), Value::Generated("png#3", "install/")}));
    f.emplace("options", Value::List({Value::String("tests=false")}));
    std::string a = joined(meson::Settings(f, Value::String("/n.ini"), true));
    EXPECT_EQ(a, "-Dbuildtype=release -Dprefix=/install -Dlibdir=lib -Ddefault_library=static -Dwrap_mode=nodownload --native-file /n.ini "
                 "-Dcmake_prefix_path=['<install/>', '<install/>'] "
                 "-Dc_args=['-ffile-prefix-map=<ws>=/jolt/ws', '-ffile-prefix-map=<out>=/jolt/out', '-ffile-prefix-map=<deps>=/jolt/deps', "
                 "'-ffile-prefix-map=<tmp>=/jolt/tmp', '-ffile-prefix-map=<home>=/jolt/home'] "
                 "-Dcpp_args=['-ffile-prefix-map=<ws>=/jolt/ws', '-ffile-prefix-map=<out>=/jolt/out', '-ffile-prefix-map=<deps>=/jolt/deps', "
                 "'-ffile-prefix-map=<tmp>=/jolt/tmp', '-ffile-prefix-map=<home>=/jolt/home'] -Dtests=false");
    // shared, and without prefix maps or dependencies.
    auto g = pix();
    g.emplace("shared", Value::Bool(true));
    EXPECT_EQ(joined(meson::Settings(g, Value::String("/n.ini"), false)),
              "-Dbuildtype=release -Dprefix=/install -Dlibdir=lib -Ddefault_library=shared -Dwrap_mode=nodownload --native-file /n.ini");
    // The native file: the toolchain's compilers and archiver, and its sysroot with the compilers.
    auto ctx = context();
    EXPECT_EQ(joined(meson::NativeFileLines(ctx)), "[binaries] c = ['<toolchain.cc>'] cpp = ['<toolchain.cxx>'] ar = ['<toolchain.ar>']");
    ctx.sysroot = true;
    EXPECT_EQ(joined(meson::NativeFileLines(ctx)), "[binaries] c = ['<toolchain.cc>', '--sysroot=<toolchain.sysroot>'] "
                                                   "cpp = ['<toolchain.cxx>', '--sysroot=<toolchain.sysroot>'] ar = ['<toolchain.ar>']");
}

TEST(MESON001, S04_OptionsReplaceTheRulesSettingsInPlace) {
    auto f = pix();
    f.emplace("options", Value::List({Value::String("buildtype=debug"), Value::String("tests=false"), Value::String("c_args=-O0")}));
    std::string a = joined(meson::Settings(f, Value::String("/n.ini"), true));
    EXPECT_TRUE(a.starts_with("-Dbuildtype=debug -Dprefix=/install")) << a;
    EXPECT_EQ(a.find("-Dbuildtype=release"), std::string::npos) << a;
    EXPECT_EQ(a.find("-Dc_args=['"), std::string::npos) << a;  // c_args replaced, cpp_args kept
    EXPECT_NE(a.find("-Dcpp_args=['"), std::string::npos) << a;
    EXPECT_NE(a.find("-Dc_args=-O0 -Dcpp_args="), std::string::npos) << a;
    EXPECT_TRUE(a.ends_with("-Dtests=false")) << a;
}

TEST(MESON001, S07_ASrcdirWithoutMesonBuildIsAnEvaluationError) {
    auto ctx = context();
    ctx.files_below = [](const std::string&) { return std::vector<std::string>{"pix/empty/README"}; };
    auto f = pix();
    f["srcdir"] = Value::Path("pix/empty");
    auto r = meson::Translate("meson", f, ctx);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the directory \"pix/empty\" of the task \"pix\" has no meson.build");
}

TEST(MESON001, S10_MsvcIsAnEvaluationError) {
    for (const char* kind : {"meson", "meson.configure"}) {
        auto r = meson::Translate(kind, pix(), context("msvc"));
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << kind;
        EXPECT_EQ(std::get<std::string>(r), "the task \"pix\" can't use rule.meson in the configuration \"windows-amd64-msvc\": its toolchain is msvc, "
                                            "which rule.meson doesn't support");
    }
}

TEST(MESON001, S11_CrossCompilingIsAnEvaluationError) {
    auto ctx = context();
    ctx.config_name = "linux-arm64-gcc";
    ctx.target_arch = "arm64";
    for (const char* kind : {"meson", "meson.configure"}) {
        auto r = meson::Translate(kind, pix(), ctx);
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << kind;
        EXPECT_EQ(std::get<std::string>(r), "the task \"pix\" can't use rule.meson in the configuration \"linux-arm64-gcc\": it builds for linux-arm64 on "
                                            "linux-amd64, and cross-compiling Meson projects isn't supported yet");
    }
}

TEST(MESON001, TheSharedLibrariesAndProgramsAreDeclaredOutputs) {
    auto f = pix();
    f.emplace("shared", Value::Bool(true));
    f.emplace("programs", Value::List({Value::String("pixtool")}));
    auto r = meson::Translate("meson", f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r));
    EXPECT_EQ(std::get<cxx::Command>(r).outputs,
              (std::vector<std::string>{"install/", "install/include/", "install/lib/libpix.so", "libpix.so", "install/bin/pixtool"}));
}

// With pkgconfig, the job that installs the tree writes the list of the
// task's libraries, and its modules, and for the install job where their
// requirements are found, are among its files (MESON-001 S15-S17).
TEST(MESON001, WithPkgconfigTheInstallingJobWritesItsListOfLibraries) {
    auto f = pix();
    f["libs"] = Value::List(std::vector<Value>{});
    f.emplace("pkgconfig", Value::List({Value::String("absl_log")}));
    auto r = meson::Translate("meson", f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "jolt-pkgconfig.libs"}));
    ASSERT_EQ(c.files.size(), 2u);
    EXPECT_EQ(c.files[1].first, "jolt-pkgconfig-modules");

    f.emplace("configured", Value::List({Value::Generated("c", "build/")}));
    f.emplace("imported", Value::List({Value::Generated("i", "meson.edges")}));
    f.emplace("pkgconfig_path", Value::List({Value::Generated("absl#0", "install/")}));
    auto in = meson::Translate("meson.install", f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(in)) << std::get<std::string>(in);
    const auto& i = std::get<cxx::Command>(in);
    EXPECT_EQ(i.outputs, (std::vector<std::string>{"install/", "install/include/", "jolt-pkgconfig.libs"}));
    ASSERT_EQ(i.files.size(), 2u);
    EXPECT_EQ(i.files[0].first, "jolt-pkgconfig-path");
    EXPECT_EQ(i.files[1].first, "jolt-pkgconfig-modules");
    // With libs too, an error.
    f["libs"] = Value::List({Value::String("pix")});
    EXPECT_TRUE(std::holds_alternative<std::string>(meson::Translate("meson.install", f, context())));
}

// ---- the native mode (MESON-002)

TEST(MESON002, TheConfigureJobWritesTheNinjaGraphAtFixedPaths) {
    auto f = pix();
    auto r = meson::Translate("meson.configure", f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    EXPECT_EQ(joined(c.run), "<host.meson> setup --backend=ninja /jolt/src /jolt/build -Dbuildtype=release -Dprefix=/install -Dlibdir=lib "
                             "-Ddefault_library=static -Dwrap_mode=nodownload --native-file /jolt/build/jolt-native.ini");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"build/"}));
    // Those the task grants are added by the evaluator (DSL-015).
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"meson", "ninja"}));
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "jolt-native.ini");
}

TEST(MESON002, TheImportAndInstallJobs) {
    cxx::FieldValues imp;
    imp.emplace("configured", Value::List({Value::Generated("c", "build/")}));
    imp.emplace("srcdir", Value::Path("pix/src"));
    auto r = meson::Translate("meson.import", imp, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r));
    EXPECT_TRUE(std::get<cxx::Command>(r).run.empty());
    EXPECT_EQ(std::get<cxx::Command>(r).outputs, (std::vector<std::string>{"meson.edges"}));
    EXPECT_EQ(std::get<cxx::Command>(r).hosts, (std::vector<std::string>{"meson", "ninja"}));

    auto ins = pix();
    ins.emplace("configured", Value::List({Value::Generated("c", "build/")}));
    ins.emplace("imported", Value::List({Value::Generated("i", "meson.edges")}));
    auto in = meson::Translate("meson.install", ins, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(in));
    const auto& c = std::get<cxx::Command>(in);
    EXPECT_EQ(joined(c.run), "<host.meson> install -C /jolt/build --no-rebuild --destdir <out>");
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Generated("c", "build/"), Value::Generated("i", "meson.edges")}));
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libpix.a"}));
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"meson"}));
}

TEST(MESON002, S01_OneJobPerEdgeThatTheDefaultTargetsAndTheInstallStepNeed) {
    auto g = parse(pixNinja);
    auto r = cmake::ninja::Import(g, options(g));
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& v = std::get<std::vector<cmake::ninja::Imported>>(r);
    std::vector<std::string> labels;
    for (const auto& e : v) labels.push_back(e.label);
    EXPECT_EQ(labels, (std::vector<std::string>{"version.h", "libpix.a.p/a.c.o", "libpix.a", "libpix.a.p/libpix.so.symbols"}));
    using K = cmake::ninja::FileRef::Kind;
    EXPECT_EQ(v[1].inputs, (std::vector<cmake::ninja::FileRef>{{K::source, "a.c", 0}, {K::edge, "version.h", 0}}));
    EXPECT_EQ(v[1].depfile, "libpix.a.p/a.c.o.d");
    EXPECT_EQ(v[1].description, "Compiling C object libpix.a.p/a.c.o");
    auto cmd = [](const cmake::ninja::Imported& e) {
        std::string s;
        for (const auto& p : e.command) s += p.placeholder ? "${" + p.text + "}" : p.text;
        return s;
    };
    EXPECT_EQ(cmd(v[2]), "rm -f libpix.a && ${toolchain.ar} csrD libpix.a libpix.a.p/a.c.o");
    // S04: meson --internal runs the meson, and the interpreter, of the machine that runs the job.
    EXPECT_EQ(cmd(v[3]), "${host.meson.interpreter} ${host.meson} --internal symbolextractor /jolt/build libpix.a libpix.a libpix.a.p/libpix.so.symbols");
    // The created jobs are meson.edge jobs.
    dsl::DeclaredJob imp;
    imp.id = "pix@linux-amd64-gcc/meson#1";
    imp.kind = "meson.import";
    imp.fields["srcdir"] = Value::Path("pix/src");
    imp.fields["configured"] = Value::List({Value::Generated("pix@linux-amd64-gcc/meson#0", "build/")});
    auto created = cmake::native::CreatedJobs(imp, cmake::native::EncodeEdges("meson.import", v));
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<cmake::native::CreatedJob>>(created);
    ASSERT_EQ(jobs.size(), 4u);
    EXPECT_EQ(jobs[1].job.kind, "meson.edge");
    EXPECT_EQ(jobs[1].job.inputs, (std::vector<Value>{Value::Path("pix/src/a.c"), Value::Generated("pix@linux-amd64-gcc/meson#1.0", "build/version.h")}));
    // A cmake.import's result isn't a meson.import's.
    imp.kind = "cmake.import";
    EXPECT_TRUE(std::holds_alternative<std::string>(cmake::native::CreatedJobs(imp, cmake::native::EncodeEdges("meson.import", v))));
}

TEST(MESON002, ConfiguredProgramsComeFromTheNativeFileAndTheRegenerateEdge) {
    auto g = parse("rule REGENERATE_BUILD\n command = /usr/bin/meson --internal regenerate /jolt/src .\n generator = 1\n"
                   "build build.ninja: REGENERATE_BUILD\n");
    auto p = meson::ConfiguredPrograms("[binaries]\nc = ['/sdk/gcc', '--sysroot=/sdk/root']\ncpp = ['/sdk/g++', '--sysroot=/sdk/root']\nar = ['/sdk/ar']\n", g);
    EXPECT_EQ(p, (std::vector<std::pair<std::string, std::string>>{{"/sdk/gcc", "toolchain.cc"},
                                                                   {"/sdk/root", "toolchain.sysroot"},
                                                                   {"/sdk/g++", "toolchain.cxx"},
                                                                   {"/sdk/root", "toolchain.sysroot"},
                                                                   {"/sdk/ar", "toolchain.ar"},
                                                                   {"/usr/bin/meson", "host.meson"}}));
}

TEST(MESON002, S07_AnEdgeWithDyndepFailsTheImportJob) {
    auto g = parse("rule fc\n command = /usr/bin/gcc -c $in -o $out\n"
                   "build mod.o: fc ../src/mod.f90 || mod.dd\n dyndep = mod.dd\n"
                   "build mod.dd: fc ../src/mod.f90\n"
                   "build all: phony mod.o\ndefault all\n");
    auto r = cmake::ninja::Import(g, options(g));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the edge \"mod.o\" has dyndep, which isn't supported yet");
}

TEST(MESON002, S08_AnEdgeNamingAnOutsidePathFailsTheImportJob) {
    auto g = parse("rule c_COMPILER\n command = /usr/bin/gcc $ARGS -c $in -o $out\n"
                   "build x.o: c_COMPILER ../src/x.c\n ARGS = -I/opt/vendor/include\n"
                   "build all: phony x.o\ndefault all\n");
    auto r = cmake::ninja::Import(g, options(g));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("the edge \"x.o\" names \"/opt/vendor/include\""), std::string::npos) << std::get<std::string>(r);
}

// Meson names a target's private directory relative to the build directory,
// joined to -I: src/libpix.a.p isn't the path /libpix.a.p after a flag -Isrc.
TEST(MESON002, S08_ATargetsPrivateDirectoryInASubdirectoryIsNoOutsidePath) {
    auto g = parse("rule c_COMPILER\n command = /usr/bin/gcc $ARGS -c $in -o $out\n"
                   "build src/libpix.a.p/x.c.o: c_COMPILER ../src/src/x.c\n ARGS = -Isrc/libpix.a.p -Isrc -I../src/src -O3\n"
                   "build all: phony src/libpix.a.p/x.c.o\ndefault all\n");
    auto r = cmake::ninja::Import(g, options(g));
    ASSERT_FALSE(std::holds_alternative<std::string>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<std::vector<cmake::ninja::Imported>>(r).size(), 1u);
}

TEST(MESON002, S09_TheRegenerateEdgeIsntImported) {
    auto g = parse(pixNinja);
    auto r = cmake::ninja::Import(g, options(g));
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::ninja::Imported>>(r));
    for (const auto& e : std::get<std::vector<cmake::ninja::Imported>>(r)) {
        EXPECT_NE(e.label, "build.ninja");
        EXPECT_NE(e.label, "reconfigure");
    }
}

TEST(MESON002, S04_ALinkReadsTheSharedLibraryItsCommandNames) {
    auto g = parse("rule c_LINKER\n command = /usr/bin/gcc $ARGS -o $out $in $LINK_ARGS\n"
                   "rule SHSYM\n command = /usr/bin/meson --internal symbolextractor /jolt/build $in $IMPLIB $out\n"
                   "build libpix.so: c_LINKER ../src/a.c\n LINK_ARGS = -shared\n"
                   "build libpix.so.p/libpix.so.symbols: SHSYM libpix.so\n IMPLIB = libpix.so\n"
                   "build pixtool: c_LINKER ../src/tool.c | libpix.so.p/libpix.so.symbols\n LINK_ARGS = -Wl,--as-needed libpix.so\n"
                   "build all: phony pixtool\ndefault all\n");
    auto o = options(g);
    o.programs.emplace_back("/usr/bin/meson", "host.meson");
    o.command_outputs = true;
    auto r = cmake::ninja::Import(g, o);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& v = std::get<std::vector<cmake::ninja::Imported>>(r);
    ASSERT_EQ(v.size(), 3u);
    using K = cmake::ninja::FileRef::Kind;
    EXPECT_EQ(v[2].inputs, (std::vector<cmake::ninja::FileRef>{{K::source, "tool.c", 0}, {K::edge, "libpix.so.p/libpix.so.symbols", 1}, {K::edge, "libpix.so", 0}}));
    // rule.cmake's import doesn't look for them.
    o.command_outputs = false;
    auto c = cmake::ninja::Import(g, o);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::ninja::Imported>>(c));
    EXPECT_EQ(std::get<std::vector<cmake::ninja::Imported>>(c)[2].inputs.size(), 2u);
}

namespace {

// As Meson writes a shared library with version and soversion and an
// executable that links it: the library's versioned names are links that
// meson setup writes, which no edge outputs.
const char* versionedNinja = R"(rule c_COMPILER
 command = /usr/bin/gcc $ARGS -o $out -c $in
rule c_LINKER
 command = /usr/bin/gcc $ARGS -o $out $in $LINK_ARGS
build libfoo.so.1.2.3.p/foo.c.o: c_COMPILER ../src/foo.c
build libfoo.so.1.2.3: c_LINKER libfoo.so.1.2.3.p/foo.c.o
 LINK_ARGS = -shared -Wl,-soname,libfoo.so.1
build app.p/app.c.o: c_COMPILER ../src/app.c
build app: c_LINKER app.p/app.c.o | libfoo.so
 LINK_ARGS = libfoo.so.1.2.3
build all: phony libfoo.so.1.2.3 app
build meson-implicit-outs: phony libfoo.so.1 libfoo.so
default all
)";

}  // namespace

TEST(MESON002, S12_TheSetupLinksThatNameAnEdgesOutputAreLeftOutOfTheConfigureJobsArtifact) {
    auto g = parse(versionedNinja);
    const std::vector<meson::Link> links = {{"libfoo.so", "libfoo.so.1"},
                                            {"libfoo.so.1", "libfoo.so.1.2.3"},
                                            // A link to a file configure wrote stays, as does one that
                                            // names nothing an edge outputs, which then breaks
                                            // CACHE-004's target rule as before.
                                            {"meson-info/latest", "intro.json"},
                                            {"dangling", "nothing"},
                                            {"absolute", "/jolt/build/libfoo.so.1.2.3"},
                                            {"sub/up", "../libfoo.so.1.2.3"}};
    auto written = [](const std::string& p) { return p == "meson-info/intro.json"; };
    auto left = meson::SetupLinks(links, written, g, cmake::native::BuildDir);
    EXPECT_EQ(left, (std::vector<meson::Link>{{"libfoo.so", "libfoo.so.1"}, {"libfoo.so.1", "libfoo.so.1.2.3"}, {"sub/up", "../libfoo.so.1.2.3"}}));
    // A cycle names nothing.
    EXPECT_TRUE(meson::SetupLinks({{"x", "y"}, {"y", "x"}}, written, g, cmake::native::BuildDir).empty());
    // Recorded and read back.
    EXPECT_EQ(meson::EncodeLinks(left), "libfoo.so\tlibfoo.so.1\nlibfoo.so.1\tlibfoo.so.1.2.3\nsub/up\t../libfoo.so.1.2.3\n");
    EXPECT_EQ(meson::ParseLinks(meson::EncodeLinks(left)), left);
    EXPECT_TRUE(meson::ParseLinks("").empty());
}

TEST(MESON002, S12_ASetupLinkIsMadeByTheJobOfTheEdgeThatOutputsWhatItNames) {
    auto g = parse(versionedNinja);
    auto o = options(g);
    o.command_outputs = true;
    o.links = {{"libfoo.so", "libfoo.so.1"}, {"libfoo.so.1", "libfoo.so.1.2.3"}};
    auto r = cmake::ninja::Import(g, o);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::ninja::Imported>>(r)) << std::get<std::string>(r);
    const auto& v = std::get<std::vector<cmake::ninja::Imported>>(r);
    std::vector<std::string> labels;
    for (const auto& e : v) labels.push_back(e.label);
    EXPECT_EQ(labels, (std::vector<std::string>{"libfoo.so.1.2.3.p/foo.c.o", "libfoo.so.1.2.3", "app.p/app.c.o", "app"}));
    const auto& lib = v[1];
    EXPECT_EQ(lib.outputs, (std::vector<std::string>{"libfoo.so.1.2.3", "libfoo.so", "libfoo.so.1"}));
    EXPECT_EQ(lib.links, (std::vector<std::pair<std::string, std::string>>{{"libfoo.so", "libfoo.so.1"}, {"libfoo.so.1", "libfoo.so.1.2.3"}}));
    // A job that reads a link reads it from that job.
    using K = cmake::ninja::FileRef::Kind;
    EXPECT_EQ(v[3].inputs, (std::vector<cmake::ninja::FileRef>{{K::edge, "app.p/app.c.o", 2}, {K::edge, "libfoo.so", 1}, {K::edge, "libfoo.so.1.2.3", 1}}));
    EXPECT_TRUE(v[0].links.empty());
    // Without them, reading a link fails the import as a file neither an
    // edge nor configure wrote.
    o.links.clear();
    auto without = cmake::ninja::Import(g, o);
    ASSERT_TRUE(std::holds_alternative<std::string>(without));
    EXPECT_NE(std::get<std::string>(without).find("\"libfoo.so\""), std::string::npos) << std::get<std::string>(without);

    // The meson.edge job makes them after its command, as its field links
    // says, path and target in turn.
    dsl::DeclaredJob imp;
    imp.id = "foo@linux-amd64-gcc/meson#1";
    imp.kind = "meson.import";
    imp.rule = "meson";
    imp.fields["srcdir"] = Value::Path("third_party/foo/src");
    imp.fields["configured"] = Value::List({Value::Generated("foo@linux-amd64-gcc/meson#0", "build/")});
    const std::string encoded = cmake::native::EncodeEdges("meson.import", v);
    auto created = cmake::native::CreatedJobs(imp, encoded);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::native::CreatedJob>>(created)) << std::get<std::string>(created);
    const auto& jobs = std::get<std::vector<cmake::native::CreatedJob>>(created);
    ASSERT_EQ(jobs.size(), 4u);
    EXPECT_EQ(jobs[1].job.outputs, (std::vector<std::string>{"build/libfoo.so.1.2.3", "build/libfoo.so", "build/libfoo.so.1"}));
    EXPECT_EQ(jobs[1].job.fields.at("links"), Value::List({Value::String("libfoo.so"), Value::String("libfoo.so.1"), Value::String("libfoo.so.1"),
                                                         Value::String("libfoo.so.1.2.3")}));
    EXPECT_FALSE(jobs[0].job.fields.contains("links"));
    EXPECT_EQ(jobs[3].job.inputs[1], Value::Generated("foo@linux-amd64-gcc/meson#1.1", "build/libfoo.so"));
    // A result from before links, of version 1, still reads, without them.
    std::vector<cmake::ninja::Imported> plain = v;
    for (auto& e : plain) e.links.clear();
    std::string v1 = cmake::native::EncodeEdges("meson.import", plain);
    ASSERT_TRUE(v1.find("meson.edges 2") != std::string::npos) << v1;
    v1.replace(v1.find("meson.edges 2"), 13, "meson.edges 1");
    // Version 1 has no count of links after each command: drop them.
    std::string old;
    {
        // Re-encode without the trailing "0" counts: rebuild from the parts.
        std::vector<std::string> parts;
        std::size_t i = 0;
        while (i < v1.size()) {
            std::size_t space = v1.find(' ', i);
            std::size_t n = std::stoul(v1.substr(i, space - i));
            parts.push_back(v1.substr(space + 1, n));
            i = space + 1 + n + 1;
        }
        // header, count, then per edge: label, description, depfile, outputs, inputs, command, links.
        std::vector<std::string> kept{parts[0], parts[1]};
        std::size_t k = 2;
        for (std::size_t e = 0; e < std::stoul(parts[1]); ++e) {
            for (int m = 0; m < 3; ++m) kept.push_back(parts[k++]);
            std::size_t outs = std::stoul(parts[k]);
            for (std::size_t m = 0; m <= outs; ++m) kept.push_back(parts[k++]);
            std::size_t ins = std::stoul(parts[k]);
            kept.push_back(parts[k++]);
            for (std::size_t m = 0; m < ins; ++m) {
                const std::string kind = parts[k];
                kept.push_back(parts[k++]);
                if (kind == "e" || kind == "d") kept.push_back(parts[k++]);
                kept.push_back(parts[k++]);
            }
            std::size_t cmd = std::stoul(parts[k]);
            for (std::size_t m = 0; m <= 2 * cmd; ++m) kept.push_back(parts[k++]);
            ++k;  // the links' count, 0
        }
        for (const auto& p : kept) old += std::to_string(p.size()) + " " + p + "\n";
    }
    auto fromV1 = cmake::native::CreatedJobs(imp, old);
    ASSERT_TRUE(std::holds_alternative<std::vector<cmake::native::CreatedJob>>(fromV1)) << std::get<std::string>(fromV1);
    EXPECT_EQ(std::get<std::vector<cmake::native::CreatedJob>>(fromV1).size(), 4u);
}

TEST(MESON002, ConfiguredProgramsOfAGraphMadeOnWindows) {
    auto g = parse("rule REGENERATE_BUILD\n command = \"C:\\Program Files\\Python\\python.exe\" C$:\\tools\\meson.py --internal regenerate J$:\\jolt\\src .\n generator = 1\n"
                   "build build.ninja: REGENERATE_BUILD\n");
    auto p = meson::ConfiguredPrograms("[binaries]\nc = ['C:/mingw64/bin/gcc.exe']\n", g);
    EXPECT_EQ(p, (std::vector<std::pair<std::string, std::string>>{{"C:/mingw64/bin/gcc.exe", "toolchain.cc"},
                                                                   {"C:\\Program Files\\Python\\python.exe", meson::InterpreterPlaceholder},
                                                                   {"C:\\tools\\meson.py", "host.meson"}}));
    cxx::FieldValues f = pix();
    EXPECT_NE(joined(meson::Settings(f, Value::String("/n.ini"), false, "windows")).find("-Dprefix=J:/install"), std::string::npos);
}

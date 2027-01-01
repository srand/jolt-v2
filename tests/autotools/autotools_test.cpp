// Unit tests of rule.autotools's primitives (AUTOTOOLS-001): the commands
// of autotools.configure and autotools.build, the arguments configure
// gets, and the helpers that place the work directory.
#include "autotools/autotools.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>

using namespace jolt;
using namespace jolt::testing;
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
    c.task_name = "ffi";
    c.files_below = [](const std::string&) { return std::vector<std::string>{"third_party/ffi/configure", "third_party/ffi/ffi.c"}; };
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

// The arguments of a step of a command.
std::vector<Value> stepOf(const cxx::Command& c, const std::string& name) {
    std::size_t from = 0;
    for (const auto& [n, count] : c.steps) {
        if (n == name) return std::vector<Value>(c.run.begin() + static_cast<std::ptrdiff_t>(from), c.run.begin() + static_cast<std::ptrdiff_t>(from + count));
        from += count;
    }
    return {};
}

cxx::FieldValues ffi() {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("third_party/ffi"));
    f.emplace("libs", Value::List({Value::String("ffi")}));
    return f;
}

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = autotools::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

const std::string prefixMaps = "-ffile-prefix-map=<ws>=/jolt/ws -ffile-prefix-map=<out>=/jolt/out -ffile-prefix-map=<deps>=/jolt/deps "
                               "-ffile-prefix-map=<tmp>=/jolt/tmp -ffile-prefix-map=<home>=/jolt/home";

}  // namespace

TEST(AUTOTOOLS001, S01_TheConfigureJobRunsConfigureWithTheRulesArgumentsInOrder) {
    auto c = translate("autotools.configure", ffi());
    ASSERT_EQ(c.steps.size(), 1u);
    EXPECT_EQ(c.steps[0].first, "configure");
    EXPECT_EQ(joined(c.run), "./configure --prefix=/ --enable-static --disable-shared CC=<toolchain.cc> CXX=<toolchain.cxx> AR=<toolchain.ar> "
                             "RANLIB=<toolchain.ar> sD CPPFLAGS= CFLAGS=" + prefixMaps + " CXXFLAGS=" + prefixMaps +
                             " LDFLAGS= PKG_CONFIG=/jolt/pkgconfig/bin/pkg-config");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"build/"}));
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Path("third_party/ffi/configure"), Value::Path("third_party/ffi/ffi.c")}));
    // make and the utilities, without autoreconf's programs.
    EXPECT_EQ(c.hosts.front(), "make");
    EXPECT_EQ(c.hosts.size(), 1 + autotools::Utilities().size());
    EXPECT_EQ(std::find(c.hosts.begin(), c.hosts.end(), "autoreconf"), c.hosts.end());
    EXPECT_EQ(c.system_programs, (std::vector<std::string>{"/bin/sh"}));
}

TEST(AUTOTOOLS001, S01_TheBuildJobRunsMakeThenMakeInstall) {
    auto f = ffi();
    f.emplace("configured", Value::List({Value::Generated("ffi#0", "build/")}));
    auto c = translate("autotools.build", f);
    ASSERT_EQ(c.steps.size(), 2u);
    EXPECT_EQ(joined(stepOf(c, "make")), "<host.make> -j<cpus>");
    EXPECT_EQ(joined(stepOf(c, "make install")), "<host.make> install DESTDIR=<out>/install");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libffi.a"}));
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Generated("ffi#0", "build/")}));
    EXPECT_EQ(c.hosts.size(), 1 + autotools::Utilities().size());
}

TEST(AUTOTOOLS001, S02_WithoutConfigureTheConfigureJobRunsAutoreconfFirst) {
    auto ctx = context();
    ctx.files_below = [](const std::string&) { return std::vector<std::string>{"third_party/ffi/Makefile.am", "third_party/ffi/configure.ac"}; };
    auto c = translate("autotools.configure", ffi(), ctx);
    ASSERT_EQ(c.steps.size(), 2u);
    EXPECT_EQ(c.steps[0].first, "autoreconf");
    // autoreconf and the Perl programs it runs, through wrappers that run
    // them with the configuration's perl (AUTOTOOLS-001 rule 14, PERL-001
    // rule 10).
    EXPECT_EQ(joined(stepOf(c, "autoreconf")), "<host.env> AUTOCONF=<tmp>/jolt-autotools-autoconf AUTOHEADER=<tmp>/jolt-autotools-autoheader "
                                               "AUTOM4TE=<tmp>/jolt-autotools-autom4te ACLOCAL=<tmp>/jolt-autotools-aclocal "
                                               "AUTOMAKE=<tmp>/jolt-autotools-automake M4=<host.m4> <tmp>/jolt-autotools-autoreconf -fi");
    bool wrapper = false;
    for (const auto& [name, lines] : c.files) {
        if (name != "jolt-autotools-autom4te") continue;
        wrapper = true;
        ASSERT_EQ(lines.size(), 2u);
        EXPECT_EQ(joined({lines[1]}), "exec <toolchain.perl> <host.autom4te> \"$@\"");
    }
    EXPECT_TRUE(wrapper);
    EXPECT_EQ(std::find(c.hosts.begin(), c.hosts.end(), "perl"), c.hosts.end());
    EXPECT_EQ(c.steps[1].first, "configure");
    for (const auto& p : autotools::AutoreconfPrograms()) EXPECT_NE(std::find(c.hosts.begin(), c.hosts.end(), p), c.hosts.end()) << p;
}

// A srcdir in a job's output: its configure is known once staged, so the
// job declares the autoreconf step and its programs, and runs the step
// only if the tree has no configure (AUTOTOOLS-001 rules 3 and 4).
TEST(AUTOTOOLS001, S03_ASrcdirInAJobsOutputIsTheConfigureJobsInput) {
    auto f = ffi();
    f["srcdir"] = Value::Generated("ffi/http.get#0", "src/");
    auto c = translate("autotools.configure", f);
    EXPECT_EQ(c.inputs, (std::vector<Value>{Value::Generated("ffi/http.get#0", "src/")}));
    ASSERT_EQ(c.steps.size(), 2u);
    EXPECT_EQ(c.steps[0].first, "autoreconf");
    f.emplace("configured", Value::List({Value::Generated("ffi#1", "build/")}));
    auto b = translate("autotools.build", f);
    EXPECT_EQ(b.inputs, (std::vector<Value>{Value::Generated("ffi#1", "build/"), Value::Generated("ffi/http.get#0", "src/")}));
}

TEST(AUTOTOOLS001, S04_CrossCompilingPassesTheToolchainsTargetAsHost) {
    auto ctx = context();
    ctx.config_name = "linux-arm64-gcc";
    ctx.target_arch = "arm64";
    std::string a = joined(stepOf(translate("autotools.configure", ffi(), ctx), "configure"));
    EXPECT_TRUE(a.starts_with("./configure --prefix=/ --host=<toolchain.target> --enable-static")) << a;
    EXPECT_EQ(a.find("--build"), std::string::npos) << a;
    EXPECT_EQ(a.find("--target"), std::string::npos) << a;
}

TEST(AUTOTOOLS001, S05_ArgsComeLast) {
    auto f = ffi();
    f.emplace("args", Value::List({Value::String("--disable-docs"), Value::String("--enable-shared")}));
    std::string a = joined(stepOf(translate("autotools.configure", f), "configure"));
    EXPECT_TRUE(a.ends_with("PKG_CONFIG=/jolt/pkgconfig/bin/pkg-config --disable-docs --enable-shared")) << a;
    EXPECT_LT(a.find("--disable-shared"), a.find("--disable-docs"));
}

TEST(AUTOTOOLS001, SharedAndTheTasksFlags) {
    auto f = ffi();
    f.emplace("shared", Value::Bool(true));
    f.emplace("cflags", Value::List({Value::String("-O2"), Value::String("-g")}));
    f.emplace("cxxflags", Value::List({Value::String("-O3")}));
    f.emplace("ldflags", Value::List({Value::String("-Wl,--as-needed")}));
    auto ctx = context();
    ctx.sysroot = true;
    std::string a = joined(stepOf(translate("autotools.configure", f, ctx), "configure"));
    EXPECT_NE(a.find(" --enable-shared --disable-static CC="), std::string::npos) << a;
    EXPECT_NE(a.find(" CFLAGS=--sysroot=<toolchain.sysroot> " + prefixMaps + " -O2 -g CXXFLAGS="), std::string::npos) << a;
    EXPECT_NE(a.find(" CXXFLAGS=--sysroot=<toolchain.sysroot> " + prefixMaps + " -O3 LDFLAGS="), std::string::npos) << a;
    EXPECT_NE(a.find(" LDFLAGS=--sysroot=<toolchain.sysroot> -Wl,--as-needed PKG_CONFIG="), std::string::npos) << a;
    // The shared libraries are also at the top of ${out} (CXX-003).
    f.emplace("configured", Value::List({Value::Generated("ffi#0", "build/")}));
    EXPECT_EQ(translate("autotools.build", f).outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libffi.so", "libffi.so"}));
}

TEST(AUTOTOOLS001, S06_WithPkgconfigTheBuildJobWritesTheListOfLibraries) {
    auto f = ffi();
    f["libs"] = Value::List(std::vector<Value>{});
    f.emplace("pkgconfig", Value::List({Value::String("libffi")}));
    f.emplace("configured", Value::List({Value::Generated("ffi#0", "build/")}));
    auto c = translate("autotools.build", f);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "jolt-pkgconfig.libs"}));
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "jolt-pkgconfig-modules");
}

// The dependencies both jobs read: -I of their headers' include
// directories, -L of their archives' directories, Jolt's pkg-config's
// search path from their install trees, and their files, staged
// (AUTOTOOLS-001 rules 5 and 12).
TEST(AUTOTOOLS001, S16_TheDependenciesHeadersAndArchives) {
    auto f = ffi();
    f.emplace("incpaths", Value::List({Value::Path("crc"), Value::Generated("zlib#2", "install/include/")}));
    f.emplace("headers", Value::List({Value::Path("crc/crc.h"), Value::Generated("gen#1", "gen.h")}));
    f.emplace("archives", Value::List({Value::Generated("crc#1", "libcrc.a")}));
    f.emplace("libdirs", Value::List({Value::Generated("crc#1", "")}));
    f.emplace("prefix_path", Value::List({Value::Generated("zlib#2", "install/")}));
    f.emplace("ldflags", Value::List({Value::String("-lm")}));
    auto c = translate("autotools.configure", f);
    std::string a = joined(stepOf(c, "configure"));
    EXPECT_NE(a.find(" CPPFLAGS=-I<crc> -I<install/include/> CFLAGS="), std::string::npos) << a;
    EXPECT_NE(a.find(" LDFLAGS=-L<> -lm PKG_CONFIG="), std::string::npos) << a;
    // The workspace's header is an input; the others are listed, after the
    // include directories of a job's output, which the build job names
    // nowhere else (rule 13).
    EXPECT_NE(std::find(c.inputs.begin(), c.inputs.end(), Value::Path("crc/crc.h")), c.inputs.end());
    ASSERT_EQ(c.files.size(), 2u);
    EXPECT_EQ(c.files[0].first, autotools::DepsFile);
    EXPECT_EQ(joined(c.files[0].second), "<install/include/> <gen.h> <libcrc.a>");
    EXPECT_EQ(c.files[1].first, "jolt-pkgconfig-path");
    f.emplace("configured", Value::List({Value::Generated("ffi#0", "build/")}));
    auto b = translate("autotools.build", f);
    ASSERT_EQ(b.files.size(), 2u);
    EXPECT_EQ(b.files[0], c.files[0]);
    EXPECT_EQ(b.files[1], c.files[1]);
}

TEST(AUTOTOOLS001, S11_ASrcdirWithoutConfigureOrConfigureAcIsAnEvaluationError) {
    auto ctx = context();
    ctx.files_below = [](const std::string&) { return std::vector<std::string>{"third_party/ffi/README"}; };
    auto r = autotools::Translate("autotools.configure", ffi(), ctx);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the directory \"third_party/ffi\" of the task \"ffi\" has neither configure nor configure.ac");
}

TEST(AUTOTOOLS001, S13_TheLibrariesAndProgramsAreDeclaredOutputs) {
    auto f = ffi();
    f["libs"] = Value::List({Value::String("ffi"), Value::String("ffi_extra")});
    f.emplace("programs", Value::List({Value::String("ffitool")}));
    f.emplace("configured", Value::List({Value::Generated("ffi#0", "build/")}));
    EXPECT_EQ(translate("autotools.build", f).outputs,
              (std::vector<std::string>{"install/", "install/include/", "install/lib/libffi.a", "install/lib/libffi_extra.a", "install/bin/ffitool"}));
}

TEST(AUTOTOOLS001, S15_MsvcOrNoToolchainIsAnEvaluationError) {
    auto r = autotools::Translate("autotools.configure", ffi(), context("msvc"));
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the task \"ffi\" can't use rule.autotools in the configuration \"windows-amd64-msvc\": its toolchain is msvc, "
                                        "which rule.autotools doesn't support; it needs gcc or clang");
    auto none = context("");
    none.config_name = "linux-amd64";
    r = autotools::Translate("autotools.configure", ffi(), none);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "the task \"ffi\" can't use rule.autotools in the configuration \"linux-amd64\": it names no C/C++ "
                                        "toolchain, and rule.autotools needs gcc or clang");
}

TEST(AUTOTOOLS001, S18_TheUtilitiesAreFallbackHostPrograms) {
    for (const char* name : {"sed", "grep", "awk", "expr", "install", "diff", "xargs"}) {
        auto h = autotools::FallbackHost(name);
        ASSERT_TRUE(h) << name;
        EXPECT_EQ(h->name, name);
        ASSERT_TRUE(h->evaluated_dirs);
        EXPECT_TRUE(h->evaluated_dirs->empty());
    }
    EXPECT_FALSE(autotools::FallbackHost("python3"));
    EXPECT_FALSE(autotools::FallbackHost("curl"));
    EXPECT_FALSE(autotools::FallbackHost("make"));  // a builtin host program
}

TEST(AUTOTOOLS001, LastLinesOfConfigLog) {
    EXPECT_EQ(autotools::LastLines("a\nb\nc\n", 2), "b\nc\n");
    EXPECT_EQ(autotools::LastLines("a\nb\nc", 2), "b\nc");
    EXPECT_EQ(autotools::LastLines("a\nb\n", 5), "a\nb\n");
    EXPECT_EQ(autotools::LastLines("", 5), "");
    std::string many;
    for (int k = 0; k < 150; ++k) many += "line " + std::to_string(k) + "\n";
    std::string tail = autotools::LastLines(many, 100);
    EXPECT_TRUE(tail.starts_with("line 50\n")) << tail.substr(0, 20);
    EXPECT_TRUE(tail.ends_with("line 149\n"));
}

// The work directory: a copy of srcdir, then every file and directory with
// the same modification time and writable by its owner, links kept
// (AUTOTOOLS-001 rules 4 and 7).
// The list of the files the build job adds to the shared artifact when it
// finishes pairs each with the library it goes beside (AUTOTOOLS-001 rule
// 9, S20).
TEST(AUTOTOOLS001, S20_TheAddedFilesGoWithTheirLibrary) {
    const std::string text = autotools::EncodeAdded({{"libffi.so", "libffi.so.8"}, {"libz.so", "libz.so.1"}});
    EXPECT_EQ(text, "libffi.so\tlibffi.so.8\nlibz.so\tlibz.so.1\n");
    EXPECT_EQ(autotools::AddedWith(text, "libffi.so"), (std::vector<std::string>{"libffi.so.8"}));
    EXPECT_EQ(autotools::AddedWith(text, "libz.so"), (std::vector<std::string>{"libz.so.1"}));
    EXPECT_TRUE(autotools::AddedWith(text, "libffi.so.8").empty());
    EXPECT_TRUE(autotools::AddedWith(text, "install/lib/libffi.so").empty());
    EXPECT_TRUE(autotools::AddedWith("", "libffi.so").empty());
    // A last line without a newline counts.
    EXPECT_EQ(autotools::AddedWith("libffi.so\tlibffi.so.8", "libffi.so"), (std::vector<std::string>{"libffi.so.8"}));
}

TEST(AUTOTOOLS001, TheCopyOfSrcdirHasOneModificationTime) {
    std::string home(gopp::os::Getenv("HOME").view());
    std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "autotools-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    WriteFile(Join(base, "src", "configure"), "#!/bin/sh\n", 0555);
    WriteFile(Join(base, "src", "sub", "Makefile.in"), "all:\n", 0444);
    Symlink("sub/Makefile.in", Join(base, "src", "link"));
    ASSERT_FALSE(autotools::CopyTree(Join(base, "src"), Join(base, "tree")));
    ASSERT_FALSE(autotools::CopyFiles(Join(base, "src"), {"configure", "sub/Makefile.in"}, Join(base, "files")));
    for (const char* dir : {"tree", "files"}) {
        const std::string d = Join(base, dir);
        ASSERT_FALSE(autotools::Settle(d));
        EXPECT_EQ(ReadFile(Join(d, "sub", "Makefile.in")), "all:\n");
        for (const char* f : {"configure", "sub/Makefile.in", "sub"}) {
            auto [fi, err] = gopp::os::Stat(Join(d, f));
            ASSERT_FALSE(err) << f;
            EXPECT_EQ(fi->ModTime().Unix(), autotools::FixedTime()) << dir << "/" << f;
            EXPECT_TRUE(static_cast<std::uint32_t>(fi->Mode() & gopp::os::FileMode(0200))) << f;
        }
        auto [cfg, cerr] = gopp::os::Stat(Join(d, "configure"));
        ASSERT_FALSE(cerr);
        // IDENT-001: no file is executable on Windows, where a file has 0666.
        EXPECT_EQ(static_cast<std::uint32_t>(cfg->Mode().Perm()), jolt::testing::FilesCanBeExecutable ? 0755u : 0666u);
    }
    auto [link, lerr] = jolt::paths::Readlink(Join(base, "tree", "link"));
    ASSERT_FALSE(lerr);
    EXPECT_EQ(link.str(), "sub/Makefile.in");
    RemoveAll(base);
}

// Unit tests of the primitive cmake (CMAKE-001): the command, inputs and
// outputs it makes from its fields.
#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "pkgconfig/pkgconfig.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::vector<std::string> files = {"lib/src/CMakeLists.txt", "lib/src/a.c"}) {
    cxx::Context c;
    c.toolchain = "gcc";
    c.target_os = "linux";
    c.task_name = "lib";
    c.config_name = "linux-amd64-gcc";
    c.files_below = [files](const std::string&) { return files; };
    return c;
}

std::vector<Value> strings(std::vector<std::string> v) {
    std::vector<Value> out;
    for (auto& s : v) out.push_back(Value::String(std::move(s)));
    return out;
}

cxx::FieldValues fields(std::vector<std::string> libs = {}, std::vector<std::string> programs = {}) {
    cxx::FieldValues f;
    f.emplace("srcdir", Value::Path("lib/src"));
    f.emplace("libs", Value::List(strings(std::move(libs))));
    f.emplace("programs", Value::List(strings(std::move(programs))));
    return f;
}

std::string text(const Value& a) {
    std::string s;
    for (const auto& seg : a.segments) s += seg.kind == dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
    return s;
}

cxx::Command translate(const cxx::FieldValues& f, const cxx::Context& c = context()) {
    auto r = cmake::Translate(f, c);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

// The arguments of each step.
std::vector<std::pair<std::string, std::string>> steps(const cxx::Command& c) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t at = 0;
    for (const auto& [name, count] : c.steps) {
        std::string s;
        for (std::size_t k = at; k < at + count; ++k) s += (s.empty() ? "" : " ") + text(c.run[k]);
        out.emplace_back(name, s);
        at += count;
    }
    EXPECT_EQ(at, c.run.size());
    return out;
}

}  // namespace

TEST(CMAKE001, TheCommandIsConfigureBuildAndInstall) {
    auto c = translate(fields({"z"}));
    auto s = steps(c);
    ASSERT_EQ(s.size(), 4u);
    EXPECT_EQ(s[0].first, "configure");
    EXPECT_TRUE(s[0].second.starts_with("<host.cmake> -S <lib/src> -B <tmp>/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/install"))
        << s[0].second;
    EXPECT_EQ(s[1], (std::pair<std::string, std::string>{"build", "<host.cmake> --build <tmp>/build --parallel <cpus>"}));
    EXPECT_EQ(s[2], (std::pair<std::string, std::string>{"install", "<host.cmake> -E env DESTDIR=<out> <host.cmake> --install <tmp>/build"}));
    EXPECT_EQ(s[3], (std::pair<std::string, std::string>{"install", "<host.cmake> -E make_directory <out>/install/include"}));
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"cmake", "ninja"}));
    EXPECT_EQ(c.system_programs, (std::vector<std::string>{"/bin/sh"}));
}

TEST(CMAKE001, TheInputsAreTheFilesBelowSrcdir) {
    auto c = translate(fields());
    ASSERT_EQ(c.inputs.size(), 2u);
    EXPECT_EQ(c.inputs[0], Value::Path("lib/src/CMakeLists.txt"));
    EXPECT_EQ(c.inputs[1], Value::Path("lib/src/a.c"));
}

TEST(CMAKE001, TheOutputsAreTheInstallTreeAndTheDeclaredFiles) {
    EXPECT_EQ(translate(fields({"z", "png"}, {"tool"})).outputs,
              (std::vector<std::string>{"install/", "install/include/", "install/lib/libz.a", "install/lib/libpng.a", "install/bin/tool"}));
    auto f = fields({"z"});
    f["shared"] = Value::Bool(true);
    auto c = translate(f);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", "install/lib/libz.so", "libz.so"}));
    EXPECT_EQ(steps(c).back(), (std::pair<std::string, std::string>{"install", "<host.cmake> -E copy <out>/install/lib/libz.so <out>/libz.so"}));
}

// For Windows a program is named without its .exe, or with it (CMAKE-001).
TEST(CMAKE001, AProgramForWindowsIsAnExe) {
    auto win = context();
    win.target_os = "windows";
    EXPECT_EQ(translate(fields({}, {"tool", "other.exe"}), win).outputs,
              (std::vector<std::string>{"install/", "install/include/", "install/bin/tool.exe", "install/bin/other.exe"}));
}

// Without sw_vers CMake takes macOS for one without rpaths, so that a file
// that gives it the flag for them is passed, for macOS only.
TEST(CMAKE001, OnMacOSCMakeIsToldOfRpaths) {
    auto mac = context();
    mac.target_os = "macos";
    auto f = fields();
    f["options"] = Value::List(strings({"X=1"}));
    auto c = translate(f, mac);
    const std::string run = steps(c)[0].second;
    EXPECT_TRUE(run.ends_with("-DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON -DCMAKE_USER_MAKE_RULES_OVERRIDE=<tmp>/jolt-platform.cmake -DX=1")) << run;
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "jolt-platform.cmake");
    EXPECT_EQ(c.files[0].second[0].Plain(), "set(CMAKE_SHARED_LIBRARY_RUNTIME_C_FLAG \"-Wl,-rpath,\")");
    auto other = translate(f);
    EXPECT_TRUE(steps(other)[0].second.ends_with("-DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON -DX=1"));
    EXPECT_TRUE(other.files.empty());
}

TEST(CMAKE001, TargetsOptionsAndThePrefixPath) {
    auto f = fields();
    f["targets"] = Value::List(strings({"a", "b"}));
    f["options"] = Value::List(strings({"X=1", "CMAKE_BUILD_TYPE=Debug"}));
    f["prefix_path"] = Value::List({Value::Generated("dep#0", "install/"), Value::Generated("other#0", "install/")});
    f["generator"] = Value::String("Unix Makefiles");
    auto c = translate(f);
    auto s = steps(c);
    EXPECT_TRUE(s[0].second.ends_with("-DCMAKE_PLATFORM_NO_VERSIONED_SONAME=ON -DX=1 -DCMAKE_BUILD_TYPE=Debug")) << s[0].second;
    EXPECT_NE(s[0].second.find("-DCMAKE_PREFIX_PATH=<install/>;<install/>"), std::string::npos) << s[0].second;
    EXPECT_NE(s[0].second.find("-G Unix Makefiles -D"), std::string::npos) << s[0].second;
    EXPECT_NE(s[0].second.find("-DCMAKE_MAKE_PROGRAM=<host.make>"), std::string::npos) << s[0].second;
    EXPECT_TRUE(s[1].second.ends_with("--parallel <cpus> --target a b")) << s[1].second;
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"cmake", "make"}));
}

// The cmake job's own host programs; those the task grants with use
// host.<name> in its use block are added by the evaluator (DSL-015,
// CMAKE-001 S21).
TEST(CMAKE001, TheCmakeJobsOwnHostProgramsAreCmakeAndTheGenerators) {
    EXPECT_EQ(translate(fields()).hosts, (std::vector<std::string>{"cmake", "ninja"}));
}

TEST(CMAKE001, ThePrefixMapsAndDeterministicArchives) {
    auto s = steps(translate(fields()));
    EXPECT_NE(s[0].second.find("-DCMAKE_C_FLAGS=-ffile-prefix-map=<ws>=/jolt/ws -ffile-prefix-map=<out>=/jolt/out"), std::string::npos) << s[0].second;
    EXPECT_NE(s[0].second.find("-DCMAKE_CXX_ARCHIVE_CREATE=<CMAKE_AR> qcD <TARGET>"), std::string::npos) << s[0].second;
    EXPECT_EQ(s[0].second.find("CMAKE_SYSROOT"), std::string::npos);
    auto c = context();
    c.sysroot = true;
    EXPECT_NE(steps(translate(fields(), c))[0].second.find("-DCMAKE_SYSROOT=<toolchain.sysroot>"), std::string::npos);
}

TEST(CMAKE001, Errors) {
    auto error = [](const cxx::FieldValues& f, const cxx::Context& c) {
        auto r = cmake::Translate(f, c);
        return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string("no error");
    };
    auto msvc = context();
    msvc.toolchain = "msvc";
    EXPECT_EQ(error(fields(), msvc),
              "the task \"lib\" can't use rule.cmake in the configuration \"linux-amd64-gcc\": its toolchain is msvc, which rule.cmake doesn't support");
    EXPECT_EQ(error(fields(), context({"lib/src/a.c"})), "the directory \"lib/src\" of the task \"lib\" has no CMakeLists.txt");
    EXPECT_NE(error(fields({"a/b"}), context()).find("isn't a library name"), std::string::npos);
    EXPECT_NE(error(fields({}, {".."}), context()).find("isn't the name of a program"), std::string::npos);
    // A file of a dependency's artifact isn't a source directory.
    auto generated = fields();
    generated["srcdir"] = Value::Generated("unpack#0", "src.tar");
    EXPECT_NE(error(generated, context()).find("names a file, not a directory"), std::string::npos);
}

TEST(CMAKE001, S16_ASrcdirInADependencysArtifactIsTheJobsInput) {
    auto f = fields();
    f["srcdir"] = Value::Generated("protobuf_src@linux-amd64-gcc/http.get#0", "tree/");
    auto r = cmake::Translate(f, context());
    ASSERT_TRUE(std::holds_alternative<cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<cxx::Command>(r);
    ASSERT_EQ(c.inputs.size(), 1u);
    EXPECT_EQ(c.inputs[0], f["srcdir"]);
    // Configured with the staged directory as its source.
    EXPECT_NE(steps(c)[0].second.find("-S <tree/>"), std::string::npos) << steps(c)[0].second;
}

// With pkgconfig, the job writes the list of the task's libraries after the
// install step, and its modules count in its fingerprint (CMAKE-001
// S23-S25).
TEST(CMAKE001, WithPkgconfigTheJobWritesItsListOfLibraries) {
    auto f = fields({}, {"tool"});
    f["pkgconfig"] = Value::List(strings({"absl_log", "absl_strings"}));
    auto c = translate(f);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"install/", "install/include/", pkgconfig::LibsFile, "install/bin/tool"}));
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, pkgconfig::ModulesFile);
    EXPECT_EQ(c.files[0].second, strings({"absl_log", "absl_strings"}));
    // An install job also lists where Jolt's pkg-config searches.
    auto files = cmake::LibrariesFiles(f, {Value::Generated("dep#0", "install/")}, true);
    ASSERT_EQ(files.size(), 2u);
    EXPECT_EQ(files[0].first, pkgconfig::PathFile);
    EXPECT_EQ(files[1].first, pkgconfig::ModulesFile);
    EXPECT_TRUE(cmake::LibrariesFiles(fields(), {Value::Generated("dep#0", "install/")}, true).empty());
}

TEST(CMAKE001, PkgconfigWithLibsOrSharedIsAnError) {
    auto f = fields({"z"});
    f["pkgconfig"] = Value::List(strings({"zlib"}));
    auto both = cmake::native::Check("cmake", f, "lib", [](const std::string& n) { return "cmake." + n; });
    ASSERT_TRUE(both);
    EXPECT_EQ(both->field, "pkgconfig");
    EXPECT_EQ(both->message, "the task \"lib\" sets both cmake.libs and cmake.pkgconfig: its libraries come from its pkg-config modules or from libs, not both");
    f["libs"] = Value::List(std::vector<Value>{});
    EXPECT_FALSE(cmake::native::Check("cmake.install", f, "lib"));
    f["shared"] = Value::Bool(true);
    // CMAKE-001 rule 22, MESON-001 rule 20: naming the task and both params.
    for (const char* kind : {"cmake", "cmake.install", "meson", "meson.install"}) {
        const std::string family = std::string(kind).substr(0, std::string(kind).find('.'));
        auto shared = cmake::native::Check(kind, f, "lib", [&](const std::string& n) { return family + "." + n; });
        ASSERT_TRUE(shared) << kind;
        EXPECT_EQ(shared->field, "pkgconfig");
        EXPECT_EQ(shared->message, std::format("the task \"lib\" sets {0}.pkgconfig with {0}.shared = true: a task's shared libraries can't be "
                                               "taken from its pkg-config modules; set libs instead",
                                               family));
    }
    EXPECT_FALSE(cmake::native::Check("cmake.configure", f, "lib"));
    auto r = cmake::Translate(f, context());
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
}

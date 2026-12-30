// End-to-end tests of Jolt's own pkg-config (PKGCONFIG-001) with real Meson
// and CMake projects that find a library another rule.cmake task built, and
// of system libraries described by a pkg-config module (PKGCONFIG-002),
// with .pc files the tests write. None of them needs the machine's
// pkg-config.
#include "cmake/native.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <functional>
#include <map>
#include <sstream>


using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

const std::string pix = "pix@linux-amd64-gcc";
const std::string zlibInstall = "/jolt/deps/linux-amd64-gcc/zlib/cmake/install";

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// Sets an environment variable for its lifetime.
struct ScopedEnv {
    std::string name;
    std::optional<std::string> saved;
    ScopedEnv(std::string n, const std::string& value) : name(std::move(n)) {
        if (auto [v, ok] = gopp::os::LookupEnv(name); ok) saved = std::string(v.view());
        gopp::os::Setenv(name, value);
    }
    ~ScopedEnv() {
        if (saved) gopp::os::Setenv(name, *saved);
        else gopp::os::Unsetenv(name);
    }
};

class PkgConfigBase : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    int verbosity = 0;

    void prepare(const std::string& prefix) {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", prefix + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        useWorkspace(Join(base, "home/a/ws"), Join(base, "cache"));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void useWorkspace(const std::string& w, const std::string& c) {
        ws = w;
        cache = c;
        MkdirAll(ws);
    }
    void write(const std::string& rel, const std::string& text) { writeIn(ws, rel, text); }
    static void writeIn(const std::string& root, const std::string& rel, const std::string& text) {
        WriteFile(Join(root, rel), rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text);
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static bool ran(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name) return true;
        }
        return false;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
};

// PKGCONFIG-001: zlib, a rule.cmake task that installs lib/pkgconfig/zlib.pc
// with prefix=/install, and pix, a rule.meson task that requires it.
class PkgConfigTest : public PkgConfigBase {
protected:
    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"meson", "ninja", "cmake"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
        prepare("pkgconfig-");
        project(ws);
    }

    static void zlibIn(const std::string& root, const std::string& version = "1.2.13", const std::string& name = "zlib") {
        writeIn(root, "third_party/" + name + "/jolt.build",
                "task " + name + " {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"z\"]\n}\n");
        writeIn(root, "third_party/" + name + "/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(zlib C)
add_library(z zlib.c)
install(TARGETS z ARCHIVE DESTINATION lib)
install(FILES zlib.h DESTINATION include)
configure_file(zlib.pc.in zlib.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/zlib.pc DESTINATION lib/pkgconfig)
)");
        writeIn(root, "third_party/" + name + "/src/zlib.pc.in",
                "prefix=@CMAKE_INSTALL_PREFIX@\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: zlib\nDescription: zlib for tests\n"
                "Version: " + version + "\nLibs: -L${libdir} -lz\nCflags: -I${includedir}\n");
        writeIn(root, "third_party/" + name + "/src/zlib.h", "#define ZLIB_VERSION \"" + version + "\"\nint zlib_answer(void);\n");
        writeIn(root, "third_party/" + name + "/src/zlib.c", "#include \"zlib.h\"\nint zlib_answer(void) { return 42; }\n");
    }
    // Meson's rule for static libraries runs rm -f before ar, a host
    // program the task grants (MESON-002, DSL-015).
    static std::string pixBuild(const std::string& extra = "", const std::string& requires_ = "[zlib]") {
        return OnThisOs("task pix {\n  requires = " + requires_ + "\n  use rule.meson {\n    use host.rm\n    srcdir = \"src\"\n    libs   = [\"pix\"]\n" +
               extra + "  }\n}\n");
    }
    static std::string pixMeson(const std::string& deps = "zdep = dependency('zlib')", const std::string& extra = "") {
        return "project('pix', 'c')\n" + deps + "\nlibrary('pix', 'pix.c', dependencies : zdep, install : true)\ninstall_headers('pix.h')\n" + extra;
    }
    static void project(const std::string& root) {
        writeIn(root, "jolt.workspace", OnThisOs(workspaceText));
        writeIn(root, "build/rules/hosts.rules", OnThisOs("host rm\n"));
        zlibIn(root);
        writeIn(root, "third_party/pix/jolt.build", pixBuild());
        writeIn(root, "third_party/pix/src/meson.build", pixMeson());
        writeIn(root, "third_party/pix/src/pix.h", "#pragma once\nint pix_answer(void);\n");
        writeIn(root, "third_party/pix/src/pix.c", "#include <zlib.h>\n#include \"pix.h\"\nint pix_answer(void) { return zlib_answer(); }\n");
    }
    // The meson.edge job of pix that builds output, below build/.
    static const jolt::dsl::DeclaredJob* edgeJob(const SessionResult& r, const std::string& output, const std::string& inst = pix) {
        const InstanceInfo* i = instance(r, inst);
        if (!i) return nullptr;
        for (const auto& j : i->jobs) {
            if (jolt::cmake::native::IsEdge(j.kind) && j.outputs.front() == "build/" + output) return &j;
        }
        return nullptr;
    }
    static std::string command(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& seg : j.run.at(2).segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        return s;
    }
    static std::map<std::string, std::string> edgeFingerprints(const SessionResult& r) {
        std::map<std::string, std::string> out;
        const InstanceInfo* i = instance(r, pix);
        if (!i) return out;
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            if (i->jobs[k].kind == "meson.edge") out[i->jobs[k].outputs.front()] = i->fingerprints[k];
        }
        return out;
    }
    // The id of zlib's job that installs its tree.
    static std::string zlibInstallJob(const SessionResult& r) {
        const InstanceInfo* z = instance(r, "zlib@linux-amd64-gcc");
        if (!z) return {};
        for (const auto& j : z->jobs) {
            if (j.kind == "cmake.install" || j.kind == "cmake") return j.id;
        }
        return {};
    }
};

}  // namespace

TEST_F(PkgConfigTest, PKGCONFIG001_S01_AMesonProjectFindsADependencysModuleRelocatedToTheStagedDependency) {
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("Run-time dependency zlib found: YES 1.2.13"), std::string::npos) << printed;
    const auto* c = edgeJob(r, "libpix.a.p/pix.c.o");
    ASSERT_TRUE(c) << printed;
    EXPECT_NE(command(*c).find("-I" + zlibInstall + "/include"), std::string::npos) << command(*c);
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
}

TEST_F(PkgConfigTest, PKGCONFIG001_S01_AnOpaqueMesonJobFindsItToo) {
    write("third_party/pix/jolt.build", pixBuild("    opaque = true\n"));
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("Run-time dependency zlib found: YES 1.2.13"), std::string::npos) << printed;
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
}

// The CMake project app records what pkg_check_modules found in
// install/share/found.txt, and links zlib.
static const char* appCMake = R"(cmake_minimum_required(VERSION 3.20)
project(app C)
find_package(PkgConfig REQUIRED)
pkg_check_modules(ZLIB REQUIRED zlib)
file(WRITE ${CMAKE_BINARY_DIR}/found.txt "${ZLIB_FOUND}|${ZLIB_INCLUDE_DIRS}|${ZLIB_VERSION}\n")
install(FILES ${CMAKE_BINARY_DIR}/found.txt DESTINATION share)
add_executable(app main.c)
target_include_directories(app PRIVATE ${ZLIB_INCLUDE_DIRS})
target_link_libraries(app PRIVATE ${ZLIB_LINK_LIBRARIES})
install(TARGETS app DESTINATION bin)
)";

TEST_F(PkgConfigTest, PKGCONFIG001_S02_ACMakeProjectFindsADependencysModuleWithPkgCheckModules) {
    write("app/jolt.build", "task app {\n  requires = [zlib]\n  use rule.cmake {\n    srcdir   = \".\"\n    programs = [\"app\"]\n  }\n}\n");
    write("app/CMakeLists.txt", appCMake);
    write("app/main.c", "#include <stdio.h>\n#include <zlib.h>\nint main(void) { printf(\"%d\\n\", zlib_answer()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("app/cmake/install/share/found.txt")), "1|" + zlibInstall + "/include|1.2.13\n");
    EXPECT_EQ(UnixLines(jolt::ident::Output({out("app/bin/install/bin/app")}).value_or("")), "42\n");
}

TEST_F(PkgConfigTest, PKGCONFIG001_S02_AnOpaqueCMakeJobFindsItAtItsStagedDependency) {
    write("app/jolt.build", "task app {\n  requires = [zlib]\n  use rule.cmake {\n    srcdir   = \".\"\n    opaque   = true\n    programs = [\"app\"]\n  }\n}\n");
    write("app/CMakeLists.txt", appCMake);
    write("app/main.c", "#include <stdio.h>\n#include <zlib.h>\nint main(void) { printf(\"%d\\n\", zlib_answer()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string found = readFile(out("app/cmake/install/share/found.txt"));
    EXPECT_TRUE(found.starts_with("1|/")) << found;
    EXPECT_NE(found.find("/deps/linux-amd64-gcc/zlib/cmake/install/include|1.2.13\n"), std::string::npos) << found;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S03_TheMachinesModulesArentFound) {
    // A png module of the machine, where pkg-config would look for it.
    writeIn(base, "machine/lib/pkgconfig/png.pc", "prefix=/usr\nVersion: 1.6.43\nCflags: -I${prefix}/include/libpng16\nLibs: -lpng16\n");
    ScopedEnv path("PKG_CONFIG_PATH", Join(base, "machine/lib/pkgconfig"));
    // What pkg-config says about it, in the configure job's output.
    write("third_party/pix/src/meson.build",
          pixMeson("message(run_command(find_program('pkg-config'), '--print-errors', '--exists', 'png', check : false).stderr())\n"
                   "zdep = [dependency('zlib'), dependency('png')]"));
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(pix + " meson.configure build/"), std::string::npos) << e;
    EXPECT_NE(printed.find("Package png was not found in the pkg-config search path"), std::string::npos) << printed;
    EXPECT_NE(printed.find("Dependency \"png\" not found"), std::string::npos) << printed;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S04_TheMachinesPkgConfigIsntNeeded) {
    // PATH with every directory that holds pkg-config or pkgconf replaced by
    // one with the same programs but those.
    std::string path, original(gopp::os::Getenv("PATH").view());
    std::size_t n = 0;
    for (std::size_t k = 0; k <= original.size();) {
        std::size_t colon = original.find(':', k);
        if (colon == std::string::npos) colon = original.size();
        std::string dir = original.substr(k, colon - k);
        k = colon + 1;
        if (dir.empty()) continue;
        bool has = Exists(Join(dir, "pkg-config")) || Exists(Join(dir, "pkgconf"));
        if (has) {
            std::string copy = Join(base, "path-" + std::to_string(n++));
            MkdirAll(copy);
            for (const auto& name : ReadDirNames(dir)) {
                if (name.starts_with("pkg-config") || name.starts_with("pkgconf") || name.ends_with("-pkg-config")) continue;
                Symlink(Join(dir, name), Join(copy, name));
            }
            dir = copy;
        }
        path += (path.empty() ? "" : ":") + dir;
    }
    ScopedEnv env("PATH", path);
    ASSERT_FALSE(jolt::testing::OnPath("pkg-config"));
    ASSERT_FALSE(jolt::testing::OnPath("pkgconf"));
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("Run-time dependency zlib found: YES 1.2.13"), std::string::npos) << printed;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S05_ARequiredModuleIsResolvedThroughTheSamePath) {
    write("third_party/png/jolt.build", "task png {\n  requires = [zlib]\n  use rule.cmake {\n    srcdir = \"src\"\n    libs   = [\"png16\"]\n  }\n}\n");
    write("third_party/png/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(png C)
add_library(png16 png.c)
install(TARGETS png16 ARCHIVE DESTINATION lib)
install(FILES png.h DESTINATION include/libpng16)
install(FILES libpng.pc DESTINATION lib/pkgconfig)
)");
    write("third_party/png/src/libpng.pc", "prefix=/install\nlibdir=${prefix}/lib\nincludedir=${prefix}/include/libpng16\n\nName: libpng\n"
                                           "Description: png for tests\nVersion: 1.6.43\nRequires: zlib\nLibs: -L${libdir} -lpng16\nCflags: -I${includedir}\n");
    write("third_party/png/src/png.h", "int png_answer(void);\n");
    write("third_party/png/src/png.c", "#include \"png.h\"\nint png_answer(void) { return 1; }\n");
    write("third_party/pix/jolt.build", pixBuild("", "[png, zlib]"));
    write("third_party/pix/src/meson.build", pixMeson("zdep = dependency('libpng')"));
    write("third_party/pix/src/pix.c", "#include <zlib.h>\n#include <png.h>\n#include \"pix.h\"\nint pix_answer(void) { return zlib_answer() + png_answer(); }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* c = edgeJob(r, "libpix.a.p/pix.c.o");
    ASSERT_TRUE(c) << printed;
    std::string cmd = command(*c);
    EXPECT_NE(cmd.find("-I/jolt/deps/linux-amd64-gcc/png/cmake/install/include/libpng16"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("-I" + zlibInstall + "/include"), std::string::npos) << cmd;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S06_AVersionConstraintTheDependencyDoesntMeetIsntFound) {
    // Only through pkg-config: for zlib, Meson would otherwise also try the
    // compiler's own search path, where a Nix shell has its zlib.
    write("third_party/pix/src/meson.build", pixMeson("zdep = dependency('zlib', version : '>= 1.3', method : 'pkg-config')"));
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find(pix + " meson.configure build/"), std::string::npos) << errors(r);
    EXPECT_NE(printed.find("Found 1.2.13 but need: '>= 1.3'"), std::string::npos) << printed;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S07_AnUnsupportedOptionIsNamedInTheError) {
    write("third_party/pix/src/meson.build",
          pixMeson("zdep = dependency('zlib')", "custom_target('list', output : 'list.txt', build_by_default : true,\n"
                                                "              command : [find_program('sh'), '-c', '\"$0\" --list-all > \"$1\"', find_program('pkg-config'), '@OUTPUT@'])\n"));
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find(pix + " meson.edge list.txt"), std::string::npos) << errors(r) << printed;
    EXPECT_NE(printed.find("the option --list-all isn't supported"), std::string::npos) << printed;
}

TEST_F(PkgConfigTest, PKGCONFIG001_S08_ImportedJobsReadTheDependencysFilesByItsArtifact) {
    auto first = run({"pix"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(ran(first, pix + " meson.import meson.edges")) << printed;
    // The compile of pix.c, which includes zlib.h, waits for the job of
    // zlib that installs it.
    const auto* c = edgeJob(first, "libpix.a.p/pix.c.o");
    ASSERT_TRUE(c);
    std::string installJob = zlibInstallJob(first);
    ASSERT_FALSE(installJob.empty());
    bool readsZlib = false;
    for (const auto& in : c->inputs) {
        if (in.producer == installJob && in.text.starts_with("install/")) readsZlib = true;
    }
    EXPECT_TRUE(readsZlib) << command(*c);
    auto firstFps = edgeFingerprints(first);
    ASSERT_FALSE(firstFps.empty());

    // The same files in /srv/b/ws, with another cache and home.
    useWorkspace(Join(base, "srv/b/ws"), Join(base, "other-cache"));
    project(ws);
    ScopedEnv otherHome("HOME", Join(base, "other-home"));
    auto second = run({"pix"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_EQ(edgeFingerprints(second), firstFps);
}

// ---- system libraries described by a pkg-config module (PKGCONFIG-002)

namespace {

// A GLib of the machine, in the test's directory: glib-2.0.pc, whose
// cflags name its two include directories and whose libs link
// libglib-2.0.a, an empty archive.
class PkgConfigSyslibTest : public PkgConfigBase {
protected:
    std::string machine;
    std::optional<ScopedEnv> pkgConfigPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "g++ isn't on PATH";
        prepare("pkgconfig-syslib-");
        machine = Join(base, "machine");
        writeIn(machine, "lib/pkgconfig/glib-2.0.pc",
                "prefix=" + machine + "\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: GLib\nDescription: GLib for tests\n"
                "Version: 2.84.0\nLibs: -L${libdir} -lglib-2.0\nCflags: -I${includedir}/glib-2.0 -I${libdir}/glib-2.0/include\n");
        writeIn(machine, "include/glib-2.0/glib.h", "#pragma once\n#include <glibconfig.h>\nstatic inline int g_answer(void) { return GLIB_ANSWER; }\n");
        writeIn(machine, "lib/glib-2.0/include/glibconfig.h", "#define GLIB_ANSWER 42\n");
        writeIn(machine, "lib/libglib-2.0.a", "!<arch>\n");
        pkgConfigPath.emplace("PKG_CONFIG_PATH", Join(machine, "lib/pkgconfig"));
        write("jolt.workspace", OnThisOs(workspaceText));
        write("build/rules/system.rules", "syslib glib {\n  pkgconfig = \"glib-2.0\"\n}\n");
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.glib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\n#include <glib.h>\nint main() { std::printf(\"%d\\n\", g_answer()); return 0; }\n");
    }
    void TearDown() override {
        pkgConfigPath.reset();
        PkgConfigBase::TearDown();
    }
    // The command of a job, as the debug level shows it (ENGINE-006).
    std::string commandOf(const std::string& job) const {
        std::size_t at = printed.find("run " + job + "\ncommand: ");
        if (at == std::string::npos) return {};
        at = printed.find("command: ", at);
        return printed.substr(at, printed.find('\n', at) - at);
    }
};

const std::string app = "app@linux-amd64-gcc";

}  // namespace

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S01_ACxxTaskCompilesAndLinksWithTheModulesFlags) {
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string compile = commandOf(app + " cxx.compile main.o");
    if (compile.empty()) compile = commandOf(app + " cxx.compile main.cpp.o");
    EXPECT_NE(compile.find(" -I" + Join(machine, "include/glib-2.0")), std::string::npos) << printed;
    EXPECT_NE(compile.find(" -I" + Join(machine, "lib/glib-2.0/include")), std::string::npos) << compile;
    std::string link = commandOf(app + " cxx.link app");
    EXPECT_NE(link.find(" -lglib-2.0"), std::string::npos) << link;
    EXPECT_NE(link.find(" -L" + Join(machine, "lib")), std::string::npos) << link;
    EXPECT_EQ(UnixLines(jolt::ident::Output({out("app/bin/app")}).value_or("")), "42\n");
}

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S02_AnUpdatedHeaderInTheModulesIncludeDirectoryRecompiles) {
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(printed.find("cxx.compile"), std::string::npos) << printed;
    writeIn(machine, "lib/glib-2.0/include/glibconfig.h", "#define GLIB_ANSWER 4242\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded " + app + " cxx.compile"), std::string::npos) << printed;
    EXPECT_EQ(UnixLines(jolt::ident::Output({out("app/bin/app")}).value_or("")), "4242\n");
}

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S03_AMesonProjectFindsTheModuleThroughJoltsPkgConfig) {
    for (const char* p : {"meson", "ninja"}) {
        if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
    write("build/rules/hosts.rules", OnThisOs("host rm\n"));
    // In one opaque job: see the open question on per-edge builds.
    write("pix/jolt.build", OnThisOs("task pix {\n  requires = [syslib.glib]\n  use rule.meson {\n    use host.rm\n    srcdir = \".\"\n    opaque = true\n    libs   = [\"pix\"]\n  }\n}\n"));
    write("pix/meson.build", "project('pix', 'c')\ng = dependency('glib-2.0')\nmessage('cflags: ' + ' '.join(g.get_variable(pkgconfig : 'includedir')))\n"
                             "library('pix', 'pix.c', dependencies : g, install : true)\n");
    write("pix/pix.c", "#include <glib.h>\nint pix_answer(void) { return g_answer(); }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("Run-time dependency glib-2.0 found: YES 2.84.0"), std::string::npos) << printed;
    EXPECT_NE(printed.find("cflags: " + Join(machine, "include")), std::string::npos) << printed;
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
}

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S04_AModuleThatIsntInstalledFailsTheJob) {
    Remove(Join(machine, "lib/pkgconfig/glib-2.0.pc"));
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(app + " cxx.compile"), std::string::npos) << e;
    EXPECT_NE(e.find("the system library \"glib\" needs the pkg-config module \"glib-2.0\", which isn't installed on "), std::string::npos) << e;
    auto [host, herr] = gopp::os::Hostname();
    EXPECT_NE(e.find(host.view()), std::string::npos) << e;
}

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S05_ASyslibWithBothLibsAndPkgconfigIsAnEvaluationError) {
    write("build/rules/system.rules", "syslib glib {\n  pkgconfig = \"glib-2.0\"\n  libs      = [\"glib-2.0\"]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("build/rules/system.rules:1:1"), std::string::npos) << e;
    EXPECT_NE(e.find("the system library \"glib\" sets both libs and pkgconfig"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_ItsCflagsPassThroughASharedLibraryAndItsLibsDont) {
    // As headers and archive artifacts are passed (DSL-009, CXX-002).
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  requires    = [syslib.glib]\n  cxx.shared  = true\n  cxx.sources = [\"lib.cpp\"]\n  cxx.headers = [\"lib.h\"]\n"
                            "  export headers { incpaths = [\".\"] }\n}\n");
    write("lib/lib.h", "int lib_answer();\n");
    write("lib/lib.cpp", "#include <glib.h>\n#include \"lib.h\"\nint lib_answer() { return g_answer(); }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include <glib.h>\n#include <lib.h>\nint main() { std::printf(\"%d %d\\n\", g_answer(), lib_answer()); return 0; }\n");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(commandOf("lib@linux-amd64-gcc cxx.link " + jolt::testing::SharedName("liblib")).find(" -lglib-2.0"), std::string::npos) << printed;
    std::string link = commandOf(app + " cxx.link app");
    ASSERT_FALSE(link.empty()) << printed;
    EXPECT_EQ(link.find(" -lglib-2.0"), std::string::npos) << link;
    EXPECT_EQ(UnixLines(jolt::ident::Output({out("app/bin/app")}).value_or("")), "42 42\n");
}

namespace {

// The module's --cflags with -pthread too, which isn't an include
// directory or a define: one of its other cflags (PKGCONFIG-002 rule 3).
void withPthread(const std::string& machine) {
    WriteFile(Join(machine, "lib/pkgconfig/glib-2.0.pc"),
              "prefix=" + machine + "\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: GLib\nDescription: GLib for tests\n"
              "Version: 2.84.0\nLibs: -L${libdir} -lglib-2.0\nCflags: -I${includedir}/glib-2.0 -I${libdir}/glib-2.0/include -pthread\n");
}

}  // namespace

TEST_F(PkgConfigSyslibTest, PKGCONFIG002_S07_CompilesOfEveryLanguageGetTheModulesOtherCflagsBeforeCxxFlags) {
    withPthread(machine);
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [syslib.glib]\n  cxx.sources = [\"main.cpp\", \"util.c\", \"start.S\"]\n"
                            "  cxx.flags   = [\"-O3\"]\n}\n");
    write("app/util.c", "#include <glib.h>\nint util(void) { return g_answer(); }\n");
    write("app/start.S", ".text\n");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* object : {"main.cpp.o", "util.c.o", "start.S.o"}) {
        SCOPED_TRACE(object);
        std::string compile = commandOf(app + " cxx.compile " + object);
        ASSERT_FALSE(compile.empty()) << printed;
        // The module's include directories, then its other cflags, then
        // cxx.flags, before the source.
        auto inc = compile.find(" -I" + Join(machine, "include/glib-2.0")), pthread = compile.find(" -pthread ");
        EXPECT_NE(inc, std::string::npos) << compile;
        EXPECT_NE(pthread, std::string::npos) << compile;
        EXPECT_LT(inc, pthread) << compile;
        EXPECT_NE(compile.find(" -pthread -O3 -c "), std::string::npos) << compile;
    }
    EXPECT_EQ(UnixLines(jolt::ident::Output({out("app/bin/app")}).value_or("")), "42\n");
}

TEST_F(PkgConfigSyslibTest, CXX002_S17_APkgConfigSystemLibrarysFlagsComeBeforeCxxFlags) {
    withPthread(machine);
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  requires     = [syslib.glib]\n  cxx.sources  = [\"src/a.cpp\"]\n"
                            "  cxx.flags    = [\"-O3\"]\n  cxx.cxxflags = [\"-O1\"]\n}\n");
    write("lib/src/a.cpp", "#include <glib.h>\nint a() { return g_answer(); }\n");
    verbosity = 2;
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string compile = commandOf("lib@linux-amd64-gcc cxx.compile src/a.cpp.o");
    ASSERT_FALSE(compile.empty()) << printed;
    EXPECT_NE(compile.find(" -pthread -O3 -O1 -c "), std::string::npos) << compile;
}

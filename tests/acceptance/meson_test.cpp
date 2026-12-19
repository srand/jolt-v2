// End-to-end tests of rule.meson (MESON-001): a small Meson project, pix,
// built and installed in one job (meson.opaque = true) and used from C/C++
// tasks and rules. They need meson and ninja on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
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
config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

const char* pixMeson = R"(project('pix', 'c')
add_project_arguments('-DPIX_BUILDTYPE="' + get_option('buildtype') + '"', language : 'c')
lib = library('pix', 'pix.c', install : true)
install_headers('pix.h')
executable('pixtool', 'tool.c', link_with : lib, install : true)
)";

// Meson's rule for static libraries runs rm -f before ar, and rm isn't one
// of the programs rule.meson's jobs may run without a grant (MESON-001):
// the tasks grant it with use host.rm, pending the open question of whether
// they must.
std::string pixBuild(const std::string& extra = "") {
    return "task pix {\n  use rule.meson {\n    use host.rm\n    opaque   = true\n    srcdir   = \"src\"\n    libs     = [\"pix\"]\n"
           "    programs = [\"pixtool\"]\n" + extra + "  }\n}\n";
}

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

class MesonTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"meson", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!Exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "meson-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/hosts.rules", "host rm\n");
        write("third_party/pix/jolt.build", pixBuild());
        write("third_party/pix/src/meson.build", pixMeson);
        write("third_party/pix/src/pix.h", "#pragma once\n#ifdef __cplusplus\nextern \"C\" {\n#endif\nint pix_answer(void);\n#ifdef __cplusplus\n}\n#endif\n");
        write("third_party/pix/src/pix.c", "#include \"pix.h\"\nint pix_answer(void) { return 42; }\n");
        write("third_party/pix/src/tool.c",
              "#include <stdio.h>\n#include \"pix.h\"\n"
              "int main(int argc, char** argv) {\n"
              "  FILE* f = argc > 1 ? fopen(argv[1], \"w\") : stdout;\n"
              "  fprintf(f, \"%d %s\\n\", pix_answer(), PIX_BUILDTYPE);\n"
              "  return 0;\n"
              "}\n");
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [pix]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\n#include <pix.h>\nint main() { std::printf(\"%d\\n\", pix_answer()); return 0; }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    int verbosity = 0;
    // The command of a job, as the debug level shows it (ENGINE-006).
    std::string commandOf(const std::string& job) const {
        std::size_t at = printed.find("run " + job + "\ncommand: ");
        if (at == std::string::npos) return {};
        at = printed.find("command: ", at);
        return printed.substr(at, printed.find('\n', at) - at);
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
    static const jolt::dsl::DeclaredJob* jobOf(const SessionResult& r, const std::string& name, const std::string& kind) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return nullptr;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) return &j;
        }
        return nullptr;
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
    static std::map<std::string, std::string> tree(const std::string& dir) {
        std::map<std::string, std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            if (IsRegular(Join(dir, rel))) out[rel] = readFile(Join(dir, rel));
        }
        return out;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }

    // A CMake project zlib, built with rule.cmake, that installs zlib.h,
    // libz.a and its CMake package ZLIB.
    void zlibProject() {
        write("third_party/zlib/jolt.build", "task zlib {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"z\"]\n}\n");
        write("third_party/zlib/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(zlib C)
add_library(z zlib.c)
target_include_directories(z PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include>)
install(TARGETS z EXPORT ZLIBTargets ARCHIVE DESTINATION lib)
install(FILES zlib.h DESTINATION include)
install(EXPORT ZLIBTargets NAMESPACE ZLIB:: FILE ZLIBConfig.cmake DESTINATION lib/cmake/ZLIB)
)");
        write("third_party/zlib/src/zlib.h", "#define ZLIB_VERSION \"1.3.1\"\nint zlib_answer(void);\n");
        write("third_party/zlib/src/zlib.c", "#include \"zlib.h\"\nint zlib_answer(void) { return 42; }\n");
    }
};

// Checks of rules that the scenarios don't cover, against the real meson,
// ninja and linker.
class MesonIntegrationTest : public MesonTest {};

const std::string pix = "pix@linux-amd64-gcc";

}  // namespace

TEST_F(MesonTest, MESON001_S01_AnExecutableLinksTheStaticLibraryAMesonProjectInstalls) {
    auto r = run({"app", "pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = jobOf(r, pix, "meson");
    ASSERT_TRUE(j);
    ASSERT_EQ(j->steps.size(), 3u);
    EXPECT_EQ(j->steps[0].first, "configure");
    EXPECT_EQ(j->steps[1].first, "build");
    EXPECT_EQ(j->steps[2].first, "install");
    EXPECT_TRUE(Exists(out("pix/headers/install/include/pix.h")));
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
    // app compiled against install/include and linked install/lib/libpix.a.
    const auto* link = jobOf(r, "app@linux-amd64-gcc", "cxx.link");
    ASSERT_TRUE(link);
    EXPECT_NE(args(*link).find("install/lib/libpix.a"), std::string::npos) << args(*link);
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "42\n");
}

TEST_F(MesonTest, MESON001_S03_AProgramTheProjectInstallsIsUsedAsATool) {
    write("build/rules/gen.rules", R"(rule gen {
  tool t = task pix@exec
  job {
    outputs = ["answer.txt"]
    run     = ["${t}", "${out}/answer.txt"]
  }
  export answer {
    files = outputs(".txt")
  }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.gen\n}\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string answer;
    for (const auto& [path, text] : tree(out("gen"))) {
        if (path.ends_with("answer.txt")) answer = text;
    }
    EXPECT_EQ(answer, "42 release\n");
}

TEST_F(MesonTest, MESON001_S04_OptionsOverrideTheRulesOwnSettings) {
    write("third_party/pix/src/meson.options", "option('tests', type : 'boolean', value : true)\n");
    write("third_party/pix/jolt.build", pixBuild("    options  = [\"buildtype=debug\", \"tests=false\"]\n"));
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = jobOf(r, pix, "meson");
    ASSERT_TRUE(j);
    std::string a = args(*j);
    EXPECT_NE(a.find("-Dbuildtype=debug"), std::string::npos) << a;
    EXPECT_EQ(a.find("-Dbuildtype=release"), std::string::npos) << a;
    EXPECT_NE(a.find("-Dtests=false"), std::string::npos) << a;
    // In place of the rule's setting, before the rule's others.
    EXPECT_LT(a.find("-Dbuildtype=debug"), a.find("-Dprefix=/install")) << a;
    // A debug build.
    EXPECT_EQ(jolt::ident::Output({out("pix/bin/install/bin/pixtool")}).value_or(""), "42 debug\n");
}

TEST_F(MesonTest, MESON001_S05_ASubprojectMesonWouldDownloadFailsConfigureWithMesonsMessage) {
    write("third_party/pix/src/meson.build", std::string(pixMeson) + "subproject('zlib')\n");
    write("third_party/pix/src/subprojects/zlib.wrap", "[wrap-git]\nurl = https://github.com/madler/zlib.git\nrevision = v1.3.1\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(pix + " meson"), std::string::npos) << e;
    EXPECT_NE(e.find("the configure step"), std::string::npos) << e;
    EXPECT_NE(printed.find("zlib"), std::string::npos) << printed;
    // Meson didn't try to download it.
    EXPECT_NE(printed.find("downloading is disabled"), std::string::npos) << printed;
}

TEST_F(MesonTest, MESON001_S06_ADependencyBuiltWithRuleCmakeIsFoundThroughTheCMakePrefixPath) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    zlibProject();
    // Meson's cmake method runs cmake, a host program the task grants.
    write("third_party/pix/jolt.build", "task pix {\n  requires = [zlib]\n  use rule.meson {\n    use host.cmake\n    use host.rm\n    opaque = true\n"
                                        "    srcdir = \"src\"\n    libs   = [\"pix\"]\n  }\n}\n");
    write("third_party/pix/src/meson.build", R"(project('pix', 'c')
zdep = dependency('ZLIB', method : 'cmake')
library('pix', 'pix.c', dependencies : zdep, install : true)
install_headers('pix.h')
)");
    write("third_party/pix/src/pix.c", "#include <zlib.h>\n#include \"pix.h\"\nint pix_answer(void) { return 42; }\nconst char* pix_zlib(void) { return ZLIB_VERSION; }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = jobOf(r, pix, "meson");
    ASSERT_TRUE(j);
    EXPECT_NE(args(*j).find("-Dcmake_prefix_path=['<install/>']"), std::string::npos) << args(*j);
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
}

TEST_F(MesonTest, MESON001_S07_ASrcdirWithoutMesonBuildIsAnEvaluationError) {
    write("third_party/pix/empty/README", "no meson.build here\n");
    write("third_party/pix/jolt.build", "task pix {\n  use rule.meson {\n    opaque = true\n    srcdir = \"empty\"\n    libs   = [\"pix\"]\n  }\n}\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("third_party/pix/empty"), std::string::npos) << e;
    EXPECT_NE(e.find("\"pix\""), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(MesonTest, MESON001_S08_ALibraryNamedInLibsThatIsntInstalledFailsTheJob) {
    write("third_party/pix/jolt.build", "task pix {\n  use rule.meson {\n    use host.rm\n    opaque = true\n    srcdir = \"src\"\n    libs   = [\"pix\", \"missing\"]\n  }\n}\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(pix + " meson"), std::string::npos) << e;
    EXPECT_NE(e.find("install/lib/libmissing.a"), std::string::npos) << e;
}

TEST_F(MesonTest, MESON001_S09_AFailingStepIsNamedInTheError) {
    write("third_party/pix/src/pix.c", "#include \"pix.h\"\nint pix_answer(void) {\n  return 42 +;\n}\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(pix + " meson"), std::string::npos) << e;
    EXPECT_NE(e.find("the build step"), std::string::npos) << e;
    EXPECT_NE(printed.find("pix.c:3"), std::string::npos) << printed;
}

TEST_F(MesonTest, MESON001_S10_RuleMesonWithAnMsvcToolchainIsAnEvaluationError) {
    auto r = run({"pix@windows-amd64-msvc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"pix\""), std::string::npos) << e;
    EXPECT_NE(e.find("windows-amd64-msvc"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(MesonTest, MESON001_S11_CrossCompilingAMesonProjectIsAnEvaluationError) {
    auto r = run({"pix@linux-arm64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"pix\""), std::string::npos) << e;
    EXPECT_NE(e.find("linux-arm64-gcc"), std::string::npos) << e;
    EXPECT_NE(e.find("cross-compiling Meson projects isn't supported yet"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(MesonTest, MESON001_S12_AProjectThatWritesIntoSrcdirFailsTheJob) {
    write("third_party/pix/src/meson.build",
          std::string(pixMeson) + "run_command('sh', '-c', 'echo x > ' + meson.current_source_dir() / 'generated.h', check : true)\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE((errors(r) + printed).find("third_party/pix/src/generated.h"), std::string::npos) << errors(r) << printed;
    EXPECT_FALSE(Exists(Join(ws, "third_party/pix/src/generated.h")));
}

TEST_F(MesonTest, MESON001_S13_AnUnchangedProjectIsFoundInTheCache) {
    ASSERT_EQ(run({"pix"}).exit_code, 0) << printed;
    write("third_party/pix/README.txt", "outside srcdir\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    EXPECT_EQ(printed.find("succeeded " + pix), std::string::npos) << printed;
}

// rule.meson provides install, which the path operator reaches into
// (MESON-001, DSL-002).
TEST_F(MesonTest, MESON001_S14_ATaskExportsAnIncludeDirectoryInsideItsInstallTree) {
    write("third_party/eigen/jolt.build", R"(task eigen {
  r = use rule.meson
  export headers { incpaths = [r.install / "include/eigen3"] }
}
)");
    write("third_party/eigen/meson.build", "project('eigen')\ninstall_headers('Dense', subdir : 'eigen3/Eigen')\n");
    write("third_party/eigen/Dense", "#pragma once\ninline int eigen_answer() { return 42; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [eigen]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <Eigen/Dense>\n#include <cstdio>\nint main() { std::printf(\"%d\\n\", eigen_answer()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "42\n");
    bool found = false;
    const InstanceInfo* i = instance(r, "app@linux-amd64-gcc");
    ASSERT_TRUE(i);
    for (const auto& j : i->jobs) {
        for (const auto& a : j.run) {
            for (const auto& s : a.segments) {
                found = found || (s.kind == jolt::dsl::Segment::Kind::path && s.text == "install/include/eigen3" && s.producer.starts_with("eigen@"));
            }
        }
    }
    EXPECT_TRUE(found) << printed;
}

// DSL-008-S51, meson: rule.cxx.library, a later use line of the same task,
// compiles against r.install, the install tree of rule.meson: its compile
// waits for the meson.install job, reads the installed header, and runs
// again when the install tree changes.
TEST_F(MesonTest, DSL008_S51_MesonInstallFeedsALaterRuleOfTheSameTask) {
    write("third_party/pix/jolt.build", R"(task pix {
  r = use rule.meson {
    use host.rm
    srcdir = "src"
    libs   = ["pix"]
  }
  use rule.cxx.library {
    sources  = ["use.c"]
    incpaths = [r.install / "include"]
  }
}
)");
    // Without pix.h, pix_answer is undeclared, which GCC 14 and later
    // reject in C.
    write("third_party/pix/use.c", "#include <pix.h>\nint use_answer(void) { return pix_answer(); }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "pix@linux-amd64-gcc";
    auto install = DeclaredJobs(r, inst, "meson.install"), compile = DeclaredJobs(r, inst, "cxx.compile");
    ASSERT_EQ(install.size(), 1u);
    ASSERT_EQ(compile.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*compile[0], *install[0]));
    EXPECT_TRUE(RanBefore(r, inst + " meson.install", inst + " cxx.compile")) << printed;
    r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(RanJobs(r, inst).empty()) << printed;
    // Another installed header: the compile runs again.
    write("third_party/pix/src/pix.h", "#pragma once\nint pix_answer(void);\n#define PIX_TWO 2\n");
    r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(RanJobs(r, inst + " meson.install").size(), 1u) << printed;
    EXPECT_EQ(RanJobs(r, inst + " cxx.compile").size(), 1u) << printed;
}

TEST_F(MesonIntegrationTest, MESON001_ASharedLibraryIsInTheExecutablesLibArtifact) {
    write("third_party/pix/jolt.build", pixBuild("    shared   = true\n"));
    auto r = run({"app", "pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(Exists(out("pix/shared/libpix.so")));
    EXPECT_TRUE(Exists(out("app/lib/libpix.so")));  // DSL-037 rule 11
    jolt::ident::OutputOptions o;
    o.unset = {"LD_LIBRARY_PATH"};
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}, o).value_or(""), "42\n");
}

TEST_F(MesonIntegrationTest, MESON001_TheSettingsAndTheNativeFile) {
    auto r = run({"pix"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* j = jobOf(r, pix, "meson");
    ASSERT_TRUE(j);
    std::string a = args(*j);
    EXPECT_NE(a.find("<host.meson> setup --backend=ninja <third_party/pix/src> <tmp>/build -Dbuildtype=release -Dprefix=/install -Dlibdir=lib "
                     "-Ddefault_library=static -Dwrap_mode=nodownload --native-file <tmp>/jolt-native.ini -Dc_args=['-ffile-prefix-map=<ws>=/jolt/ws'"),
              std::string::npos)
        << a;
    EXPECT_NE(a.find("<host.meson> compile -C <tmp>/build -j <cpus>"), std::string::npos) << a;
    EXPECT_NE(a.find("<host.meson> install -C <tmp>/build --no-rebuild --destdir <out>"), std::string::npos) << a;
    EXPECT_EQ(j->hosts, (std::vector<std::string>{"meson", "ninja", "rm"}));
    EXPECT_EQ(j->resources.cpus, 4);
    ASSERT_EQ(j->files.size(), 1u);
    EXPECT_EQ(j->files[0].first, "jolt-native.ini");
    // A srcdir without meson.build in the workspace.
    Remove(Join(ws, "third_party/pix/src/meson.build"));
    auto e = run({"pix"}, false);
    EXPECT_EQ(e.exit_code, 1);
    EXPECT_NE(errors(e).find("has no meson.build"), std::string::npos) << errors(e);
}

// ---- pkgconfig: a task's libraries from its installed pkg-config modules
// (MESON-001 S15-S17), with a small abseil whose modules require each
// other, absl_log -> absl_strings -> absl_base -> pthread, and a protobuf
// whose module requires absl_log privately.

namespace {

// A module installed as the project writes it, with the prefix /install.
std::string pc(const std::string& name, const std::string& fields) {
    return "prefix=/install\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\nName: " + name + "\nDescription: " + name + "\nVersion: 1\n" + fields +
           "Cflags: -I${includedir}\n";
}

// The positions of the needles in the haystack, in order; npos for one not
// found after the one before it.
std::vector<std::size_t> positions(const std::string& haystack, const std::vector<std::string>& needles) {
    std::vector<std::size_t> out;
    std::size_t at = 0;
    for (const auto& n : needles) {
        std::size_t p = at == std::string::npos ? std::string::npos : haystack.find(n, at);
        out.push_back(p);
        at = p == std::string::npos ? p : p + n.size();
    }
    return out;
}

class MesonPkgConfigTest : public MesonTest {
protected:
    void SetUp() override {
        MesonTest::SetUp();
        if (IsSkipped()) return;
        write("third_party/abseil/jolt.build", abseilBuild("[\"absl_log\", \"absl_strings\"]"));
        write("third_party/abseil/meson.build", R"(project('absl', 'c')
base = library('absl_base', 'base.c', install : true)
strings = library('absl_strings', 'strings.c', install : true)
log = library('absl_log', 'log.c', install : true)
install_headers('absl.h')
install_data('absl_base.pc', 'absl_strings.pc', 'absl_log.pc', install_dir : get_option('libdir') / 'pkgconfig')
)");
        write("third_party/abseil/absl_log.pc", pc("absl_log", "Requires: absl_strings\nLibs: -L${libdir} -labsl_log\n"));
        write("third_party/abseil/absl_strings.pc", pc("absl_strings", "Requires: absl_base\nLibs: -L${libdir} -labsl_strings\n"));
        write("third_party/abseil/absl_base.pc", pc("absl_base", "Libs: -L${libdir} -labsl_base -lpthread\n"));
        write("third_party/abseil/absl.h", "#pragma once\nint absl_base(void);\nint absl_strings(void);\nint absl_log(void);\n");
        write("third_party/abseil/base.c", "#include \"absl.h\"\nint absl_base(void) { return 1; }\n");
        write("third_party/abseil/strings.c", "#include \"absl.h\"\nint absl_strings(void) { return absl_base() + 1; }\n");
        write("third_party/abseil/log.c", "#include \"absl.h\"\nint absl_log(void) { return absl_strings() + 1; }\n");
        write("third_party/protobuf/jolt.build",
              "task protobuf.lib {\n  requires = [abseil]\n  use rule.meson {\n    use host.rm\n    pkgconfig = [\"protobuf\"]\n  }\n}\n");
        write("third_party/protobuf/meson.build", R"(project('protobuf', 'c')
library('protobuf', 'protobuf.c', install : true)
install_headers('protobuf.h')
install_data('protobuf.pc', install_dir : get_option('libdir') / 'pkgconfig')
)");
        write("third_party/protobuf/protobuf.pc", pc("protobuf", "Requires.private: absl_log\nLibs: -L${libdir} -lprotobuf\n"));
        write("third_party/protobuf/protobuf.h", "#pragma once\nint protobuf_answer(void);\n");
        write("third_party/protobuf/protobuf.c", "#include \"protobuf.h\"\nint absl_log(void);\nint protobuf_answer(void) { return absl_log() * 10; }\n");
    }
    static std::string abseilBuild(const std::string& modules, const std::string& extra = "") {
        return "task abseil {\n  use rule.meson {\n    use host.rm\n    pkgconfig = " + modules + "\n" + extra + "  }\n}\n";
    }
    // app, which links statically against the task it requires.
    void app(const std::string& dep, const std::string& header, const std::string& call) {
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [" + dep + "]\n  cxx.sources = [\"main.c\"]\n}\n");
        write("app/main.c", "#include <stdio.h>\n#include <" + header + ">\nint main(void) { printf(\"%d\\n\", " + call + "); return 0; }\n");
    }
};

}  // namespace

TEST_F(MesonPkgConfigTest, MESON001_S15_ATasksLibrariesAndTheirLinkOrderComeFromItsInstalledModules) {
    app("abseil", "absl.h", "absl_log()");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string link = commandOf("app@linux-amd64-gcc cxx.link app");
    ASSERT_FALSE(link.empty()) << printed;
    for (auto p : positions(link, {"/install/lib/libabsl_log.a", "/install/lib/libabsl_strings.a", "/install/lib/libabsl_base.a", " -lpthread"})) {
        EXPECT_NE(p, std::string::npos) << link;
    }
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "3\n");
}

TEST_F(MesonPkgConfigTest, MESON001_S16_AModulesRequirementsAreFoundInADependencysInstall) {
    app("protobuf.lib", "protobuf.h", "protobuf_answer()");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string link = commandOf("app@linux-amd64-gcc cxx.link app");
    ASSERT_FALSE(link.empty()) << printed;
    for (auto p : positions(link, {"/install/lib/libprotobuf.a", "/install/lib/libabsl_log.a", "/install/lib/libabsl_strings.a",
                                   "/install/lib/libabsl_base.a"})) {
        EXPECT_NE(p, std::string::npos) << link;
    }
    auto first = link.find("libabsl_log.a");
    EXPECT_EQ(link.find("libabsl_log.a", first + 1), std::string::npos) << link;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "30\n");
}

TEST_F(MesonPkgConfigTest, MESON001_S17_AModuleTheProjectDoesntInstallFailsTheJob) {
    write("third_party/abseil/jolt.build", abseilBuild("[\"absl_nonesuch\"]"));
    auto r = run({"abseil"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("abseil@linux-amd64-gcc meson.install"), std::string::npos) << e;
    EXPECT_NE(e.find("\"absl_nonesuch\""), std::string::npos) << e;
    EXPECT_NE(e.find("Package absl_nonesuch was not found in the pkg-config search path"), std::string::npos) << e;
}

// The same in one opaque meson job.
TEST_F(MesonPkgConfigTest, MESON001_S15_AnOpaqueMesonJobResolvesItsModulesToo) {
    write("third_party/abseil/jolt.build", abseilBuild("[\"absl_log\", \"absl_strings\"]", "    opaque    = true\n"));
    app("abseil", "absl.h", "absl_log()");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "3\n");
    write("third_party/abseil/jolt.build", abseilBuild("[\"absl_nonesuch\"]", "    opaque    = true\n"));
    r = run({"abseil"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("abseil@linux-amd64-gcc meson install/"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"absl_nonesuch\""), std::string::npos) << errors(r);
}

// pkgconfig with shared = true is an evaluation error where the task sets
// pkgconfig, naming the task and both params (MESON-001 rule 20), whatever
// opaque is.
TEST_F(MesonPkgConfigTest, MESON001_S19_PkgconfigWithSharedLibrariesIsAnEvaluationError) {
    for (const std::string opaque : {"", "    opaque    = true\n"}) {
        write("third_party/abseil/jolt.build", abseilBuild("[\"absl_log\"]", "    shared    = true\n" + opaque));
        auto r = run({"abseil"});
        EXPECT_EQ(r.exit_code, 1) << opaque;
        std::string e = errors(r);
        EXPECT_NE(e.find("third_party/abseil/jolt.build:"), std::string::npos) << e;
        EXPECT_NE(e.find("the task \"abseil\" sets pkgconfig (meson.pkgconfig) with shared (meson.shared) = true"), std::string::npos) << e;
        EXPECT_NE(e.find("shared libraries can't be taken from its pkg-config modules"), std::string::npos) << e;
        for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    }
}

// jolt inspect shows jolt-pkgconfig.libs as the archive artifact's file,
// and a link that reads the artifact expands it into the libraries it
// lists (MESON-001 rule 20).
TEST_F(MesonPkgConfigTest, MESON001_S20_WithPkgconfigTheArchiveArtifactNamesTheFileThatListsTheLibraries) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto in = InspectTask(o, "abseil", InspectLevel::instance);
    ASSERT_TRUE(in.inspection) << (in.errors.empty() ? "" : in.errors[0]);
    auto archive = in.inspection->artifacts.find("archive");
    ASSERT_NE(archive, in.inspection->artifacts.end());
    auto files = archive->second.find("files");
    ASSERT_NE(files, archive->second.end());
    ASSERT_EQ(files->second.items.size(), 1u) << files->second.String();
    EXPECT_EQ(files->second.items[0].text, "jolt-pkgconfig.libs") << files->second.String();
    EXPECT_FALSE(files->second.items[0].producer.empty());
    // The link that reads it links the libraries it lists, in their order,
    // not the file.
    app("abseil", "absl.h", "absl_log()");
    verbosity = 2;
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string link = commandOf("app@linux-amd64-gcc cxx.link app");
    ASSERT_FALSE(link.empty()) << printed;
    for (auto p : positions(link, {"/install/lib/libabsl_log.a", "/install/lib/libabsl_strings.a", "/install/lib/libabsl_base.a"})) {
        EXPECT_NE(p, std::string::npos) << link;
    }
    EXPECT_EQ(link.find("jolt-pkgconfig.libs"), std::string::npos) << link;
}

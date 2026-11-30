// End-to-end tests of rule.meson (MESON-001): a small Meson project, pix,
// built and installed in one job (meson.opaque = true) and used from C/C++
// tasks and rules. They need meson and ninja on the machine.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

class MesonTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"meson", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!fs::exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("meson-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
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
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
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
    static std::map<std::string, std::string> tree(const fs::path& dir) {
        std::map<std::string, std::string> out;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file()) out[fs::relative(it->path(), dir).generic_string()] = readFile(it->path());
        }
        return out;
    }
    fs::path out(const std::string& rel) const { return ws / ".jolt/out/linux-amd64-gcc" / rel; }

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
    EXPECT_TRUE(fs::exists(out("pix/headers/install/include/pix.h")));
    EXPECT_TRUE(fs::exists(out("pix/archive/install/lib/libpix.a")));
    // app compiled against install/include and linked install/lib/libpix.a.
    const auto* link = jobOf(r, "app@linux-amd64-gcc", "cxx.link");
    ASSERT_TRUE(link);
    EXPECT_NE(args(*link).find("install/lib/libpix.a"), std::string::npos) << args(*link);
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}).value_or(""), "42\n");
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
    EXPECT_EQ(jolt::ident::Output({out("pix/bin/install/bin/pixtool").string()}).value_or(""), "42 debug\n");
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
    EXPECT_TRUE(fs::exists(out("pix/archive/install/lib/libpix.a")));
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
    EXPECT_FALSE(fs::exists(ws / "third_party/pix/src/generated.h"));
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
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}).value_or(""), "42\n");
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

TEST_F(MesonIntegrationTest, MESON001_ASharedLibraryIsBesideTheExecutable) {
    write("third_party/pix/jolt.build", pixBuild("    shared   = true\n"));
    auto r = run({"app", "pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(fs::exists(out("pix/shared/libpix.so")));
    EXPECT_TRUE(fs::exists(out("app/bin/libpix.so")));
    jolt::ident::OutputOptions o;
    o.unset = {"LD_LIBRARY_PATH"};
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}, o).value_or(""), "42\n");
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
    fs::remove(ws / "third_party/pix/src/meson.build");
    auto e = run({"pix"}, false);
    EXPECT_EQ(e.exit_code, 1);
    EXPECT_NE(errors(e).find("has no meson.build"), std::string::npos) << errors(e);
}

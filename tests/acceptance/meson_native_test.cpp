// End-to-end tests of rule.meson's native mode, its default (MESON-002): a
// small Meson project, pix, built as one job per edge of its Ninja graph.
// They need meson, ninja and python3 on the machine.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <vector>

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
)";

// Meson's rule for static libraries runs rm -f before ar, and rm isn't one
// of the programs rule.meson's jobs may run without a grant (MESON-002):
// the tasks grant it with use host.rm, pending the open question of whether
// they must.
std::string pixBuild(const std::vector<std::string>& hosts = {"python3", "rm"}, const std::string& extra = "") {
    std::string grants;
    for (const auto& h : hosts) grants += "    use host." + h + "\n";
    return "task pix {\n" + extra + "  use rule.meson {\n" + grants + "    srcdir = \"src\"\n    libs   = [\"pix\"]\n  }\n}\n";
}

// The custom target runs python3 through the shell, so that Meson doesn't
// put its own interpreter in its place when the task has no python3.
std::string pixMeson(const std::string& library = "library('pix', 'a.c', 'b.c', version_h, install : true)", const std::string& extra = "") {
    return R"(project('pix', 'c')
version_h = custom_target('version', output : 'version.h', input : 'gen.py',
                          command : [find_program('sh'), '-c', 'python3 "$0" "$1"', '@INPUT@', '@OUTPUT@'])
)" + library + "\ninstall_headers('pix.h')\n" + extra;
}

const std::string inst = "pix@linux-amd64-gcc";

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

class MesonNativeTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed;
    std::string stdlib;  // python3's standard library

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"meson", "ninja", "python3"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!fs::exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        auto lib = jolt::ident::Output({"python3", "-c", "import sysconfig; print(sysconfig.get_paths()['stdlib'])"});
        if (!lib || lib->empty()) GTEST_SKIP() << "python3 has no standard library";
        stdlib = *lib;
        while (!stdlib.empty() && (stdlib.back() == '\n' || stdlib.back() == '\r')) stdlib.pop_back();
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("meson-native-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        useWorkspace(base / "home/a/ws", base / "cache");
        pixProject(ws);
    }
    void TearDown() override {
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    void useWorkspace(const fs::path& w, const fs::path& c) {
        ws = w;
        cache = c;
        fs::create_directories(ws);
    }
    void write(const std::string& rel, const std::string& text) { writeIn(ws, rel, text); }
    static void writeIn(const fs::path& root, const std::string& rel, const std::string& text) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << text;
    }
    void pixProject(const fs::path& root) const {
        writeIn(root, "jolt.workspace", workspaceText);
        writeIn(root, "build/rules/hosts.rules", "host python3 {\n  dirs = [\"" + stdlib + "\"]\n}\nhost rm\n");
        writeIn(root, "third_party/pix/jolt.build", pixBuild());
        writeIn(root, "third_party/pix/src/meson.build", pixMeson());
        writeIn(root, "third_party/pix/src/gen.py", "import sys\nopen(sys.argv[1], 'w').write('#define PIX_VERSION 1\\n')\n");
        writeIn(root, "third_party/pix/src/pix.h", "#pragma once\nint pix_a(void);\nint pix_b(void);\n");
        writeIn(root, "third_party/pix/src/a.c", "#include \"pix.h\"\n#include \"version.h\"\nint pix_a(void) { return PIX_VERSION; }\n");
        writeIn(root, "third_party/pix/src/b.c", "#include \"pix.h\"\nint pix_b(void) { return 2; }\n");
    }

    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool ran(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name) return true;
        }
        return false;
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(inst + " " + kind + " ")) ++n;
        }
        return n;
    }
    static std::string edge(const std::string& label) { return inst + " meson.edge " + label; }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static const jolt::dsl::DeclaredJob* edgeJob(const SessionResult& r, const std::string& output) {
        const InstanceInfo* i = instance(r, inst);
        if (!i) return nullptr;
        for (const auto& j : i->jobs) {
            if (j.kind == "meson.edge" && j.outputs.front() == "build/" + output) return &j;
        }
        return nullptr;
    }
    static std::string command(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& seg : j.run.at(2).segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        return s;
    }
    // The fingerprints of the meson.edge jobs, by their first output.
    static std::map<std::string, std::string> edgeFingerprints(const SessionResult& r) {
        std::map<std::string, std::string> out;
        const InstanceInfo* i = instance(r, inst);
        if (!i) return out;
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            if (i->jobs[k].kind == "meson.edge") out[i->jobs[k].outputs.front()] = i->fingerprints[k];
        }
        return out;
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

    // Builds pix in the workspace /srv/b/ws, with another cache and home.
    SessionResult inOtherWorkspace(const std::function<void(const fs::path&)>& more = {}) {
        useWorkspace(base / "srv/b/ws", base / "other-cache");
        pixProject(ws);
        if (more) more(ws);
        const char* home = std::getenv("HOME");
        std::string savedHome = home ? home : "";
        ::setenv("HOME", (base / "other-home").c_str(), 1);
        auto r = run({"pix"});
        ::setenv("HOME", savedHome.c_str(), 1);
        return r;
    }
};

}  // namespace

TEST_F(MesonNativeTest, MESON002_S01_TheProjectBuildsAsConfigureImportOneJobPerEdgeAndInstall) {
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " meson.configure build/")) << printed;
    EXPECT_TRUE(ran(r, inst + " meson.import meson.edges")) << printed;
    EXPECT_TRUE(ran(r, inst + " meson.install install/")) << printed;
    for (const char* label : {"libpix.a.p/a.c.o", "libpix.a.p/b.c.o", "libpix.a", "version.h"}) EXPECT_TRUE(ran(r, edge(label))) << label << "\n" << printed;
    EXPECT_EQ(ranOfKind(r, "meson.edge"), 4u) << printed;
    // No job of the primitive meson.
    for (const auto& j : instance(r, inst)->jobs) EXPECT_NE(j.kind, "meson") << j.id;
    // The artifacts of MESON-001.
    EXPECT_TRUE(fs::exists(out("pix/headers/install/include/pix.h")));
    EXPECT_EQ(tree(out("pix/archive")).size(), 1u);
    EXPECT_TRUE(fs::exists(out("pix/archive/install/lib/libpix.a")));
    EXPECT_TRUE(fs::is_directory(out("pix/meson/install")));
}

TEST_F(MesonNativeTest, MESON002_S02_ChangingOneSourceRebuildsOnlyWhatItAffects) {
    ASSERT_EQ(run({"pix"}).exit_code, 0) << printed;
    write("third_party/pix/src/b.c", "#include \"pix.h\"\nint pix_b(void) { return 3; }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("libpix.a.p/b.c.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("libpix.a"))) << printed;
    EXPECT_TRUE(ran(r, inst + " meson.install install/")) << printed;
    EXPECT_FALSE(ran(r, edge("libpix.a.p/a.c.o"))) << printed;
    EXPECT_FALSE(ran(r, edge("version.h"))) << printed;
}

TEST_F(MesonNativeTest, MESON002_S03_ChangingAHeaderRebuildsOnlyTheCompilesThatReadIt) {
    write("third_party/pix/src/pa.h", "#define PA 1\n");
    write("third_party/pix/src/a.c", "#include \"pix.h\"\n#include \"pa.h\"\n#include \"version.h\"\nint pix_a(void) { return PIX_VERSION + PA; }\n");
    ASSERT_EQ(run({"pix"}).exit_code, 0) << printed;
    write("third_party/pix/src/pa.h", "#define PA 2\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("libpix.a.p/a.c.o"))) << printed;
    EXPECT_FALSE(ran(r, edge("libpix.a.p/b.c.o"))) << printed;
}

TEST_F(MesonNativeTest, MESON002_S04_AnEdgeThatRunsMesonInternalUsesTheMachinesMeson) {
    write("third_party/pix/jolt.build", "task pix {\n  use rule.meson {\n    use host.python3\n    srcdir = \"src\"\n    shared = true\n"
                                        "    libs   = [\"pix\"]\n  }\n}\n");
    // An executable that links the library reads its symbols file.
    write("third_party/pix/src/meson.build", pixMeson("lib = library('pix', 'a.c', 'b.c', version_h, install : true)",
                                                      "executable('pixtool', 'tool.c', link_with : lib, install : true)\n"));
    write("third_party/pix/src/tool.c", "#include \"pix.h\"\nint main(void) { return pix_a() + pix_b() == 3 ? 0 : 1; }\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("libpix.so.p/libpix.so.symbols"))) << printed;
    const auto* sym = edgeJob(r, "libpix.so.p/libpix.so.symbols");
    ASSERT_TRUE(sym);
    std::string c = command(*sym);
    EXPECT_NE(c.find("<host.meson> --internal symbolextractor"), std::string::npos) << c;
    EXPECT_TRUE(fs::exists(out("pix/shared/libpix.so")));
}

TEST_F(MesonNativeTest, MESON002_S05_ACustomTargetThatRunsAHostProgramTheTaskDoesntGrantFailsItsJob) {
    write("third_party/pix/jolt.build", pixBuild({"rm"}));
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(edge("version.h")), std::string::npos) << e << printed;
    // The shell's message names the program it couldn't run. The path of
    // python3 that it tried needs the sandbox's report of an attempted
    // execution (SANDBOX-001), which it doesn't make yet.
    EXPECT_NE(printed.find("python3"), std::string::npos) << printed;
}

TEST_F(MesonNativeTest, MESON002_S06_AFailingCompileIsNamedByItsEdge) {
    write("third_party/pix/src/a.c", "#include \"pix.h\"\nint pix_a(void) {\n  return 1 +;\n}\n");
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(edge("libpix.a.p/a.c.o")), std::string::npos) << e;
    EXPECT_NE(e.find("Compiling C object libpix.a.p/a.c.o"), std::string::npos) << e;
    EXPECT_NE(printed.find("a.c:3"), std::string::npos) << printed;
}

TEST_F(MesonNativeTest, MESON002_S08_AnEdgeNamingAPathOutsideTheAllowedDirectoriesFailsTheImportJob) {
    write("third_party/pix/src/meson.build",
          pixMeson("library('pix', 'a.c', 'b.c', version_h, install : true)",
                   "custom_target('x', output : 'x.o', command : [find_program('sh'), '-c', 'cat /opt/vendor/include/x.h > @OUTPUT@'], "
                   "build_by_default : true)\n"));
    auto r = run({"pix"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " meson.import"), std::string::npos) << e;
    EXPECT_NE(e.find("\"x.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("/opt/vendor/include/x.h"), std::string::npos) << e;
}

TEST_F(MesonNativeTest, MESON002_S09_TheRegenerateEdgeIsntImported) {
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& j : instance(r, inst)->jobs) {
        if (j.kind != "meson.edge") continue;
        for (const auto& o : j.outputs) EXPECT_NE(o, "build/build.ninja") << j.id;
        EXPECT_EQ(command(j).find("--internal regenerate"), std::string::npos) << j.id;
    }
}

TEST_F(MesonNativeTest, MESON002_S10_TheSameProjectInTwoWorkspacesHasTheSameFingerprints) {
    auto first = run({"pix"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto firstTree = tree(out("pix"));
    auto firstFps = edgeFingerprints(first);
    auto second = inOtherWorkspace();
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_EQ(firstFps.size(), 4u);
    EXPECT_EQ(edgeFingerprints(second), firstFps);
    auto secondTree = tree(out("pix"));
    ASSERT_EQ(firstTree.size(), secondTree.size());
    for (const auto& [path, text] : firstTree) {
        ASSERT_TRUE(secondTree.contains(path)) << path;
        EXPECT_TRUE(secondTree.at(path) == text) << path << " differs";
    }
}

TEST_F(MesonNativeTest, MESON002_S11_AnEdgeThatReadsADependencysInstalledHeadersReadsThemFromItsArtifact) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    auto withZlib = [](const fs::path& root) {
        writeIn(root, "third_party/zlib/jolt.build", "task zlib {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"z\"]\n}\n");
        writeIn(root, "third_party/zlib/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(zlib C)
add_library(z zlib.c)
target_include_directories(z PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include>)
install(TARGETS z EXPORT ZLIBTargets ARCHIVE DESTINATION lib)
install(FILES zlib.h DESTINATION include)
install(EXPORT ZLIBTargets NAMESPACE ZLIB:: FILE ZLIBConfig.cmake DESTINATION lib/cmake/ZLIB)
)");
        writeIn(root, "third_party/zlib/src/zlib.h", "#define ZLIB_VERSION \"1.3.1\"\nint zlib_answer(void);\n");
        writeIn(root, "third_party/zlib/src/zlib.c", "#include \"zlib.h\"\nint zlib_answer(void) { return 42; }\n");
        // Meson's cmake method runs cmake, a host program the task lists.
        writeIn(root, "third_party/pix/jolt.build", pixBuild({"python3", "cmake", "rm"}, "  requires = [zlib]\n"));
        writeIn(root, "third_party/pix/src/meson.build",
                pixMeson("zdep = dependency('ZLIB', method : 'cmake')\nlibrary('pix', 'a.c', 'b.c', version_h, dependencies : zdep, install : true)"));
        writeIn(root, "third_party/pix/src/a.c",
                "#include <zlib.h>\n#include \"pix.h\"\n#include \"version.h\"\nconst char* pix_zlib(void) { return ZLIB_VERSION; }\nint pix_a(void) { return PIX_VERSION; }\n");
    };
    withZlib(ws);
    auto first = run({"pix"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(ran(first, inst + " meson.import meson.edges")) << printed;
    const auto* a = edgeJob(first, "libpix.a.p/a.c.o");
    ASSERT_TRUE(a);
    const InstanceInfo* z = instance(first, "zlib@linux-amd64-gcc");
    ASSERT_TRUE(z);
    std::string installJob;
    for (const auto& j : z->jobs) {
        if (j.kind == "cmake.install") installJob = j.id;
    }
    ASSERT_FALSE(installJob.empty());
    bool readsZlib = false;
    for (const auto& in : a->inputs) {
        if (in.producer == installJob && in.text.starts_with("install/")) readsZlib = true;
    }
    EXPECT_TRUE(readsZlib) << command(*a);
    EXPECT_NE(command(*a).find("/jolt/deps/linux-amd64-gcc/zlib/cmake/install/include"), std::string::npos) << command(*a);
    auto firstFps = edgeFingerprints(first);
    auto second = inOtherWorkspace(withZlib);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    ASSERT_TRUE(firstFps.contains("build/libpix.a.p/a.c.o"));
    EXPECT_EQ(edgeFingerprints(second).at("build/libpix.a.p/a.c.o"), firstFps.at("build/libpix.a.p/a.c.o"));
}

TEST_F(MesonNativeTest, MESON002_MsvcIsAnEvaluationError) {
    auto r = run({"pix@windows-amd64-msvc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"pix\""), std::string::npos) << e;
    EXPECT_NE(e.find("windows-amd64-msvc"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(MesonNativeTest, MESON002_ASecondBuildRunsNoJob) {
    ASSERT_EQ(run({"pix"}).exit_code, 0) << printed;
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

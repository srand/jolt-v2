// End-to-end tests of rule.meson's native mode, its default (MESON-002): a
// small Meson project, pix, built as one job per edge of its Ninja graph.
// They need meson, ninja and python3 on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "meson/meson.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <sstream>
#include <vector>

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

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

class MesonNativeTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::string stdlib;  // python3's standard library
    // Serves downloads (DOWNLOAD-001), if a test starts it.
    gopp::ptr<gopp::httptest::Server> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        JOLT_SKIP_LINUX_WORKSPACE();
        for (const char* p : {"meson", "ninja", "python3"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
        auto lib = jolt::ident::Output({"python3", "-c", "import sysconfig; print(sysconfig.get_paths()['stdlib'])"});
        if (!lib || lib->empty()) GTEST_SKIP() << "python3 has no standard library";
        stdlib = *lib;
        while (!stdlib.empty() && (stdlib.back() == '\n' || stdlib.back() == '\r')) stdlib.pop_back();
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "meson-native-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        useWorkspace(Join(base, "home/a/ws"), Join(base, "cache"));
        pixProject(ws);
    }
    void TearDown() override {
        if (server) server->Close();
        if (!base.empty()) RemoveAll(base);
    }

    void useWorkspace(const std::string& w, const std::string& c) {
        ws = w;
        cache = c;
        MkdirAll(ws);
    }
    void write(const std::string& rel, const std::string& text) { writeIn(ws, rel, text); }
    static void writeIn(const std::string& root, const std::string& rel, const std::string& text) {
        WriteFile(Join(root, rel), text);
    }
    void pixProject(const std::string& root) const {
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
        if (server) o.http.transport = server->Client().Transport;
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
    static std::map<std::string, std::string> tree(const std::string& dir) {
        std::map<std::string, std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            if (IsRegular(Join(dir, rel))) out[rel] = readFile(Join(dir, rel));
        }
        return out;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }

    // Builds pix in the workspace /srv/b/ws, with another cache and home.
    SessionResult inOtherWorkspace(const std::function<void(const std::string&)>& more = {}) {
        useWorkspace(Join(base, "srv/b/ws"), Join(base, "other-cache"));
        pixProject(ws);
        if (more) more(ws);
        std::string home(gopp::os::Getenv("HOME").view());
        std::string savedHome = home;
        gopp::os::Setenv("HOME", Join(base, "other-home"));
        auto r = run({"pix"});
        gopp::os::Setenv("HOME", savedHome);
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
    EXPECT_TRUE(Exists(out("pix/headers/install/include/pix.h")));
    EXPECT_EQ(tree(out("pix/archive")).size(), 1u);
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
    EXPECT_TRUE(IsDir(out("pix/meson/install")));
}

// Before the meson.import job has run, jolt inspect -v follows it with
// "(created when <it> runs)" and shows no meson.edge job; once the build
// has run it, with the meson.edge jobs it created, from its result in the
// local cache, each marked as created by it. No job runs (ENGINE-009
// rules 15, 16).
TEST_F(MesonNativeTest, ENGINE009_S21_BeforeTheMesonImportJobHasRunInspectSaysWhenItsEdgeJobsAreCreated) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto r = InspectTask(o, "pix", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    bool import = false;
    for (const auto& j : r.inspection->jobs) {
        EXPECT_NE(j.kind, "meson.edge") << j.name;
        EXPECT_FALSE(j.created_by) << j.name;
        EXPECT_EQ(j.creates_when_run, j.kind == "meson.import") << j.name;
        if (j.kind == "meson.import") {
            import = true;
            EXPECT_EQ(j.name, inst + " meson.import meson.edges");
        }
    }
    EXPECT_TRUE(import);
    // Nothing ran: no artifact.
    for (const auto& rel : WalkTree(Join(cache, "artifacts"))) EXPECT_FALSE(IsRegular(Join(cache, "artifacts", rel))) << rel;

    auto built = run({"pix"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    r = InspectTask(o, "pix", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    const auto& jobs = r.inspection->jobs;
    std::size_t at = jobs.size();
    for (std::size_t k = 0; k < jobs.size(); ++k) {
        if (jobs[k].kind == "meson.import") at = k;
    }
    ASSERT_LT(at, jobs.size());
    EXPECT_FALSE(jobs[at].creates_when_run);
    std::vector<std::string> edges;
    for (std::size_t k = at + 1; k < jobs.size() && jobs[k].kind == "meson.edge"; ++k) {
        EXPECT_EQ(jobs[k].created_by, std::optional<std::string>(jobs[at].name)) << jobs[k].name;
        edges.push_back(jobs[k].name);
    }
    EXPECT_EQ(edges.size(), 4u);
    for (const char* label : {"libpix.a.p/a.c.o", "libpix.a.p/b.c.o", "libpix.a", "version.h"}) {
        EXPECT_NE(std::find(edges.begin(), edges.end(), edge(label)), edges.end()) << label;
    }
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
    EXPECT_TRUE(Exists(out("pix/shared/libpix.so")));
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

TEST_F(MesonNativeTest, MESON002_ACommandMayNameTheInstallDirectoryAsText) {
    // As libva compiles in where its configuration is.
    write("third_party/foo/jolt.build", "task foo {\n  use rule.meson {\n    use host.rm\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n}\n");
    write("third_party/foo/src/meson.build", "project('foo', 'c')\nexecutable('app', 'app.c', c_args : '-DETC=\"' + get_option('prefix') / 'etc' + '\"', install : true)\n");
    write("third_party/foo/src/app.c", "#include <stdio.h>\nint main(void) { puts(ETC); return 0; }\n");
    auto r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("foo/meson/install/bin/app")}).value_or(""), "/install/etc\n");
}

TEST_F(MesonNativeTest, MESON002_ACommandMayNameTheFileThatAHostProgramLinksTo) {
    // As Meson names the python3 that the one on PATH links to.
    const std::string base = Join(ws, "..", "host-links-" + std::to_string(gopp::os::Getpid()));
    MkdirAll(Join(base, "pkg"));
    MkdirAll(Join(base, "path"));
    CopyFile(jolt::testing::HelperProgram(), Join(base, "pkg/jttool-1.2"));
    Symlink("jttool-1.2", Join(base, "pkg/jttool1.2"));
    Symlink("jttool1.2", Join(base, "pkg/jttool"));
    Symlink(Join(base, "pkg/jttool"), Join(base, "path/jttool"));
    const std::string saved(gopp::os::Getenv("PATH").view());
    gopp::os::Setenv("PATH", Join(base, "path") + jolt::testing::PathSep + saved);
    write("build/rules/jttool.rules", "host jttool {\n  dirs = [\"" + Join(base, "pkg") + "\"]\n}\n");
    write("third_party/foo/jolt.build", "task foo {\n  use rule.meson {\n    use host.jttool\n    use host.rm\n    srcdir = \"src\"\n  }\n}\n");
    write("third_party/foo/src/in.txt", "text\n");
    // jttool-1.2 is another name: a program may act by its name.
    for (const std::string name : {"jttool", "jttool1.2", "jttool-1.2"}) {
        write("third_party/foo/src/meson.build", "project('foo')\ncustom_target('t', input : 'in.txt', output : 'out.txt', command : ['" + Join(base, "pkg", name) +
                                                     "', '__jolt-test', 'copy', '@INPUT@', '@OUTPUT@'], install : true, install_dir : 'share')\n");
        auto r = run({"foo"});
        EXPECT_EQ(r.exit_code, name == "jttool-1.2" ? 1 : 0) << name << errors(r) << printed;
        if (name == "jttool-1.2") {
            EXPECT_NE(errors(r).find("foo@linux-amd64-gcc meson.import"), std::string::npos) << errors(r);
        } else {
            EXPECT_EQ(readFile(out("foo/meson/install/share/out.txt")), "text\n") << name;
        }
    }
    gopp::os::Setenv("PATH", saved);
    RemoveAll(base);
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
    auto withZlib = [](const std::string& root) {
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

// meson setup writes a shared library's versioned names as links in the
// build directory; the edge that links the library outputs only
// libfoo.so.1.2.3. The links are made in that edge's job instead of being
// part of the configure job's artifact (MESON-002 rule 17).
TEST_F(MesonNativeTest, MESON002_S12_ASharedLibrarysVersionedLinksAreMadeInTheJobThatLinksTheLibrary) {
    write("third_party/foo/jolt.build", "task foo {\n  use rule.meson {\n    srcdir = \"src\"\n  }\n}\n");
    write("third_party/foo/src/meson.build", "project('foo', 'c')\n"
                                             "foo = shared_library('foo', 'foo.c', version : '1.2.3', soversion : '1', install : true)\n"
                                             "executable('app', 'app.c', link_with : foo, install : true)\n");
    write("third_party/foo/src/foo.c", "int foo(void) { return 1; }\n");
    write("third_party/foo/src/app.c", "int foo(void);\nint main(void) { return foo() - 1; }\n");
    auto r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, "foo@linux-amd64-gcc");
    ASSERT_TRUE(i);
    // The configure job's artifact holds neither link, and records both.
    std::string configureFp;
    const jolt::dsl::DeclaredJob* lib = nullptr;
    for (std::size_t k = 0; k < i->jobs.size(); ++k) {
        if (i->jobs[k].kind == "meson.configure" && k < i->fingerprints.size()) configureFp = i->fingerprints[k];
        if (i->jobs[k].kind == "meson.edge" && i->jobs[k].outputs.front() == "build/libfoo.so.1.2.3") lib = &i->jobs[k];
        // No job is named after a link.
        if (i->jobs[k].kind == "meson.edge") {
            EXPECT_NE(i->jobs[k].outputs.front(), "build/libfoo.so") << i->jobs[k].id;
            EXPECT_NE(i->jobs[k].outputs.front(), "build/libfoo.so.1") << i->jobs[k].id;
        }
    }
    ASSERT_FALSE(configureFp.empty());
    const std::string stored = Join(cache, "artifacts", configureFp.substr(0, 2), configureFp, "files", "build");
    EXPECT_FALSE(Exists(Join(stored, "libfoo.so")) || IsSymlink(Join(stored, "libfoo.so")));
    EXPECT_FALSE(Exists(Join(stored, "libfoo.so.1")) || IsSymlink(Join(stored, "libfoo.so.1")));
    EXPECT_EQ(readFile(Join(stored, jolt::meson::LinksFile)), "libfoo.so\tlibfoo.so.1\nlibfoo.so.1\tlibfoo.so.1.2.3\n");
    // The job that links the library also outputs them.
    ASSERT_TRUE(lib) << printed;
    EXPECT_NE(std::find(lib->outputs.begin(), lib->outputs.end(), "build/libfoo.so"), lib->outputs.end());
    EXPECT_NE(std::find(lib->outputs.begin(), lib->outputs.end(), "build/libfoo.so.1"), lib->outputs.end());
    std::string libFp;
    for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
        if (&i->jobs[k] == lib) libFp = i->fingerprints[k];
    }
    ASSERT_FALSE(libFp.empty());
    const std::string built = Join(cache, "artifacts", libFp.substr(0, 2), libFp, "files", "build");
    EXPECT_EQ(Readlink(Join(built, "libfoo.so")), std::string("libfoo.so.1"));
    EXPECT_EQ(Readlink(Join(built, "libfoo.so.1")), std::string("libfoo.so.1.2.3"));
    EXPECT_TRUE(LstatIsRegular(Join(built, "libfoo.so.1.2.3")));
    // The install tree holds the links, which lead to the library.
    const std::string installed = out("foo/meson/install/lib");
    ASSERT_TRUE(IsSymlink(Join(installed, "libfoo.so"))) << printed;
    ASSERT_TRUE(IsSymlink(Join(installed, "libfoo.so.1")));
    EXPECT_TRUE(LstatIsRegular(Join(installed, "libfoo.so.1.2.3")));
    EXPECT_TRUE(IsRegular(Join(installed, "libfoo.so")));
}

// Meson makes a static library that isn't installed a thin archive (ar
// csrDT), which names its object files and doesn't hold them: the job that
// links it needs them too, and links again when one of them changes, though
// the archive's own content stays the same.
TEST_F(MesonNativeTest, MESON002_S13_AJobThatReadsAThinArchiveReadsItsMembers) {
    write("third_party/foo/jolt.build", "task foo {\n  use rule.meson {\n    use host.rm\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n}\n");
    write("third_party/foo/src/meson.build", "project('foo', 'c')\n"
                                             "common = static_library('common', 'common.c')\n"
                                             "executable('app', 'app.c', link_with : common, install : true)\n");
    write("third_party/foo/src/common.c", "int common(void) { return 3; }\n");
    write("third_party/foo/src/app.c", "int common(void);\nint main(void) { return common(); }\n");
    auto r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, "foo@linux-amd64-gcc");
    ASSERT_TRUE(i);
    auto inputsOf = [&](const std::string& output) {
        std::vector<std::string> texts;
        for (const auto& j : i->jobs) {
            if (j.kind != "meson.edge" || j.outputs.front() != output) continue;
            for (const auto& in : j.inputs) texts.push_back(in.text);
        }
        return texts;
    };
    const auto inputs = inputsOf("build/app");
    EXPECT_NE(std::find(inputs.begin(), inputs.end(), "build/libcommon.a"), inputs.end()) << printed;
    EXPECT_NE(std::find(inputs.begin(), inputs.end(), "build/libcommon.a.p/common.c.o"), inputs.end()) << printed;
    const std::string before = readFile(out("foo/meson/install/bin/app"));
    write("third_party/foo/src/common.c", "int common(void) { return 4; }\n");
    r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(readFile(out("foo/meson/install/bin/app")), before);
}

// A shared library that needs another package's shared library: the linker
// finds the second one when a project links the first (MESON-001 rule 24,
// CMAKE-001 rule 27). mid's files for find_package and pkg-config name only
// mid, as a project's do that links low privately.
namespace {

void writeLowAndMid(const std::string& ws, bool shared) {
    const std::string s = shared ? "true" : "false";
    for (std::string name : {"low", "mid"}) {
        const std::string dir = "third_party/" + name;
        const std::string requires_ = name == "mid" ? "  requires     = [low]\n" : "";
        WriteFile(Join(ws, dir + "/jolt.build"), "task " + name + " {\n  use rule.cmake\n" + requires_ + "  cmake.srcdir = \"src\"\n  cmake.shared = " + s +
                                             "\n  cmake.libs   = [\"" + name + "\"]\n}\n");
        const std::string find = name == "mid" ? "find_package(low REQUIRED)\n" : "", link = name == "mid" ? "target_link_libraries(mid PRIVATE low::low m)\n" : "";
        const std::string libs = name == "mid" && !shared ? "-lmid -lm\\nRequires: low" : "-l" + name;
        WriteFile(Join(ws, dir + "/src/CMakeLists.txt"), "cmake_minimum_required(VERSION 3.20)\nproject(" + name + " C)\n" + find + "add_library(" + name + " " + name + ".c)\n" +
                                                     "target_include_directories(" + name + " PUBLIC $<INSTALL_INTERFACE:include>)\n" + link +
                                                     "install(TARGETS " + name + " EXPORT " + name + "Targets)\ninstall(FILES " + name + ".h DESTINATION include)\n" +
                                                     "install(EXPORT " + name + "Targets NAMESPACE " + name + ":: FILE " + name + "Config.cmake DESTINATION lib/cmake/" + name + ")\n" +
                                                     "file(WRITE ${CMAKE_BINARY_DIR}/" + name + ".pc \"prefix=${CMAKE_INSTALL_PREFIX}\\nName: " + name +
                                                     "\\nDescription: x\\nVersion: 1\\nLibs: -L\\${prefix}/lib " + libs + "\\nCflags: -I\\${prefix}/include\\n\")\n" +
                                                     "install(FILES ${CMAKE_BINARY_DIR}/" + name + ".pc DESTINATION lib/pkgconfig)\n");
        WriteFile(Join(ws, dir + "/src/" + name + ".h"), "double " + name + "(double x);\n");
    }
    WriteFile(Join(ws, "third_party/low/src/low.c"), "#include \"low.h\"\ndouble low(double x) { return x + 1; }\n");
    WriteFile(Join(ws, "third_party/mid/src/mid.c"), "#include \"mid.h\"\n#include <low.h>\n#include <math.h>\ndouble mid(double x) { return low(floor(x)); }\n");
}

const char* midApp = "#include <mid.h>\nint main(int argc, char** argv) { (void)argv; return mid(argc + 0.5) != 2; }\n";

}  // namespace

TEST_F(MesonNativeTest, MESON001_S22_AProjectLinksASharedLibraryThatNeedsAnotherPackages) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeLowAndMid(ws, true);
    write("app/src/meson.build", "project('app', 'c')\nexecutable('app', 'main.c', dependencies : dependency('mid'), install : true)\n");
    write("app/src/main.c", midApp);
    for (const char* opaque : {"false", "true"}) {
        write("app/jolt.build", std::string("task app {\n  use rule.meson {\n    opaque   = ") + opaque + "\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n  requires = [mid]\n}\n");
        auto r = run({"app"});
        EXPECT_EQ(r.exit_code, 0) << opaque << errors(r) << printed;
    }
}

TEST_F(MesonNativeTest, CMAKE001_S35_AProjectLinksASharedLibraryThatNeedsAnotherPackages) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeLowAndMid(ws, true);
    write("app/src/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(app C)\nfind_package(mid REQUIRED)\nadd_executable(app main.c)\n"
                                    "target_link_libraries(app mid::mid)\ninstall(TARGETS app)\n");
    write("app/src/main.c", midApp);
    for (const char* opaque : {"false", "true"}) {
        write("app/jolt.build", std::string("task app {\n  use rule.cmake {\n    opaque   = ") + opaque + "\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n  requires = [mid]\n}\n");
        auto r = run({"app"});
        EXPECT_EQ(r.exit_code, 0) << opaque << errors(r) << printed;
    }
}

// The C library's libm, which Meson names by its path for the -lm of a
// pkg-config file, is the toolchain's (MESON-002 rule 7).
TEST_F(MesonNativeTest, MESON002_AnEdgeThatNamesTheCLibrarysLibmByItsPath) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeLowAndMid(ws, false);
    write("app/src/meson.build", "project('app', 'c')\nexecutable('app', 'main.c', dependencies : dependency('mid', static : true), install : true)\n");
    write("app/src/main.c", midApp);
    write("app/jolt.build", "task app {\n  use rule.meson {\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n  requires = [mid]\n}\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jolt::ident::Output({out("app/meson/install/bin/app")}));
}

// A dependency's program that an edge runs, whose shared libraries are in its
// own install tree and in another dependency's (CMAKE-002 rule 6).
namespace {

void writeGenerator(const std::string& ws, const std::string& more) {
    WriteFile(Join(ws, "third_party/words/jolt.build"), "task words {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.shared = true\n  cmake.libs   = [\"words\"]\n}\n");
    WriteFile(Join(ws, "third_party/words/src/CMakeLists.txt"), "cmake_minimum_required(VERSION 3.20)\nproject(words C)\nadd_library(words words.c)\n"
                                                                "install(TARGETS words EXPORT wordsTargets)\n"
                                                                "install(EXPORT wordsTargets NAMESPACE words:: FILE wordsConfig.cmake DESTINATION lib/cmake/words)\n");
    WriteFile(Join(ws, "third_party/words/src/words.c"), "const char* words(void) { return \"int answer(void) { return 42; }\\n\"; }\n");
    WriteFile(Join(ws, "third_party/gen/jolt.build"),
              "task gen {\n  use rule.cmake\n  requires       = [words]\n  cmake.srcdir   = \"src\"\n  cmake.shared   = true\n  cmake.libs     = [\"text\"]\n"
              "  cmake.programs = [\"gen\"]\n  cmake.options  = [\"CMAKE_INSTALL_RPATH=$ORIGIN/../lib" + more + "\"]\n}\n");
    WriteFile(Join(ws, "third_party/gen/src/CMakeLists.txt"), "cmake_minimum_required(VERSION 3.20)\nproject(gen C)\nfind_package(words REQUIRED)\nadd_library(text text.c)\n"
                                                              "target_link_libraries(text PRIVATE words::words)\nadd_executable(gen gen.c)\ntarget_link_libraries(gen PRIVATE text)\n"
                                                              "install(TARGETS text gen EXPORT genTargets)\n"
                                                              "install(EXPORT genTargets NAMESPACE gen:: FILE genConfig.cmake DESTINATION lib/cmake/gen)\n");
    WriteFile(Join(ws, "third_party/gen/src/text.c"), "const char* words(void);\nconst char* text(void) { return words(); }\n");
    WriteFile(Join(ws, "third_party/gen/src/gen.c"), "#include <stdio.h>\nconst char* text(void);\nint main(int argc, char** argv) {\n  FILE* f = argc > 1 ? fopen(argv[1], \"w\") : 0;\n"
                                                     "  if (!f) return 1;\n  fputs(text(), f);\n  return fclose(f);\n}\n");
}

}  // namespace

TEST_F(MesonNativeTest, CMAKE002_S18_AnEdgeRunsADependencysProgramWithItsSharedLibraries) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeGenerator(ws, ":$ORIGIN/../../../../words/cmake/install/lib");
    write("app/jolt.build", "task app {\n  requires = [gen]\n  use rule.cmake {\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n}\n");
    write("app/src/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(app C)\nfind_package(gen REQUIRED)\n"
                                    "add_custom_command(OUTPUT a.c COMMAND gen::gen a.c DEPENDS gen::gen)\nadd_executable(app main.c a.c)\ninstall(TARGETS app)\n");
    write("app/src/main.c", "int answer(void);\nint main(void) { return answer() - 42; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The edge reads the libraries, so that it runs again when one changes;
    // the others don't.
    auto reads = [&](const jolt::dsl::DeclaredJob& j, const std::string& lib) {
        return std::any_of(j.inputs.begin(), j.inputs.end(), [&](const auto& in) { return in.text.ends_with("/" + lib); });
    };
    const InstanceInfo* i = instance(r, "app@linux-amd64-gcc");
    ASSERT_TRUE(i);
    bool found = false;
    for (const auto& j : i->jobs) {
        if (j.kind != "cmake.edge") continue;
        const bool runs = j.outputs.front() == "build/a.c";
        found |= runs;
        EXPECT_EQ(reads(j, "libtext.so"), runs) << j.id;
        EXPECT_EQ(reads(j, "libwords.so"), runs) << j.id;
    }
    EXPECT_TRUE(found) << printed;
}

TEST_F(MesonNativeTest, CMAKE002_AnEdgeRunsAProgramOfTheProjectWithADependencysSharedLibraries) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeGenerator(ws, "");
    // own is linked with a library of the project, which words is in.
    write("app/jolt.build", "task app {\n  requires = [words]\n  use rule.cmake {\n    srcdir   = \"src\"\n    programs = [\"app\"]\n  }\n}\n");
    write("app/src/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(app C)\nfind_package(words REQUIRED)\nadd_library(text SHARED text.c)\n"
                                    "target_link_libraries(text PRIVATE words::words)\nadd_executable(own gen.c)\ntarget_link_libraries(own PRIVATE text)\n"
                                    "add_custom_command(OUTPUT a.c COMMAND own a.c DEPENDS own)\nadd_executable(app main.c a.c)\ninstall(TARGETS app)\n");
    for (const char* f : {"text.c", "gen.c"}) write(std::string("app/src/") + f, ReadFile(Join(ws, std::string("third_party/gen/src/") + f)));
    write("app/src/main.c", "int answer(void);\nint main(void) { return answer() - 42; }\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

TEST_F(MesonNativeTest, MESON002_AnEdgeRunsADependencysProgramWithItsSharedLibraries) {
    if (!jolt::testing::OnPath("cmake")) GTEST_SKIP() << "cmake isn't on PATH";
    writeGenerator(ws, ":$ORIGIN/../../../../words/cmake/install/lib");
    write("app/jolt.build", "task app {\n  requires = [gen]\n  use rule.meson {\n    use host.cmake\n    srcdir   = \"src\"\n    programs = [\"app\"]\n"
                            "    options  = [\"gen=/jolt/deps/linux-amd64-gcc/gen/cmake/install/bin/gen\"]\n  }\n}\n");
    write("app/src/meson_options.txt", "option('gen', type : 'string')\n");
    write("app/src/meson.build", "project('app', 'c')\na = custom_target('a', output : 'a.c', command : [get_option('gen'), '@OUTPUT@'])\n"
                                 "executable('app', 'main.c', a, install : true)\n");
    write("app/src/main.c", "int answer(void);\nint main(void) { return answer() - 42; }\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// ---- srcdir from a job of the same task (MESON-001 rule 21, DSL-008): one
// task downloads pix's sources with rule.http.get and builds them with
// rule.meson.

namespace {

class MesonSameTaskTest : public MesonNativeTest {
protected:
    std::map<std::string, std::string> files;  // what the server serves, by URL path

    void SetUp() override {
        MesonNativeTest::SetUp();
        if (IsSkipped()) return;
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>([this](gopp::http::ResponseWriter& w, gopp::http::Request& r) {
            gopp::io::ReadAll(*r.Body);
            auto it = files.find(r.URL.Path.str());
            if (it == files.end()) {
                w.WriteHeader(404);
                return;
            }
            gopp::io::WriteString(w, it->second);
        }));
        // The sources come only from the download.
        RemoveAll(Join(ws, "third_party/pix/src"));
    }
    // Serves pix's sources as /pix-<version>.tar.gz, below pix-<version>/,
    // with pix_b returning b; returns the archive.
    std::string version(const std::string& v, int b) {
        const std::string top = "pix-" + v + "/";
        std::string data = TarGz({{top + "meson.build", pixMeson()},
                                  {top + "gen.py", "import sys\nopen(sys.argv[1], 'w').write('#define PIX_VERSION 1\\n')\n"},
                                  {top + "pix.h", "#pragma once\nint pix_a(void);\nint pix_b(void);\n"},
                                  {top + "a.c", "#include \"pix.h\"\n#include \"version.h\"\nint pix_a(void) { return PIX_VERSION; }\n"},
                                  {top + "b.c", std::format("#include \"pix.h\"\nint pix_b(void) {{ return {}; }}\n", b)}});
        files["/pix-" + v + ".tar.gz"] = data;
        return data;
    }
    // third_party/pix/jolt.build: src = use rule.http.get on that version,
    // then use rule.meson with srcdir and more of its use block.
    void task(const std::string& v, const std::string& archive, int strip = 1, const std::string& srcdir = "src.dir", const std::string& more = "") {
        write("third_party/pix/jolt.build", std::format("task pix {{\n  src = use rule.http.get {{\n    url     = \"{}/pix-{}.tar.gz\"\n"
                                                        "    sha256  = \"{}\"\n    extract = true\n    strip   = {}\n  }}\n"
                                                        "  use rule.meson {{\n    use host.python3\n    use host.rm\n{}    srcdir = {}\n"
                                                        "    libs   = [\"pix\"]\n  }}\n}}\n",
                                                        server->URL.str(), v, Sha256Hex(archive), strip, more, srcdir));
    }
    static const jolt::dsl::DeclaredJob* only(const std::vector<const jolt::dsl::DeclaredJob*>& jobs) { return jobs.size() == 1 ? jobs[0] : nullptr; }
};

}  // namespace

// MESON-001-S18: every meson job that reads the project's sources waits for
// the http job and reads its tree; the tree isn't copied into the task's
// artifacts; another version of the archive builds the project again.
TEST_F(MesonSameTaskTest, MESON001_S18_SrcdirIsADirectoryAJobOfTheSameTaskProduces) {
    task("1.0", version("1.0", 2));
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* http = only(DeclaredJobs(r, inst, "http"));
    ASSERT_TRUE(http);
    const auto* configure = only(DeclaredJobs(r, inst, "meson.configure"));
    const auto* install = only(DeclaredJobs(r, inst, "meson.install"));
    ASSERT_TRUE(configure && install);
    EXPECT_TRUE(ReadsOutputOf(*configure, *http));
    EXPECT_TRUE(ReadsOutputOf(*install, *http));
    std::size_t compiles = 0;
    for (const auto* e : DeclaredJobs(r, inst, "meson.edge")) {
        if (!e->outputs.front().ends_with(".c.o")) continue;
        ++compiles;
        EXPECT_TRUE(ReadsOutputOf(*e, *http)) << e->outputs.front();
    }
    EXPECT_EQ(compiles, 2u);
    // Every meson job ran after the http job.
    EXPECT_TRUE(RanBeforeAll(r, inst + " http pix-1.0.tar.gz", inst + " meson.")) << printed;
    // rule.meson doesn't copy the tree into its artifacts: they hold only
    // what the project installs. rule.http.get's own artifact download is
    // unaffected and holds the whole tree as it publishes it (MESON-001
    // rule 21, DOWNLOAD-001).
    for (const char* f : {"meson.build", "gen.py", "pix.h", "a.c", "b.c"}) EXPECT_TRUE(IsRegular(out(std::string("pix/download/tree/") + f))) << f;
    for (const auto& rel : WalkTree(out("pix"))) {
        if (rel.starts_with("download/")) continue;
        EXPECT_FALSE(rel.ends_with(".c")) << rel;
        EXPECT_EQ(rel.find("tree"), std::string::npos) << rel;
    }
    const std::string lib = readFile(out("pix/archive/install/lib/libpix.a"));
    ASSERT_FALSE(lib.empty());
    r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(RanJobs(r, inst).empty()) << printed;

    // Only the archive's url and sha256 change: the project is built again
    // from the new tree.
    task("1.1", version("1.1", 3));
    r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " http pix-1.1.tar.gz")) << printed;
    EXPECT_TRUE(ran(r, edge("libpix.a.p/b.c.o"))) << printed;
    EXPECT_TRUE(RanBeforeAll(r, inst + " http pix-1.1.tar.gz", inst + " meson.")) << printed;
    EXPECT_NE(readFile(out("pix/archive/install/lib/libpix.a")), lib);
}

// MESON-001 rule 21: also the opaque job, with a srcdir below the tree
// given with the path operator.
TEST_F(MesonSameTaskTest, MESON001_TheOpaqueJobReadsASrcdirBelowADirectoryOfTheSameTask) {
    task("1.0", version("1.0", 2), 0, "src.dir / \"pix-1.0\"", "    opaque = true\n");
    auto r = run({"pix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* http = only(DeclaredJobs(r, inst, "http"));
    const auto* meson = only(DeclaredJobs(r, inst, "meson"));
    ASSERT_TRUE(http && meson);
    EXPECT_TRUE(ReadsOutputOf(*meson, *http));
    EXPECT_TRUE(RanBefore(r, inst + " http pix-1.0.tar.gz", inst + " meson")) << printed;
    EXPECT_TRUE(Exists(out("pix/archive/install/lib/libpix.a")));
}

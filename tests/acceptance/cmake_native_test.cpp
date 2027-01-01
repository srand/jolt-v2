// End-to-end tests of rule.cmake's native mode, its default (CMAKE-002): a
// small CMake project, mini, built as one job per edge of its Ninja graph.
// They need cmake and ninja on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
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
)";

const char* miniBuild = R"(task mini {
  use rule.cmake
  cmake.srcdir = "src"
  cmake.libs   = ["mini"]
}
)";

const char* miniLists = R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_library(mini a.c b.c)
install(TARGETS mini ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
)";

const std::string inst = "mini@linux-amd64-gcc";

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// Every file below the roots, with its content and modification time; the
// toolchains a lookup discovers aside (ENGINE-009 rule 15).
std::map<std::string, std::string> snapshot(const std::vector<std::string>& roots) {
    std::map<std::string, std::string> out;
    for (const auto& root : roots) {
        for (const auto& rel : WalkTree(root)) {
            std::string p = Join(root, rel);
            if (IsRegular(p) && p.find("/toolchains/") == std::string::npos) out[p] = ReadFile(p) + "@" + std::to_string(ModTime(p));
        }
    }
    return out;
}

class CMakeNativeTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    int verbosity = 0;
    gopp::ptr<gopp::httptest::Server> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        JOLT_SKIP_LINUX_WORKSPACE();
        for (const char* p : {"cmake", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "cmake-native-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        useWorkspace(Join(base, "ws"), Join(base, "cache"));
        miniProject(ws);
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
        WriteFile(Join(root, rel), rel == "jolt.workspace" ? OfThisMachine(text) : text);
    }
    static void miniProject(const std::string& root) {
        writeIn(root, "jolt.workspace", workspaceText);
        writeIn(root, "build/rules/.keep", "");
        writeIn(root, "third_party/mini/jolt.build", miniBuild);
        writeIn(root, "third_party/mini/src/CMakeLists.txt", miniLists);
        writeIn(root, "third_party/mini/src/mini.h", "#pragma once\nint mini_a(void);\nint mini_b(void);\n");
        writeIn(root, "third_party/mini/src/a.c", "#include \"mini.h\"\nint mini_a(void) { return 1; }\n");
        writeIn(root, "third_party/mini/src/b.c", "#include \"mini.h\"\nint mini_b(void) { return 2; }\n");
    }

    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.verbosity = verbosity;
        o.print = [this](const std::string& s) { printed += s; };
        if (server) o.http.transport = server->Client().Transport;
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // Whether a job with this name ran: executed a command, or the import.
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
    static std::string edge(const std::string& label) { return inst + " cmake.edge " + label; }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    // The fingerprints of an instance's cmake.edge jobs, by their first output.
    static std::map<std::string, std::string> edgeFingerprints(const SessionResult& r) {
        std::map<std::string, std::string> out;
        const InstanceInfo* i = instance(r, inst);
        if (!i) return out;
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            if (i->jobs[k].kind == "cmake.edge") out[i->jobs[k].outputs.front()] = i->fingerprints[k];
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
    std::string latestLog() const {
        std::string id = readFile(Join(ws, ".jolt/log/latest"));
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
        return readFile(Join(ws, ".jolt/log", id, "jolt.log"));
    }

    // A custom command that runs python3 to generate gen.h, which a.c
    // includes, and the host program python3 with its standard library.
    bool pythonProject() {
        auto stdlib = jolt::ident::Output({"python3", "-c", "import sysconfig; print(sysconfig.get_paths()['stdlib'])"});
        if (!stdlib || stdlib->empty()) return false;
        std::string dir = *stdlib;
        while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r')) dir.pop_back();
        write("build/rules/hosts.rules", "host python3 {\n  dirs = [\"" + dir + "\"]\n}\n");
        write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_custom_command(OUTPUT gen.h COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/gen.py ${CMAKE_CURRENT_BINARY_DIR}/gen.h DEPENDS gen.py)
add_library(mini a.c b.c gen.h)
target_include_directories(mini PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
install(TARGETS mini ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
)");
        write("third_party/mini/src/gen.py", "import sys\nopen(sys.argv[1], 'w').write('#define MINI_A 1\\n')\n");
        write("third_party/mini/src/a.c", "#include \"mini.h\"\n#include \"gen.h\"\nint mini_a(void) { return MINI_A; }\n");
        return true;
    }

    std::pair<std::string, std::string> serve(const std::string& name, std::string body) {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>(
            [body](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, body); }));
        auto sum = gopp::sha256::Sum256(body);
        std::string hex;
        for (auto c : sum) hex += std::format("{:02x}", c);
        return {server->URL.str() + "/" + name, hex};
    }
    static std::string tarGzOf(const std::string& dir, const std::string& top) {
        namespace tar = gopp::tar;
        auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
        auto zw = gopp::gzip::NewWriter(buf);
        auto tw = tar::NewWriter(zw);
        for (const auto& rel : WalkTree(dir)) {
            if (!IsRegular(Join(dir, rel))) continue;
            std::string text = readFile(Join(dir, rel));
            tar::Header h;
            h.Name = gopp::string(top + "/" + rel);
            h.Typeflag = tar::TypeReg;
            h.Mode = 0644;
            h.Size = static_cast<gopp::int64>(text.size());
            EXPECT_FALSE(tw->WriteHeader(h));
            EXPECT_FALSE(gopp::io::WriteString(*tw, text).second);
        }
        EXPECT_FALSE(tw->Close());
        EXPECT_FALSE(zw->Close());
        return std::string(gopp::asStringView(buf->Bytes()));
    }
};

// Checks of rules that the scenarios don't cover, against the real cmake,
// ninja and compiler.
class CMakeNativeIntegrationTest : public CMakeNativeTest {};

}  // namespace

TEST_F(CMakeNativeTest, CMAKE002_S01_TheProjectIsBuiltAsOneJobPerEdge) {
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.configure build/")) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.import cmake.edges")) << printed;
    for (const char* label : {"CMakeFiles/mini.dir/a.c.o", "CMakeFiles/mini.dir/b.c.o", "libmini.a"}) EXPECT_TRUE(ran(r, edge(label))) << label << "\n" << printed;
    EXPECT_EQ(ranOfKind(r, "cmake.edge"), 3u) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.install install/")) << printed;
    // By default: no job of the primitive cmake.
    const InstanceInfo* i = instance(r, inst);
    ASSERT_TRUE(i);
    for (const auto& j : i->jobs) EXPECT_NE(j.kind, "cmake") << j.id;
    EXPECT_TRUE(Exists(out("mini/headers/install/include/mini.h")));
    EXPECT_EQ(tree(out("mini/archive")).size(), 1u);
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
}

// jolt inspect -v follows the cmake.import job with the cmake.edge jobs it
// created, from its result in the local cache, each marked as created by
// it; before it has run, with "(created when <it> runs)". At the debug
// level the cmake.install job, which reads the edges' outputs, has the
// build's fingerprint. No job runs, and the local cache doesn't change
// (ENGINE-009 rules 15, 16).
TEST_F(CMakeNativeTest, ENGINE009_S20_TheEdgeJobsOfRuleCmakesNativeModeAreShownFromTheCachedImportJob) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto before = InspectTask(o, "mini", InspectLevel::jobs);
    ASSERT_EQ(before.exit_code, 0) << (before.errors.empty() ? std::string() : before.errors.front());
    for (const auto& j : before.inspection->jobs) {
        EXPECT_NE(j.kind, "cmake.edge") << j.name;
        EXPECT_EQ(j.creates_when_run, j.kind == "cmake.import") << j.name;
    }
    auto built = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    std::string install;
    {
        const InstanceInfo* i = instance(built, inst);
        ASSERT_TRUE(i);
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            if (i->jobs[k].kind == "cmake.install") install = i->fingerprints[k];
        }
    }
    const auto snap = snapshot({cache, Join(ws, ".jolt")});
    auto r = InspectTask(o, "mini", InspectLevel::jobs);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? std::string() : r.errors.front());
    const auto& jobs = r.inspection->jobs;
    std::size_t at = jobs.size();
    for (std::size_t k = 0; k < jobs.size(); ++k) {
        if (jobs[k].kind == "cmake.import") at = k;
    }
    ASSERT_LT(at, jobs.size());
    EXPECT_EQ(jobs[at].name, inst + " cmake.import cmake.edges");
    EXPECT_FALSE(jobs[at].creates_when_run);
    std::vector<std::string> edges;
    for (std::size_t k = at + 1; k < jobs.size() && jobs[k].kind == "cmake.edge"; ++k) {
        EXPECT_EQ(jobs[k].created_by, std::optional<std::string>(jobs[at].name)) << jobs[k].name;
        edges.push_back(jobs[k].name);
    }
    EXPECT_EQ(edges.size(), 3u);
    for (const char* label : {"CMakeFiles/mini.dir/a.c.o", "CMakeFiles/mini.dir/b.c.o", "libmini.a"}) {
        EXPECT_NE(std::find(edges.begin(), edges.end(), edge(label)), edges.end()) << label;
    }
    auto d = InspectTask(o, "mini", InspectLevel::debug);
    ASSERT_EQ(d.exit_code, 0);
    bool seen = false;
    for (const auto& j : d.inspection->jobs) {
        if (j.kind != "cmake.install") continue;
        seen = true;
        ASSERT_TRUE(j.fingerprint) << j.name;
        EXPECT_EQ(*j.fingerprint, install);
        EXPECT_TRUE(j.cached);
    }
    EXPECT_TRUE(seen);
    EXPECT_EQ(snapshot({cache, Join(ws, ".jolt")}), snap);
}

TEST_F(CMakeNativeTest, CMAKE002_S02_AChangedSourceRecompilesOnlyItself) {
    ASSERT_EQ(run({"mini@linux-amd64-gcc"}).exit_code, 0) << printed;
    write("third_party/mini/src/a.c", "#include \"mini.h\"\nint mini_a(void) { return 3; }\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/a.c.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("libmini.a"))) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.install install/")) << printed;
    EXPECT_FALSE(ran(r, edge("CMakeFiles/mini.dir/b.c.o"))) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_S03_ConfiguringAgainKeepsUnchangedEdgesCached) {
    ASSERT_EQ(run({"mini@linux-amd64-gcc"}).exit_code, 0) << printed;
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.srcdir  = \"src\"\n  cmake.options = [\"MINI_UNUSED=1\"]\n  cmake.libs    = [\"mini\"]\n}\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " cmake.configure build/")) << printed;
    EXPECT_EQ(ranOfKind(r, "cmake.edge"), 0u) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_S04_AHeaderRecompilesOnlyTheSourcesThatReadIt) {
    write("third_party/mini/src/mini_a.h", "#define MINI_A 1\n");
    write("third_party/mini/src/a.c", "#include \"mini.h\"\n#include \"mini_a.h\"\nint mini_a(void) { return MINI_A; }\n");
    ASSERT_EQ(run({"mini@linux-amd64-gcc"}).exit_code, 0) << printed;
    write("third_party/mini/src/mini_a.h", "#define MINI_A 2\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/a.c.o"))) << printed;
    EXPECT_FALSE(ran(r, edge("CMakeFiles/mini.dir/b.c.o"))) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_S05_AFailingEdgeNamesTheJobAndTheEdge) {
    write("third_party/mini/src/b.c", "#include \"mini.h\"\nint mini_b(void) {\n  return 2 +;\n}\n");
    auto r = run({"mini@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(edge("CMakeFiles/mini.dir/b.c.o")), std::string::npos) << e;
    EXPECT_NE(e.find("Building C object CMakeFiles/mini.dir/b.c.o"), std::string::npos) << e;
    EXPECT_NE(printed.find("b.c:3"), std::string::npos) << printed;
    EXPECT_NE(latestLog().find("b.c:3"), std::string::npos);
}

TEST_F(CMakeNativeTest, CMAKE002_S06_ACustomCommandRunsADeclaredHostProgram) {
    if (!pythonProject()) GTEST_SKIP() << "python3 isn't on PATH";
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake { use host.python3 }\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("gen.h"))) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_AnEdgeReadsAFileThatConfigureReadToo) {
    // As LLVM's script that writes VCSRevision.h includes a module that its
    // CMakeLists.txt includes too.
    write("third_party/foo/jolt.build", "task foo {\n  use rule.cmake { srcdir = \"src\" }\n}\n");
    write("third_party/foo/src/CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.20)\nproject(foo NONE)\ninclude(both.cmake)\n"
          "add_custom_command(OUTPUT x.txt DEPENDS gen.cmake both.cmake COMMAND ${CMAKE_COMMAND} -DOUT=x.txt -P ${CMAKE_CURRENT_SOURCE_DIR}/gen.cmake)\n"
          "add_custom_target(x ALL DEPENDS x.txt)\ninstall(FILES ${CMAKE_CURRENT_BINARY_DIR}/x.txt DESTINATION share)\n");
    write("third_party/foo/src/both.cmake", "set(TEXT one)\n");
    write("third_party/foo/src/gen.cmake", "include(${CMAKE_CURRENT_LIST_DIR}/both.cmake)\nfile(WRITE ${OUT} ${TEXT})\n");
    auto r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("foo/cmake/install/share/x.txt")), "one");
    write("third_party/foo/src/both.cmake", "set(TEXT two)\n");
    r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("foo/cmake/install/share/x.txt")), "two");
}

TEST_F(CMakeNativeTest, CMAKE002_LinksThatACustomCommandMakesAreInTheArtifactOfWhatTheyName) {
    // As LLVM makes llvm-strip, a link to llvm-objcopy, and copies scripts
    // from directories of which the edges read no file.
    write("third_party/foo/jolt.build", "task foo {\n  use rule.cmake { srcdir = \"src\" }\n}\n");
    write("third_party/foo/src/CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.20)\nproject(foo C)\nset(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)\n"
          "add_subdirectory(tool)\nadd_subdirectory(script)\n");
    write("third_party/foo/src/tool/CMakeLists.txt",
          "add_executable(tool main.c)\n"
          "add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/bin/alias COMMAND ${CMAKE_COMMAND} -E create_symlink tool ${CMAKE_BINARY_DIR}/bin/alias DEPENDS tool)\n"
          "add_custom_target(alias ALL DEPENDS tool ${CMAKE_BINARY_DIR}/bin/alias)\n"
          "install(PROGRAMS ${CMAKE_BINARY_DIR}/bin/alias DESTINATION bin)\ninstall(TARGETS tool)\n");
    write("third_party/foo/src/tool/main.c", "int main(void) { return 0; }\n");
    write("third_party/foo/src/script/CMakeLists.txt",
          "add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/bin/script COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/script "
          "${CMAKE_BINARY_DIR}/bin/script DEPENDS script)\n"
          "add_custom_target(copied ALL DEPENDS ${CMAKE_BINARY_DIR}/bin/script)\ninstall(PROGRAMS ${CMAKE_BINARY_DIR}/bin/script DESTINATION bin)\n");
    write("third_party/foo/src/script/script", "text\n");
    auto r = run({"foo"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(out("foo/cmake/install/bin/script")), "text\n");
    auto [target, err] = gopp::os::Readlink(out("foo/cmake/install/bin/alias"));
    ASSERT_FALSE(err) << err.Error();
    EXPECT_EQ(target, "tool");
}

TEST_F(CMakeNativeTest, CMAKE002_S07_ACustomCommandThatRunsAProgramTheTaskDoesntGrantFails) {
    if (!pythonProject()) GTEST_SKIP() << "python3 isn't on PATH";
    auto r = run({"mini@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(edge("gen.h")), std::string::npos) << e;
    // The shell's message names the program it couldn't run. The path of
    // python3 that it tried needs the sandbox's report of an attempted
    // execution (SANDBOX-001), which it doesn't make yet.
    EXPECT_NE(printed.find("python3"), std::string::npos) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_S08_AnEdgeWithDyndepIsntSupportedYet) {
    write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.28)
project(mini CXX)
set(CMAKE_CXX_STANDARD 20)
add_library(mini)
target_sources(mini PUBLIC FILE_SET CXX_MODULES FILES m.cppm)
install(TARGETS mini ARCHIVE DESTINATION lib FILE_SET CXX_MODULES DESTINATION include)
)");
    write("third_party/mini/src/m.cppm", "export module m;\nexport int mini() { return 1; }\n");
    auto r = run({"mini@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " cmake.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("m.cppm.o"), std::string::npos) << e;
    EXPECT_NE(e.find("dyndep"), std::string::npos) << e;
}

TEST_F(CMakeNativeTest, CMAKE002_S09_AnEdgeNamingAnOutsidePathFailsTheImport) {
    write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_custom_command(OUTPUT data.h COMMAND cp /opt/tools/data.txt data.h)
add_library(mini a.c b.c data.h)
install(TARGETS mini ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
)");
    auto r = run({"mini@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " cmake.import"), std::string::npos) << e;
    EXPECT_NE(e.find("\"data.h\""), std::string::npos) << e;
    EXPECT_NE(e.find("/opt/tools/data.txt"), std::string::npos) << e;
}

TEST_F(CMakeNativeTest, CMAKE002_S10_TwoWorkspacesGiveTheSameJobsAndOutputs) {
    auto first = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto firstTree = tree(out("mini"));
    auto firstFps = edgeFingerprints(first);
    useWorkspace(Join(base, "elsewhere/other-ws"), Join(base, "other-cache"));
    miniProject(ws);
    std::string home(gopp::os::Getenv("HOME").view());
    std::string savedHome = home;
    gopp::os::Setenv("HOME", Join(base, "other-home"));
    auto second = run({"mini@linux-amd64-gcc"});
    gopp::os::Setenv("HOME", savedHome);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_EQ(firstFps.size(), 3u);
    EXPECT_EQ(edgeFingerprints(second), firstFps);
    auto secondTree = tree(out("mini"));
    ASSERT_EQ(firstTree.size(), secondTree.size());
    for (const auto& [path, text] : firstTree) {
        ASSERT_TRUE(secondTree.contains(path)) << path;
        EXPECT_TRUE(secondTree.at(path) == text) << path << " differs";
    }
}

#if defined(__APPLE__)
// The jobs' private directories have other names in each workspace, which
// nothing that they write tells.
TEST_F(CMakeNativeTest, CMAKE002_S17_TheJobsOfAProjectSeeItInPrivateDirectories) {
    auto project = [&] {
        miniProject(ws);
        write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.srcdir   = \"src\"\n  cmake.programs = [\"app\"]\n}\n");
        write("third_party/mini/src/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(mini C)\nadd_executable(app app.c)\n"
                                                     "target_compile_definitions(app PRIVATE DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/data\")\n"
                                                     "install(TARGETS app)\n");
        write("third_party/mini/src/app.c", "#include <stdio.h>\nint main(void) { puts(DATA_DIR); return 0; }\n");
    };
    project();
    auto first = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const auto firstTree = tree(out("mini"));
    const auto firstFps = edgeFingerprints(first);
    useWorkspace(Join(base, "elsewhere/other-ws"), Join(base, "other-cache"));
    project();
    auto second = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_FALSE(firstFps.empty());
    EXPECT_EQ(edgeFingerprints(second), firstFps);
    EXPECT_TRUE(tree(out("mini")) == firstTree);
    auto said = jolt::ident::Output({out("mini/cmake/install/bin/app")});
    ASSERT_TRUE(said);
    EXPECT_EQ(*said, "/private/tmp/jolt-job-000000000000/src/data\n");
}
#endif

TEST_F(CMakeNativeTest, CMAKE002_S11_ADownloadedSourceTreeIsBuiltAsEdges) {
    auto [url, sha] = serve("mini-1.0.tar.gz", tarGzOf(Join(ws, "third_party/mini/src"), "mini-1.0"));
    write("third_party/mini/jolt.build", "task mini_src {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha +
                                             "\"\n  http.strip  = 1\n}\n\ntask mini {\n  use rule.cmake\n  requires     = [mini_src]\n"
                                             "  cmake.srcdir = mini_src.download.dir\n  cmake.libs   = [\"mini\"]\n}\n");
    RemoveAll(Join(ws, "third_party/mini/src"));
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, inst);
    ASSERT_TRUE(i);
    const jolt::dsl::DeclaredJob* configure = nullptr;
    for (const auto& j : i->jobs) {
        if (j.kind == "cmake.configure") configure = &j;
    }
    ASSERT_TRUE(configure);
    ASSERT_EQ(configure->inputs.size(), 1u);
    EXPECT_EQ(configure->inputs[0].text, "tree/");
    EXPECT_TRUE(configure->inputs[0].producer.starts_with("mini_src@linux-amd64-gcc/")) << configure->inputs[0].producer;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/a.c.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/b.c.o"))) << printed;
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
}

// A source tree in a dependency's artifact is shown to the configure job and
// to each compile that reads all of it from the local cache, without a copy
// in each job's staging directory (SANDBOX-001 rule 16, ADR-0020): a copy
// per compile of a large project took tens of GB of ~/.cache/jolt/jobs while
// its jobs waited to run, and stayed there when the build was killed.
TEST_F(CMakeNativeTest, SANDBOX001_S17_ADownloadedSourceTreeIsShownToEachJobWithoutACopy) {
    if (OnMacOS) GTEST_SKIP() << "each job has a copy of its own there (SANDBOX-001 rule 17)";
    auto [url, sha] = serve("mini-1.0.tar.gz", tarGzOf(Join(ws, "third_party/mini/src"), "mini-1.0"));
    write("third_party/mini/jolt.build", "task mini_src {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha +
                                             "\"\n  http.strip  = 1\n}\n\ntask mini {\n  use rule.cmake\n  requires     = [mini_src]\n"
                                             "  cmake.srcdir = mini_src.download.dir\n  cmake.libs   = [\"mini\"]\n}\n");
    RemoveAll(Join(ws, "third_party/mini/src"));
    verbosity = 2;
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed.substr(0, 4000);
    std::string fp;
    for (const auto& i : r.instances) {
        if (i.name == "mini_src@linux-amd64-gcc" && !i.fingerprints.empty()) fp = i.fingerprints[0];
    }
    ASSERT_EQ(fp.size(), 64u);
    // What the jobs read: the cache's directory of the tree.
    const std::string shown = "\n  " + Join(cache, "artifacts", fp.substr(0, 2), fp, "files", "tree") + "\n";
    std::size_t views = 0;
    for (auto at = printed.find(shown); at != std::string::npos; at = printed.find(shown, at + 1)) ++views;
    EXPECT_GE(views, 3u) << printed.substr(0, 4000);  // configure, and the compiles of a.c and b.c
    // No job's staging directory held a copy of it.
    std::istringstream lines(printed);
    for (std::string line; std::getline(lines, line);) {
        EXPECT_FALSE(line.starts_with("  " + Join(cache, "jobs") + "/") && line.ends_with("/src")) << line;
    }
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
}

TEST_F(CMakeNativeTest, CMAKE002_S12_OnlyTheEdgesTheTargetsNeedAreImported) {
    write("third_party/mini/src/CMakeLists.txt", std::string(miniLists) + "add_executable(minitool EXCLUDE_FROM_ALL tool.c)\ntarget_link_libraries(minitool mini)\n");
    write("third_party/mini/src/tool.c", "int mini_a(void);\nint main(void) { return mini_a(); }\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GT(ranOfKind(r, "cmake.edge"), 0u);
    for (const auto& j : r.jobs) EXPECT_EQ(j.name.find("minitool"), std::string::npos) << j.name;
    for (const auto& j : instance(r, inst)->jobs) {
        for (const auto& o : j.outputs) EXPECT_EQ(o.find("minitool"), std::string::npos) << o;
    }
}

TEST_F(CMakeNativeTest, CMAKE002_S13_MsvcIsntSupported) {
    auto r = run({"mini@windows-amd64-msvc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"mini\""), std::string::npos) << e;
    EXPECT_NE(e.find("windows-amd64-msvc"), std::string::npos) << e;
    EXPECT_NE(e.find("msvc"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(CMakeNativeTest, CMAKE002_S14_ThereIsNoRuleCmakeNative) {
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake.native\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rule.cmake.native"), std::string::npos) << e;
    EXPECT_NE(e.find("third_party/mini/jolt.build:2:"), std::string::npos) << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(CMakeNativeIntegrationTest, CMAKE002_ASecondBuildRunsNoJob) {
    ASSERT_EQ(run({"mini@linux-amd64-gcc"}).exit_code, 0) << printed;
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
}

TEST_F(CMakeNativeIntegrationTest, CMAKE002_AnExecutableLinksTheInstalledLibrary) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [mini]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <stdio.h>\n#include <mini.h>\nint main(void) { printf(\"%d\\n\", mini_a() + mini_b()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app")}).value_or(""), "3\n");
}

namespace {

// A CMake project zlib that installs zlib.h, libz.a and its CMake package
// ZLIB, and mini, which finds it with find_package and includes zlib.h.
void zlibAndMini(const std::string& root) {
    auto write = [&](const std::string& rel, const std::string& text) {
        WriteFile(Join(root, rel), text);
    };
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
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  requires     = [zlib]\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
find_package(ZLIB REQUIRED)
add_library(mini a.c b.c)
target_link_libraries(mini ZLIB::ZLIB)
install(TARGETS mini ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
)");
    write("third_party/mini/src/a.c", "#include <zlib.h>\n#include \"mini.h\"\nconst char* mini_zlib(void) { return ZLIB_VERSION; }\nint mini_a(void) { return 1; }\n");
}

}  // namespace

TEST_F(CMakeNativeTest, CMAKE002_S15_AnEdgeThatReadsADependencysInstalledHeadersReadsThemFromItsArtifact) {
    zlibAndMini(ws);
    auto first = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(ran(first, inst + " cmake.import cmake.edges")) << printed;
    // The compile of a.c reads zlib's installed tree, and so waits for the
    // job of zlib that installs it.
    const InstanceInfo* i = instance(first, inst);
    ASSERT_TRUE(i);
    const jolt::dsl::DeclaredJob* a = nullptr;
    for (const auto& j : i->jobs) {
        if (j.kind == "cmake.edge" && j.outputs.front() == "build/CMakeFiles/mini.dir/a.c.o") a = &j;
    }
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
    EXPECT_TRUE(readsZlib) << printed;
    // Configure found it where every machine stages it.
    std::string command;
    for (const auto& seg : a->run.at(2).segments) command += seg.text;
    EXPECT_NE(command.find("/jolt/deps/linux-amd64-gcc/zlib/cmake/install/include"), std::string::npos) << command;
    auto firstFps = edgeFingerprints(first);

    // The same files in another workspace, with another cache and home.
    useWorkspace(Join(base, "srv/b/ws"), Join(base, "other-cache"));
    miniProject(ws);
    zlibAndMini(ws);
    std::string home(gopp::os::Getenv("HOME").view());
    std::string savedHome = home;
    gopp::os::Setenv("HOME", Join(base, "other-home"));
    auto second = run({"mini@linux-amd64-gcc"});
    gopp::os::Setenv("HOME", savedHome);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    ASSERT_TRUE(firstFps.contains("build/CMakeFiles/mini.dir/a.c.o"));
    EXPECT_EQ(edgeFingerprints(second), firstFps);
}

// jolt inspect -vv of a task whose dependency is built with rule.cmake's
// native mode: once the dependency's cmake.import job is in the local
// cache, the jobs that read its install tree have the build's fingerprints,
// and the task's own edge jobs are shown from its cached import job
// (ENGINE-009 rules 9, 15 and 16).
TEST_F(CMakeNativeTest, ENGINE009_ADependencysCachedImportJobGivesTheFingerprintsOfTheJobsThatReadItsInstallTree) {
    zlibAndMini(ws);
    auto built = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(built.exit_code, 0) << errors(built) << printed;
    const InstanceInfo* i = instance(built, inst);
    ASSERT_TRUE(i);
    ASSERT_EQ(i->jobs.size(), i->fingerprints.size());
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    const auto snap = snapshot({cache, Join(ws, ".jolt")});
    auto d = InspectTask(o, "mini", InspectLevel::debug);
    ASSERT_EQ(d.exit_code, 0) << (d.errors.empty() ? std::string() : d.errors.front());
    std::size_t edges = 0;
    for (const auto& j : d.inspection->jobs) {
        ASSERT_TRUE(j.fingerprint) << j.name << " waits for " << (j.waits_for.empty() ? std::string() : j.waits_for.front());
        EXPECT_TRUE(j.cached) << j.name;
        EXPECT_FALSE(j.creates_when_run) << j.name;
        if (j.kind == "cmake.edge") ++edges;
    }
    EXPECT_EQ(edges, 3u);
    // The build's fingerprints.
    for (const auto& j : d.inspection->jobs) {
        for (std::size_t k = 0; k < i->jobs.size(); ++k) {
            if (i->jobs[k].kind == j.kind && i->jobs[k].outputs == j.outputs) {
                EXPECT_EQ(i->fingerprints[k], *j.fingerprint) << j.name;
            }
        }
    }
    EXPECT_EQ(snapshot({cache, Join(ws, ".jolt")}), snap);
}

// CMake makes the links of a target with VERSION or SOVERSION in an edge
// of its own; it runs in the job that builds the target, so that the links
// and their target are in one artifact (CACHE-004 rule 3).
TEST_F(CMakeNativeTest, CMAKE002_S16_ATargetsVersionedLinksAreMadeInTheJobThatBuildsTheTarget) {
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.srcdir   = \"src\"\n  cmake.libs     = [\"mini\"]\n  cmake.programs = [\"minictl\"]\n"
          "  cmake.options  = [\"CMAKE_PLATFORM_NO_VERSIONED_SONAME=OFF\"]\n}\n");
    write("third_party/mini/src/CMakeLists.txt", std::string(miniLists) + R"(add_library(minishared SHARED shared.c)
set_target_properties(minishared PROPERTIES VERSION 1.2.3 SOVERSION 1)
add_executable(minictl ctl.c)
target_link_libraries(minictl minishared)
set_target_properties(minictl PROPERTIES VERSION 2.0)
install(TARGETS minishared minictl LIBRARY DESTINATION lib RUNTIME DESTINATION bin)
)");
    write("third_party/mini/src/shared.c", "int mini_shared(void) { return 7; }\n");
    write("third_party/mini/src/ctl.c", "int mini_shared(void);\nint main(void) { return mini_shared() == 7 ? 0 : 1; }\n");
    // macOS puts the version before the ending.
    const std::string full = OnMacOS ? "libminishared.1.2.3.dylib" : "libminishared.so.1.2.3", so = OnMacOS ? "libminishared.1.dylib" : "libminishared.so.1",
                      plain = SharedName("libminishared"), lib = "mini/cmake/install/lib/";
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, inst);
    ASSERT_TRUE(i);
    std::map<std::string, std::vector<std::string>> outputs;  // of each cmake.edge job, by its first output
    for (const auto& j : i->jobs) {
        if (j.kind == "cmake.edge") outputs[j.outputs.front()] = j.outputs;
    }
    ASSERT_TRUE(outputs.contains("build/minictl-2.0")) << printed;
    EXPECT_EQ(outputs["build/minictl-2.0"], (std::vector<std::string>{"build/minictl-2.0", "build/minictl"}));
    ASSERT_TRUE(outputs.contains("build/" + full)) << printed;
    EXPECT_EQ(outputs["build/" + full],
              (std::vector<std::string>{"build/" + full, "build/" + so, "build/" + plain}));
    for (const std::string& link : std::vector<std::string>{"build/minictl", "build/" + so, "build/" + plain}) EXPECT_FALSE(outputs.contains(link)) << link;
    EXPECT_TRUE(ran(r, edge("minictl-2.0"))) << printed;
    EXPECT_TRUE(ran(r, edge(full))) << printed;
    for (const std::string& link : std::vector<std::string>{"minictl", so, plain}) EXPECT_FALSE(ran(r, edge(link))) << link;
    // The installed links and their targets.
    EXPECT_EQ(Readlink(out("mini/cmake/install/bin/minictl")), "minictl-2.0");
    EXPECT_TRUE(IsRegular(out("mini/cmake/install/bin/minictl")));
    EXPECT_EQ(Readlink(out(lib + plain)), so);
    EXPECT_EQ(Readlink(out(lib + so)), full);
    EXPECT_TRUE(IsRegular(out(lib + full)));
    // Its install name isn't a path of the job that linked it.
    if (OnMacOS) {
        const std::string id = jolt::ident::Output({"/usr/bin/otool", "-D", out(lib + full)}).value_or("");
        EXPECT_NE(id.find("\n@rpath/" + so + "\n"), std::string::npos) << id;
    }
}

// ---- srcdir from a job of the same task (CMAKE-001 rule 23, DOWNLOAD-001
// rule 14, DSL-008): one task downloads mini's sources with rule.http.get
// and builds them with rule.cmake.

namespace {

class CMakeSameTaskTest : public CMakeNativeTest {
protected:
    std::map<std::string, std::string> files;  // what the server serves, by URL path

    void SetUp() override {
        CMakeNativeTest::SetUp();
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
        RemoveAll(Join(ws, "third_party/mini/src"));
    }
    // Serves mini's sources as /mini-<version>.tar.gz, below mini-<version>/,
    // with mini_b returning b; returns the archive.
    std::string version(const std::string& v, int b) {
        const std::string top = "mini-" + v + "/";
        std::string data = TarGz({{top + "CMakeLists.txt", miniLists},
                                  {top + "mini.h", "#pragma once\nint mini_a(void);\nint mini_b(void);\n"},
                                  {top + "a.c", "#include \"mini.h\"\nint mini_a(void) { return 1; }\n"},
                                  {top + "b.c", std::format("#include \"mini.h\"\nint mini_b(void) {{ return {}; }}\n", b)}});
        files["/mini-" + v + ".tar.gz"] = data;
        return data;
    }
    // third_party/mini/jolt.build: src = use rule.http.get on that version,
    // then use rule.cmake with srcdir and more of its use block.
    void task(const std::string& v, const std::string& archive, int strip = 1, const std::string& srcdir = "src.dir", const std::string& more = "") {
        write("third_party/mini/jolt.build", std::format("task mini {{\n  src = use rule.http.get {{\n    url     = \"{}/mini-{}.tar.gz\"\n"
                                                         "    sha256  = \"{}\"\n    extract = true\n    strip   = {}\n  }}\n"
                                                         "  use rule.cmake {{\n{}    srcdir = {}\n    libs   = [\"mini\"]\n  }}\n}}\n",
                                                         server->URL.str(), v, Sha256Hex(archive), strip, more, srcdir));
    }
    static const jolt::dsl::DeclaredJob* only(const std::vector<const jolt::dsl::DeclaredJob*>& jobs) { return jobs.size() == 1 ? jobs[0] : nullptr; }
};

}  // namespace

// DOWNLOAD-001-S22: the http job runs first, and the cmake job configures
// the project from the unpacked tree.
TEST_F(CMakeSameTaskTest, DOWNLOAD001_S22_ALaterRuleOfTheSameTaskReadsTheDownloadAsAResult) {
    task("1.0", version("1.0", 2));
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* http = only(DeclaredJobs(r, inst, "http"));
    const auto* configure = only(DeclaredJobs(r, inst, "cmake.configure"));
    ASSERT_TRUE(http && configure);
    // The configure job's source directory is the http job's unpacked tree.
    ASSERT_TRUE(ReadsOutputOf(*configure, *http));
    bool tree = false;
    for (const auto& in : configure->inputs) tree = tree || (in.producer == http->id && in.text == "tree/");
    EXPECT_TRUE(tree);
    EXPECT_TRUE(RanBefore(r, inst + " http mini-1.0.tar.gz", inst + " cmake.configure")) << printed;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/a.c.o"))) << printed;
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
    EXPECT_TRUE(Exists(out("mini/headers/install/include/mini.h")));
}

// CMAKE-001-S26: every cmake job that reads the project's sources waits for
// the http job and reads its tree; the tree isn't copied into the task's
// artifacts; another version of the archive builds the project again.
TEST_F(CMakeSameTaskTest, CMAKE001_S26_SrcdirIsADirectoryAJobOfTheSameTaskProduces) {
    task("1.0", version("1.0", 2));
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* http = only(DeclaredJobs(r, inst, "http"));
    ASSERT_TRUE(http);
    const auto* configure = only(DeclaredJobs(r, inst, "cmake.configure"));
    const auto* install = only(DeclaredJobs(r, inst, "cmake.install"));
    ASSERT_TRUE(configure && install);
    EXPECT_TRUE(ReadsOutputOf(*configure, *http));
    EXPECT_TRUE(ReadsOutputOf(*install, *http));
    std::size_t compiles = 0;
    for (const auto* e : DeclaredJobs(r, inst, "cmake.edge")) {
        if (!e->outputs.front().ends_with(".c.o")) continue;
        ++compiles;
        EXPECT_TRUE(ReadsOutputOf(*e, *http)) << e->outputs.front();
    }
    EXPECT_EQ(compiles, 2u);
    // Every cmake job ran after the http job.
    EXPECT_TRUE(RanBeforeAll(r, inst + " http mini-1.0.tar.gz", inst + " cmake.")) << printed;
    // rule.cmake doesn't copy the tree into its artifacts: they hold only
    // what the project installs. rule.http.get's own artifact download is
    // unaffected and holds the whole tree as it publishes it (CMAKE-001
    // rule 23, DOWNLOAD-001).
    for (const char* f : {"CMakeLists.txt", "mini.h", "a.c", "b.c"}) EXPECT_TRUE(IsRegular(out(std::string("mini/download/tree/") + f))) << f;
    for (const auto& rel : WalkTree(out("mini"))) {
        if (rel.starts_with("download/")) continue;
        EXPECT_FALSE(rel.ends_with(".c")) << rel;
        EXPECT_EQ(rel.find("tree"), std::string::npos) << rel;
    }
    const std::string lib = readFile(out("mini/archive/install/lib/libmini.a"));
    ASSERT_FALSE(lib.empty());
    r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(RanJobs(r, inst).empty()) << printed;

    // Only the archive's url and sha256 change: the project is built again
    // from the new tree.
    task("1.1", version("1.1", 3));
    r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, inst + " http mini-1.1.tar.gz")) << printed;
    EXPECT_TRUE(ran(r, edge("CMakeFiles/mini.dir/b.c.o"))) << printed;
    EXPECT_TRUE(RanBeforeAll(r, inst + " http mini-1.1.tar.gz", inst + " cmake.")) << printed;
    EXPECT_NE(readFile(out("mini/archive/install/lib/libmini.a")), lib);
}

// CMAKE-001 rule 23: also the opaque job, with a srcdir below the tree
// given with the path operator.
TEST_F(CMakeSameTaskTest, CMAKE001_TheOpaqueJobReadsASrcdirBelowADirectoryOfTheSameTask) {
    task("1.0", version("1.0", 2), 0, "src.dir / \"mini-1.0\"", "    opaque = true\n");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* http = only(DeclaredJobs(r, inst, "http"));
    const auto* cmake = only(DeclaredJobs(r, inst, "cmake"));
    ASSERT_TRUE(http && cmake);
    EXPECT_TRUE(ReadsOutputOf(*cmake, *http));
    EXPECT_TRUE(RanBefore(r, inst + " http mini-1.0.tar.gz", inst + " cmake")) << printed;
    EXPECT_TRUE(Exists(out("mini/archive/install/lib/libmini.a")));
}

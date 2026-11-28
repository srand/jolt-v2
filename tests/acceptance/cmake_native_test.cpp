// End-to-end tests of rule.cmake's native mode, its default (CMAKE-002): a
// small CMake project, mini, built as one job per edge of its Ninja graph.
// They need cmake and ninja on the machine.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/archive/tar.hpp>
#include <gopp/bytes.hpp>
#include <gopp/compress/gzip.hpp>
#include <gopp/crypto/sha256.hpp>
#include <gopp/io.hpp>
#include <gopp/net/http/httptest.hpp>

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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

class CMakeNativeTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed;
    gopp::ptr<gopp::httptest::Server> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"cmake", "ninja"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!fs::exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("cmake-native-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        useWorkspace(base / "ws", base / "cache");
        miniProject(ws);
    }
    void TearDown() override {
        if (server) server->Close();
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
    static void miniProject(const fs::path& root) {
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
    static std::map<std::string, std::string> tree(const fs::path& dir) {
        std::map<std::string, std::string> out;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file()) out[fs::relative(it->path(), dir).generic_string()] = readFile(it->path());
        }
        return out;
    }
    fs::path out(const std::string& rel) const { return ws / ".jolt/out/linux-amd64-gcc" / rel; }
    std::string latestLog() const {
        std::string id = readFile(ws / ".jolt/log/latest");
        while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
        return readFile(ws / ".jolt/log" / id / "jolt.log");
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
    static std::string tarGzOf(const fs::path& dir, const std::string& top) {
        namespace tar = gopp::tar;
        auto buf = gopp::make_ptr<gopp::bytes::Buffer>();
        auto zw = gopp::gzip::NewWriter(buf);
        auto tw = tar::NewWriter(zw);
        for (const auto& entry : fs::recursive_directory_iterator(dir)) {
            if (!entry.is_regular_file()) continue;
            std::string text = readFile(entry.path());
            tar::Header h;
            h.Name = gopp::string(top + "/" + fs::relative(entry.path(), dir).generic_string());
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
    EXPECT_TRUE(fs::exists(out("mini/headers/install/include/mini.h")));
    EXPECT_EQ(tree(out("mini/archive")).size(), 1u);
    EXPECT_TRUE(fs::exists(out("mini/archive/install/lib/libmini.a")));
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
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n  cmake.hosts  = [\"python3\"]\n}\n");
    auto r = run({"mini@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("gen.h"))) << printed;
}

TEST_F(CMakeNativeTest, CMAKE002_S07_ACustomCommandThatRunsAnUndeclaredProgramFails) {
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
    useWorkspace(base / "elsewhere/other-ws", base / "other-cache");
    miniProject(ws);
    const char* home = std::getenv("HOME");
    std::string savedHome = home ? home : "";
    ::setenv("HOME", (base / "other-home").c_str(), 1);
    auto second = run({"mini@linux-amd64-gcc"});
    ::setenv("HOME", savedHome.c_str(), 1);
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

TEST_F(CMakeNativeTest, CMAKE002_S11_ADownloadedSourceTreeIsBuiltAsEdges) {
    auto [url, sha] = serve("mini-1.0.tar.gz", tarGzOf(ws / "third_party/mini/src", "mini-1.0"));
    write("third_party/mini/jolt.build", "task mini_src {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha +
                                             "\"\n  http.strip  = 1\n}\n\ntask mini {\n  use rule.cmake\n  requires     = [mini_src]\n"
                                             "  cmake.srcdir = mini_src.download.dir\n  cmake.libs   = [\"mini\"]\n}\n");
    fs::remove_all(ws / "third_party/mini/src");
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
    EXPECT_TRUE(fs::exists(out("mini/archive/install/lib/libmini.a")));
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
    EXPECT_TRUE(fs::exists(out("mini/archive/install/lib/libmini.a")));
}

TEST_F(CMakeNativeIntegrationTest, CMAKE002_AnExecutableLinksTheInstalledLibrary) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [mini]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <stdio.h>\n#include <mini.h>\nint main(void) { printf(\"%d\\n\", mini_a() + mini_b()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}).value_or(""), "3\n");
}

namespace {

// A CMake project zlib that installs zlib.h, libz.a and its CMake package
// ZLIB, and mini, which finds it with find_package and includes zlib.h.
void zlibAndMini(const fs::path& root) {
    auto write = [&](const std::string& rel, const std::string& text) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel, std::ios::binary) << text;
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
    useWorkspace(base / "srv/b/ws", base / "other-cache");
    miniProject(ws);
    zlibAndMini(ws);
    const char* home = std::getenv("HOME");
    std::string savedHome = home ? home : "";
    ::setenv("HOME", (base / "other-home").c_str(), 1);
    auto second = run({"mini@linux-amd64-gcc"});
    ::setenv("HOME", savedHome.c_str(), 1);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    ASSERT_TRUE(firstFps.contains("build/CMakeFiles/mini.dir/a.c.o"));
    EXPECT_EQ(edgeFingerprints(second), firstFps);
}

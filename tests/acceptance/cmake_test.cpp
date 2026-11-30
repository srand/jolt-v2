// End-to-end tests of rule.cmake (CMAKE-001): a small CMake project, mini,
// built and installed in one job (cmake.opaque = true) and used from C/C++
// tasks, other CMake projects and rules. They need cmake, ninja and make on
// the machine.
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

#include <algorithm>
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

const char* miniLists = R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
set(MINI_GREETING "hello" CACHE STRING "what mini says")
add_library(mini mini.c)
target_compile_definitions(mini PRIVATE MINI_GREETING="${MINI_GREETING}")
target_include_directories(mini PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}> $<INSTALL_INTERFACE:include>)
add_executable(minitool tool.c)
target_link_libraries(minitool mini)
install(TARGETS mini minitool EXPORT miniTargets ARCHIVE DESTINATION lib LIBRARY DESTINATION lib RUNTIME DESTINATION bin)
install(FILES mini.h DESTINATION include)
install(EXPORT miniTargets FILE miniConfig.cmake DESTINATION lib/cmake/mini)
)";

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

class CMakeTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed;
    // Serves downloads (DOWNLOAD-001), if a test starts it.
    gopp::ptr<gopp::httptest::Server> server;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"cmake", "ninja", "make"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        // Which ninja and make run commands with, as in jolt.verify's
        // sandbox, which has only the sh that PATH finds.
        if (!fs::exists("/bin/sh")) GTEST_SKIP() << "there is no /bin/sh";
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("cmake-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        writeIn(root, "third_party/mini/jolt.build", R"(task mini {
  use rule.cmake
  cmake.opaque   = true
  cmake.srcdir   = "src"
  cmake.options  = ["MINI_GREETING=hi"]
  cmake.libs     = ["mini"]
  cmake.programs = ["minitool"]
}
)");
        writeIn(root, "third_party/mini/README.txt", "outside srcdir\n");
        writeIn(root, "third_party/mini/src/CMakeLists.txt", miniLists);
        writeIn(root, "third_party/mini/src/mini.h", "#pragma once\nconst char* mini_greeting(void);\n");
        writeIn(root, "third_party/mini/src/mini.c", "#include \"mini.h\"\nconst char* mini_greeting(void) { return MINI_GREETING; }\n");
        writeIn(root, "third_party/mini/src/tool.c",
                "#include <stdio.h>\n#include \"mini.h\"\n"
                "int main(int argc, char** argv) {\n"
                "  FILE* f = argc > 1 ? fopen(argv[1], \"w\") : stdout;\n"
                "  fprintf(f, \"%s\\n\", mini_greeting());\n"
                "  return 0;\n"
                "}\n");
    }

    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        if (server) o.http.transport = server->Client().Transport;
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // Serves body at /<name>, and returns its URL and SHA-256.
    std::pair<std::string, std::string> serve(const std::string& name, std::string body) {
        server = gopp::httptest::NewTLSServer(gopp::make_ptr<gopp::http::HandlerFunc>(
            [body](gopp::http::ResponseWriter& w, gopp::http::Request&) { gopp::io::WriteString(w, body); }));
        auto sum = gopp::sha256::Sum256(body);
        std::string hex;
        for (auto c : sum) hex += std::format("{:02x}", c);
        return {server->URL.str() + "/" + name, hex};
    }
    // A gzip-compressed tar of the files below dir, under top/.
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
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static const jolt::dsl::DeclaredJob* cmakeJob(const SessionResult& r, const std::string& name) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return nullptr;
        for (const auto& j : i->jobs) {
            if (j.kind == "cmake") return &j;
        }
        return nullptr;
    }
    static std::string fingerprintOf(const SessionResult& r, const std::string& name) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return {};
        for (std::size_t k = 0; k < i->jobs.size() && k < i->fingerprints.size(); ++k) {
            if (i->jobs[k].kind == "cmake") return i->fingerprints[k];
        }
        return {};
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
    // The files below a directory, with their contents.
    static std::map<std::string, std::string> tree(const fs::path& dir) {
        std::map<std::string, std::string> out;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file()) out[fs::relative(it->path(), dir).generic_string()] = readFile(it->path());
        }
        return out;
    }
    fs::path out(const std::string& rel) const { return ws / ".jolt/out/linux-amd64-gcc" / rel; }
};

// Checks of rules that the scenarios don't cover, against the real cmake,
// generators and linker.
class CMakeIntegrationTest : public CMakeTest {};

}  // namespace

// A builtin rule's path default "." is the task's recipe directory, not
// its <builtin> file (DSL-002).
TEST_F(CMakeTest, DSL002_S05_APathDefaultOfABuiltinRuleIsRelativeToTheTasksRecipeDirectory) {
    write("third_party/top/jolt.build", "task top {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.libs   = [\"mini\"]\n}\n");
    for (const char* f : {"CMakeLists.txt", "mini.h", "mini.c", "tool.c"}) {
        fs::copy_file(ws / "third_party/mini/src" / f, ws / "third_party/top" / f);
    }
    auto r = run({"top"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    bool archive = false;
    for (const auto& [path, text] : tree(out("top"))) {
        if (path.ends_with("install/lib/libmini.a")) archive = true;
    }
    EXPECT_TRUE(archive);
}

TEST_F(CMakeTest, CMAKE001_S01_TheInstalledTreeIsTheTasksArtifact) {
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    ASSERT_EQ(j->steps.size(), 4u);
    EXPECT_EQ(j->steps[0].first, "configure");
    EXPECT_EQ(j->steps[1].first, "build");
    EXPECT_EQ(j->steps[2].first, "install");
    auto files = tree(out("mini"));
    bool header = false, archive = false;
    for (const auto& [path, text] : files) {
        if (path.ends_with("install/include/mini.h")) header = true;
        if (path.ends_with("install/lib/libmini.a")) archive = true;
        // Nothing of the build directory.
        EXPECT_EQ(path.find("CMakeFiles"), std::string::npos) << path;
        EXPECT_EQ(path.find("CMakeCache"), std::string::npos) << path;
    }
    EXPECT_TRUE(header);
    EXPECT_TRUE(archive);
}

TEST_F(CMakeTest, CMAKE001_S02_ACxxExecutableCompilesAndLinksAgainstACMakeLibrary) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [mini]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <stdio.h>\n#include <mini.h>\nint main(void) { printf(\"%s\\n\", mini_greeting()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}).value_or(""), "hi\n");
}

TEST_F(CMakeTest, CMAKE001_S03_TheProjectIsBuiltWithTheToolchainAndTheGivenSettings) {
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.opaque     = true\n  cmake.srcdir     = \"src\"\n  cmake.build_type = \"Debug\"\n  cmake.options    = [\"MINI_GREETING=hi\"]\n  cmake.libs       = [\"mini\"]\n}\n");
    auto r = run({"mini"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    std::string a = args(*j);
    for (const char* want : {"-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_INSTALL_LIBDIR=lib", "-DBUILD_SHARED_LIBS=OFF", "-DCMAKE_C_COMPILER=<toolchain.cc>",
                             "-DCMAKE_CXX_COMPILER=<toolchain.cxx>", "-G Ninja", "-DCMAKE_MAKE_PROGRAM=<host.ninja>"}) {
        EXPECT_NE(a.find(want), std::string::npos) << want << " in " << a;
    }
    // The task's options come after every entry the rule sets.
    auto option = a.find("-DMINI_GREETING=hi");
    for (const char* rule : {"-DCMAKE_BUILD_TYPE", "-DCMAKE_C_COMPILER", "-DCMAKE_PLATFORM_NO_VERSIONED_SONAME"}) EXPECT_LT(a.find(rule), option) << a;
    EXPECT_EQ(j->hosts, (std::vector<std::string>{"cmake", "ninja"}));
}

TEST_F(CMakeTest, CMAKE001_S04_AToolchainSysrootIsPassed) {
    write("jolt.workspace", std::string(workspaceText) + "config sdk {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n  sysroot   = \"/\"\n}\n");
    auto r = run({"mini@sdk"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* j = cmakeJob(r, "mini@sdk");
    ASSERT_TRUE(j);
    EXPECT_NE(args(*j).find("-DCMAKE_SYSROOT=<toolchain.sysroot>"), std::string::npos) << args(*j);
}

TEST_F(CMakeTest, CMAKE001_S05_TheBuildUsesTheJobsCpusWhichDontChangeTheFingerprint) {
    auto fingerprint = [&] {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, "mini", InspectLevel::debug);
        EXPECT_TRUE(r.inspection) << (r.errors.empty() ? "" : r.errors[0]);
        return r.inspection && !r.inspection->jobs.empty() ? r.inspection->jobs[0].fingerprint.value_or("") : std::string();
    };
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n  resources cmake {\n    cpus = 8\n  }\n}\n");
    auto r = run({"mini"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->resources.cpus, 8);
    EXPECT_NE(args(*j).find("--parallel <cpus>"), std::string::npos) << args(*j);
    std::string eight = fingerprint();
    EXPECT_FALSE(eight.empty());
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n  resources cmake {\n    cpus = 2\n  }\n}\n");
    EXPECT_EQ(fingerprint(), eight);
}

TEST_F(CMakeTest, CMAKE001_S06_ACMakeDependencyIsFoundWithFindPackage) {
    write("third_party/user/jolt.build", "task user {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  requires     = [mini]\n  cmake.libs   = [\"user\"]\n}\n");
    write("third_party/user/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(user C)
find_package(mini CONFIG REQUIRED)
add_library(user user.c)
target_link_libraries(user mini)
install(TARGETS user ARCHIVE DESTINATION lib)
)");
    write("third_party/user/src/user.c", "#include <mini.h>\nconst char* user(void) { return mini_greeting(); }\n");
    auto r = run({"user"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = cmakeJob(r, "user@linux-amd64-gcc");
    ASSERT_TRUE(j);
    EXPECT_NE(args(*j).find("-DCMAKE_PREFIX_PATH=<install/>"), std::string::npos) << args(*j);
}

TEST_F(CMakeTest, CMAKE001_S07_AFileOutsideSrcdirDoesntRebuildTheProject) {
    ASSERT_EQ(run({"mini"}).exit_code, 0) << printed;
    write("third_party/mini/README.txt", "changed\n");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("succeeded mini"), std::string::npos) << printed;
}

TEST_F(CMakeTest, CMAKE001_S08_ADeclaredLibraryThatIsntInstalledFailsTheJob) {
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"zz\"]\n}\n");
    auto r = run({"mini"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("mini"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("install/lib/libzz.a"), std::string::npos) << errors(r);
    EXPECT_FALSE(fs::exists(out("mini")));
}

TEST_F(CMakeTest, CMAKE001_S09_AProjectThatDownloadsDuringConfigureFails) {
    write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
# What FetchContent does, without its retries: download, and show curl's
# log when that fails.
file(DOWNLOAD https://github.com/madler/zlib/archive/v1.3.1.tar.gz ${CMAKE_BINARY_DIR}/zlib.tar.gz STATUS status LOG log)
list(GET status 0 code)
if(NOT code EQUAL 0)
  message(FATAL_ERROR "download failed: ${status}\n${log}")
endif()
)");
    auto r = run({"mini"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("configure"), std::string::npos) << errors(r);
    EXPECT_NE(printed.find("github.com"), std::string::npos) << printed;
}

TEST_F(CMakeTest, CMAKE001_S10_AFailingStepNamesTheStepAndShowsCMakesOutput) {
    write("third_party/mini/src/CMakeLists.txt", "cmake_minimum_required(VERSION 3.20)\nproject(mini C)\nzlib_bogus()\n");
    auto r = run({"mini"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the configure step"), std::string::npos) << errors(r);
    EXPECT_NE(printed.find("CMakeLists.txt:3"), std::string::npos) << printed;
    EXPECT_NE(printed.find("zlib_bogus"), std::string::npos) << printed;
}

TEST_F(CMakeTest, CMAKE001_S11_TwoWorkspacesInstallByteIdenticalTrees) {
    auto first = run({"mini"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto firstTree = tree(out("mini"));
    std::string firstFp = fingerprintOf(first, "mini@linux-amd64-gcc");
    useWorkspace(base / "elsewhere/other-ws", base / "other-cache");
    miniProject(ws);
    auto second = run({"mini"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_FALSE(firstFp.empty());
    EXPECT_EQ(fingerprintOf(second, "mini@linux-amd64-gcc"), firstFp);
    auto secondTree = tree(out("mini"));
    ASSERT_EQ(firstTree.size(), secondTree.size());
    for (const auto& [path, text] : firstTree) {
        ASSERT_TRUE(secondTree.contains(path)) << path;
        EXPECT_TRUE(secondTree.at(path) == text) << path << " differs";
    }
}

TEST_F(CMakeTest, CMAKE001_S12_AnInstalledProgramIsUsedAsATool) {
    write("build/rules/greet.rules", R"(rule greet {
  tool minitool = task mini@exec
  job {
    outputs = ["greeting.txt"]
    run     = ["${minitool}", "${out}/greeting.txt"]
  }
  export greeting {
    files = outputs(".txt")
  }
}
)");
    write("check/jolt.build", "task check {\n  use rule.greet\n}\n");
    auto r = run({"check"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string greeting;
    for (const auto& [path, text] : tree(out("check"))) {
        if (path.ends_with("greeting.txt")) greeting = text;
    }
    EXPECT_EQ(greeting, "hi\n");
}

TEST_F(CMakeTest, CMAKE001_S13_AMissingCmakeFailsTheJob) {
    // A PATH with the toolchain but without cmake (jolt.workspace names no
    // Nix shell, so the client's own PATH finds host programs, DIST-005).
    fs::path bin = base / "bin";
    fs::create_directories(bin);
    for (const char* p : {"gcc", "g++", "ar", "ninja", "make"}) {
        if (auto f = jolt::testing::OnPath(p)) fs::create_symlink(fs::canonical(*f), bin / p);
    }
    const char* old = std::getenv("PATH");
    std::string saved = old ? old : "";
    ::setenv("PATH", bin.c_str(), 1);
    auto r = run({"mini"});
    ::setenv("PATH", saved.c_str(), 1);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"cmake\""), std::string::npos) << errors(r);
}

TEST_F(CMakeTest, CMAKE001_S14_MsvcIsntSupported) {
    auto r = run({"mini@windows-amd64-msvc"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"mini\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("windows-amd64-msvc"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("msvc"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.jobs.empty() || printed.find("succeeded") == std::string::npos);
}

TEST_F(CMakeTest, CMAKE001_S15_AChangedSourceBelowSrcdirRebuildsTheProject) {
    auto first = run({"mini"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    write("third_party/mini/src/mini.c", "#include \"mini.h\"\nconst char* mini_greeting(void) { return \"changed\"; }\n");
    auto second = run({"mini"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_NE(printed.find("succeeded mini"), std::string::npos) << printed;
    EXPECT_NE(fingerprintOf(second, "mini@linux-amd64-gcc"), fingerprintOf(first, "mini@linux-amd64-gcc"));
}

TEST_F(CMakeIntegrationTest, CMAKE001_TheUnixMakefilesGeneratorUsesMake) {
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.opaque    = true\n  cmake.srcdir    = \"src\"\n  cmake.generator = \"Unix Makefiles\"\n  cmake.libs      = [\"mini\"]\n}\n");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->hosts, (std::vector<std::string>{"cmake", "make"}));
}

TEST_F(CMakeIntegrationTest, CMAKE001_ASharedLibraryHasAnUnversionedSoname) {
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.shared = true\n  cmake.libs   = [\"mini\"]\n}\n");
    write("third_party/mini/src/CMakeLists.txt", std::string(miniLists) + "set_target_properties(mini PROPERTIES VERSION 1.2.3 SOVERSION 1)\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [mini]\n  cxx.sources = [\"main.c\"]\n}\n");
    write("app/main.c", "#include <stdio.h>\n#include <mini.h>\nint main(void) { printf(\"%s\\n\", mini_greeting()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    jolt::ident::OutputOptions o;
    o.unset = {"LD_LIBRARY_PATH"};
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}, o).value_or(""), "hello\n");
}

TEST_F(CMakeIntegrationTest, CMAKE001_ASrcdirWithoutCMakeListsIsAnError) {
    fs::remove(ws / "third_party/mini/src/CMakeLists.txt");
    auto r = run({"mini"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("has no CMakeLists.txt"), std::string::npos) << errors(r);
}

TEST_F(CMakeTest, CMAKE001_S16_ADownloadedSourceTreeIsBuilt) {
    auto [url, sha] = serve("mini-1.0.tar.gz", tarGzOf(ws / "third_party/mini/src", "mini-1.0"));
    write("third_party/mini/jolt.build", "task mini_src {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha +
                                             "\"\n  http.strip  = 1\n}\n\ntask mini {\n  use rule.cmake\n  cmake.opaque  = true\n  requires      = [mini_src]\n  cmake.srcdir  = mini_src.download.dir\n"
                                             "  cmake.options = [\"MINI_GREETING=hi\"]\n  cmake.libs    = [\"mini\"]\n}\n");
    fs::remove_all(ws / "third_party/mini/src");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    // The source directory is the staged tree of mini_src.
    EXPECT_NE(args(*j).find("-S <tree/>"), std::string::npos) << args(*j);
    const JobInfo* download = nullptr;
    const JobInfo* cmake = nullptr;
    for (const auto& x : r.jobs) {
        if (x.name == "mini_src@linux-amd64-gcc http mini-1.0.tar.gz" && x.kind == "job") download = &x;
        if (x.name.starts_with("mini@linux-amd64-gcc cmake") && x.kind == "job") cmake = &x;
    }
    ASSERT_TRUE(download && cmake) << printed;
    EXPECT_LT(download->finished, cmake->started);
    EXPECT_TRUE(fs::exists(out("mini/archive/install/lib/libmini.a")));
}

TEST_F(CMakeTest, CMAKE001_S17_ADownloadedTreeWithoutACMakeListsFailsTheJob) {
    write("other/README", "no project here\n");
    auto [url, sha] = serve("other.tar.gz", tarGzOf(ws / "other", "other"));
    write("third_party/mini/jolt.build", "task mini_src {\n  use rule.http.get\n  http.url    = \"" + url + "\"\n  http.sha256 = \"" + sha +
                                             "\"\n  http.strip  = 1\n}\n\ntask mini {\n  use rule.cmake\n  cmake.opaque = true\n  requires     = [mini_src]\n  cmake.srcdir = mini_src.download.dir\n}\n");
    auto r = run({"mini"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"mini@linux-amd64-gcc cmake", "\"tree/\"", "mini_src@linux-amd64-gcc", "CMakeLists.txt"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(CMakeTest, CMAKE001_S18_WithoutCmakeOpaqueRuleCmakeBuildsOneJobPerEdge) {
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(i);
    std::vector<std::string> kinds;
    for (const auto& j : i->jobs) {
        if (j.kind != "cmake.edge") kinds.push_back(j.kind);
    }
    EXPECT_EQ(kinds, (std::vector<std::string>{"cmake.configure", "cmake.import", "cmake.install"}));
    bool edge = false;
    for (const auto& j : r.jobs) edge = edge || (j.kind == "job" && j.name.starts_with("mini@linux-amd64-gcc cmake.edge "));
    EXPECT_TRUE(edge) << printed;
    EXPECT_FALSE(cmakeJob(r, "mini@linux-amd64-gcc"));
}

TEST_F(CMakeTest, CMAKE001_S19_CmakeOpaqueTrueSelectsTheSingleCmakeJob) {
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(i);
    ASSERT_EQ(i->jobs.size(), 1u);
    EXPECT_EQ(i->jobs[0].kind, "cmake");
    for (const auto& j : r.jobs) EXPECT_FALSE(j.name.starts_with("mini@linux-amd64-gcc cmake.")) << j.name;
}

TEST_F(CMakeTest, CMAKE001_S20_AnotherGeneratorThanNinjaNeedsCmakeOpaqueTrue) {
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake\n  cmake.opaque    = false\n  cmake.generator = \"Unix Makefiles\"\n  cmake.srcdir    = \"src\"\n  cmake.libs      = [\"mini\"]\n}\n");
    auto r = run({"mini"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"third_party/mini/jolt.build:4:", "\"mini\"", "cmake.generator", "cmake.opaque = true"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    // With cmake.opaque = false, generator Ninja is what it uses anyway.
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.generator = \"Ninja\"\n  cmake.srcdir    = \"src\"\n  cmake.libs      = [\"mini\"]\n}\n");
    EXPECT_EQ(run({"mini"}, /*jobs=*/false).exit_code, 0) << printed;
}

// The host programs the cmake primitive runs come first, then those the
// task's use block grants (DSL-015 rule 2, CMAKE-001).
TEST_F(CMakeTest, DSL015_S10_AHostProgramGrantedToAPrimitiveComesAfterThePrimitivesOwn) {
    // bash sorts before cmake, so a sorted list would put it first.
    write("build/rules/hosts.rules", "host python3\nhost bash\n");
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake {\n    use host.python3\n    use host.ninja\n    use host.bash\n  }\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->hosts, (std::vector<std::string>{"cmake", "ninja", "python3", "bash"}));
}

TEST_F(CMakeTest, CMAKE001_S21_ACustomCommandRunsADeclaredHostProgramInTheCmakeJob) {
    auto stdlib = jolt::ident::Output({"python3", "-c", "import sysconfig; print(sysconfig.get_paths()['stdlib'])"});
    if (!stdlib || stdlib->empty()) GTEST_SKIP() << "python3 isn't on PATH";
    std::string dir = *stdlib;
    while (!dir.empty() && (dir.back() == '\n' || dir.back() == '\r')) dir.pop_back();
    write("build/rules/hosts.rules", "host python3 {\n  dirs = [\"" + dir + "\"]\n}\n");
    write("third_party/mini/src/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(mini C)
add_custom_command(OUTPUT gen.h COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/gen.py ${CMAKE_CURRENT_BINARY_DIR}/gen.h DEPENDS gen.py)
add_library(mini mini.c gen.h)
target_include_directories(mini PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
install(TARGETS mini ARCHIVE DESTINATION lib)
install(FILES mini.h DESTINATION include)
)");
    write("third_party/mini/src/gen.py", "import sys\nopen(sys.argv[1], 'w').write('#define MINI_GREETING \"generated\"\\n')\n");
    write("third_party/mini/src/mini.c", "#include \"mini.h\"\n#include \"gen.h\"\nconst char* mini_greeting(void) { return MINI_GREETING; }\n");
    write("third_party/mini/jolt.build",
          "task mini {\n  use rule.cmake { use host.python3 }\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const auto* j = cmakeJob(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(j);
    EXPECT_NE(std::find(j->hosts.begin(), j->hosts.end(), "python3"), j->hosts.end());
    EXPECT_TRUE(fs::exists(out("mini/archive/install/lib/libmini.a")));
    // Without use host.python3, the custom command can't run python3.
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  cmake.opaque = true\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    EXPECT_EQ(run({"mini"}).exit_code, 1) << printed;
}

// ---- the path operator / (DSL-002) and the install result (CMAKE-001)

namespace {

// A recipe with blake3, which builds the project in c/ of blake3_src's
// download with rule.cmake, srcdir_line being its line 6, and blake3_src.
std::string blake3Recipe(const std::string& url, const std::string& sha, const std::string& srcdir_line, bool opaque = false) {
    return std::string("task blake3 {\n  use rule.cmake") + (opaque ? " { opaque = true }" : "") + "\n  requires   = [blake3_src]\n  cmake.libs = [\"mini\"]\n" +
           "  # line 5\n" + srcdir_line + "\n}\n\ntask blake3_src {\n  use rule.http.get\n  http.url    = \"" +
           url + "\"\n  http.sha256 = \"" + sha + "\"\n  http.strip  = 1\n}\n";
}

}  // namespace

TEST_F(CMakeTest, DSL002_S06_ASubdirectoryOfADependencysArtifactIsNamedWithSlash) {
    // The download's tree holds mini's project in c/.
    fs::create_directories(ws / "pkg");
    fs::rename(ws / "third_party/mini/src", ws / "pkg/c");
    auto [url, sha] = serve("blake3-1.0.tar.gz", tarGzOf(ws / "pkg", "blake3-1.0"));
    fs::remove_all(ws / "pkg");
    write("blake3/jolt.build", blake3Recipe(url, sha, "  cmake.srcdir = blake3_src.download.dir / \"c\""));
    auto r = run({"blake3"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const InstanceInfo* i = instance(r, "blake3@linux-amd64-gcc");
    ASSERT_TRUE(i);
    const jolt::dsl::DeclaredJob* configure = nullptr;
    for (const auto& j : i->jobs) {
        if (j.kind == "cmake.configure") configure = &j;
    }
    ASSERT_TRUE(configure);
    // Its source directory is c/ of blake3_src's download artifact, which it reads.
    const auto& srcdir = configure->fields.at("srcdir");
    EXPECT_TRUE(srcdir.producer.starts_with("blake3_src@linux-amd64-gcc/")) << srcdir.producer;
    EXPECT_EQ(srcdir.text, "tree/c/");
    EXPECT_NE(std::find(configure->inputs.begin(), configure->inputs.end(), srcdir), configure->inputs.end());
    EXPECT_TRUE(fs::exists(out("blake3/archive/install/lib/libmini.a")));
}

TEST_F(CMakeTest, DSL002_S07_ADotDotPartOnTheRightOfSlashIsAnEvaluationError) {
    write("blake3/jolt.build", blake3Recipe("https://example.invalid/b.tar.gz", std::string(64, '0'), "  cmake.srcdir = blake3_src.download.dir / \"../c\""));
    auto r = run({"blake3"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"\"..\"", "blake3/jolt.build:6"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(CMakeTest, DSL002_S08_APathOnTheRightOfSlashIsAnEvaluationError) {
    write("blake3/jolt.build",
          blake3Recipe("https://example.invalid/b.tar.gz", std::string(64, '0'), "  cmake.srcdir = blake3_src.download.dir / blake3_src.download.dir"));
    auto r = run({"blake3"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"expected string, found path", "blake3/jolt.build:6"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(CMakeTest, DSL002_S09_ASubdirectoryTheArtifactDoesntHaveFailsTheJobThatReadsIt) {
    fs::create_directories(ws / "pkg");
    fs::rename(ws / "third_party/mini/src", ws / "pkg/c");
    auto [url, sha] = serve("blake3-1.0.tar.gz", tarGzOf(ws / "pkg", "blake3-1.0"));
    for (bool opaque : {false, true}) {
        write("blake3/jolt.build", blake3Recipe(url, sha, "  cmake.srcdir = blake3_src.download.dir / \"cc\"", opaque));
        auto r = run({"blake3"});
        EXPECT_EQ(r.exit_code, 1);
        std::string e = errors(r);
        const char* job = opaque ? "blake3@linux-amd64-gcc cmake" : "blake3@linux-amd64-gcc cmake.configure";
        for (const char* s : {job, "\"tree/cc/\"", "\"blake3_src\"", "\"download\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

TEST_F(CMakeTest, CMAKE001_S22_ATaskExportsAnIncludeDirectoryInsideItsInstallTree) {
    write("third_party/eigen/jolt.build", R"(task eigen {
  r = use rule.cmake
  export headers { incpaths = [r.install / "include/eigen3"] }
}
)");
    write("third_party/eigen/CMakeLists.txt",
          "cmake_minimum_required(VERSION 3.20)\nproject(eigen NONE)\ninstall(FILES Dense DESTINATION include/eigen3/Eigen)\n");
    write("third_party/eigen/Dense", "#pragma once\ninline int eigen_answer() { return 42; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [eigen]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <Eigen/Dense>\n#include <cstdio>\nint main() { std::printf(\"%d\\n\", eigen_answer()); return 0; }\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jolt::ident::Output({out("app/bin/app").string()}).value_or(""), "42\n");
    // The compile names eigen's install/include/eigen3, a path into eigen's artifact.
    const InstanceInfo* i = instance(r, "app@linux-amd64-gcc");
    ASSERT_TRUE(i);
    bool found = false;
    for (const auto& j : i->jobs) {
        for (const auto& a : j.run) {
            for (const auto& s : a.segments) {
                found = found || (s.kind == jolt::dsl::Segment::Kind::path && s.text == "install/include/eigen3" && s.producer.starts_with("eigen@"));
            }
        }
    }
    EXPECT_TRUE(found) << printed;
}

// Without an assigned result, install is provided into the family as
// cmake.install, which the task's later use lines read (CMAKE-001, DSL-008).
TEST_F(CMakeTest, CMAKE001_WithoutAResultInstallIsCmakeInstall) {
    write("build/rules/probe.rules", R"(rule probe {
  param tree: path from cmake.install
  job {
    inputs  = [tree / "include/mini.h"]
    outputs = ["probe.txt"]
    run     = ["probe", tree / "include"]
  }
}
)");
    write("third_party/mini/jolt.build", "task mini {\n  use rule.cmake\n  use rule.probe\n  cmake.srcdir = \"src\"\n  cmake.libs   = [\"mini\"]\n}\n");
    auto r = run({"mini"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "mini@linux-amd64-gcc");
    ASSERT_TRUE(i);
    const jolt::dsl::DeclaredJob* install = nullptr;
    const jolt::dsl::DeclaredJob* probe = nullptr;
    for (const auto& j : i->jobs) {
        if (j.kind == "cmake.install") install = &j;
        if (j.run.size() == 2 && j.run[0].IsPlainString() && j.run[0].Plain() == "probe") probe = &j;
    }
    ASSERT_TRUE(install && probe);
    ASSERT_EQ(probe->inputs.size(), 1u);
    EXPECT_EQ(probe->inputs[0], jolt::dsl::Value::Generated(install->id, "install/include/mini.h"));
    ASSERT_EQ(probe->run[1].segments.size(), 1u);
    EXPECT_EQ(probe->run[1].segments[0], (jolt::dsl::Segment{jolt::dsl::Segment::Kind::path, "install/include", install->id}));
}

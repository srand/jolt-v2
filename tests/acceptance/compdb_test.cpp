// End-to-end tests of jolt compdb (IDE-002): the compilation database of
// the requested task instances and those they require, written without
// running their compiles, with the files its entries name outside the
// workspace placed below .jolt/compdb.
//
// The entries' arguments are checked by compiling them with -fsyntax-only:
// with the configuration's own driver, which the entry names, as clang and
// clangd aren't in shell.nix.
#include "cli/build.hpp"
#include "cli/clean.hpp"
#include "cli/main.hpp"
#include "engine/compdb.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;
namespace json = gopp::json;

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
config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
)";

// The protobuf runtime, as a static library described by its pkg-config
// module (PKGCONFIG-002).
const char* rulesText = "syslib protobuf { pkgconfig = \"protobuf\" }\n";

// IDE-002's Background.
const char* libBuild = R"(task lib {
  param debug: bool = false
  use rule.cxx.library
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["include/lib.h"]
  cxx.defines = debug ? ["DEBUG"] : []
  export headers { incpaths = ["include"] }
}
)";

const char* appBuild = R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp"]
}
)";

struct Entry {
    std::string directory, file, output;
    std::vector<std::string> arguments;
};

bool pkgconfigModule(const std::string& module) {
    std::string p(gopp::os::Getenv("PKG_CONFIG_PATH").view());
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t c = p.find(':', k);
        std::string dir = p.substr(k, c == std::string::npos ? std::string::npos : c - k);
        if (!dir.empty() && Exists(Join(dir, module + ".pc"))) return true;
        if (c == std::string::npos) break;
        k = c + 1;
    }
    return false;
}

class CompdbTest : public ::testing::Test {
protected:
    std::string ws, cache, printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "compdb-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/test.rules", rulesText);
        write("lib/jolt.build", libBuild);
        write("lib/include/lib.h", "#pragma once\nint a();\nint b();\n");
        write("lib/a.cpp", "#include \"lib.h\"\n#ifdef DEBUG\nint a() { return 2; }\n#else\nint a() { return 1; }\n#endif\n");
        write("lib/b.cpp", "#include \"lib.h\"\nint b() { return 2; }\n");
        write("app/jolt.build", appBuild);
        write("app/main.cpp", "#include <cstdio>\n#include \"lib.h\"\nint main() { std::printf(\"%d\\n\", a() + b()); }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionOptions options(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return o;
    }
    SessionResult compdb(std::vector<std::string> requests, std::string output = {}) {
        SessionOptions o = options(std::move(requests));
        o.compdb = std::move(output);
        return RunSession(o);
    }
    SessionResult build(std::vector<std::string> requests) { return RunSession(options(std::move(requests))); }

    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The database at path, as its entries.
    static std::vector<Entry> entries(const std::string& path) {
        json::Value v;
        std::string text = ReadFile(path);
        EXPECT_FALSE(json::Unmarshal(text, &v)) << text;
        std::vector<Entry> out;
        if (!v.IsArray()) {
            ADD_FAILURE() << "not an array: " << text;
            return out;
        }
        for (const auto& e : v.AsArray()) {
            Entry x;
            x.directory = e["directory"].AsString().str();
            x.file = e["file"].AsString().str();
            x.output = e["output"].AsString().str();
            for (const auto& a : e["arguments"].AsArray()) x.arguments.push_back(a.AsString().str());
            out.push_back(std::move(x));
        }
        return out;
    }
    static const Entry* entryFor(const std::vector<Entry>& es, const std::string& suffix) {
        for (const auto& e : es) {
            if (e.file.ends_with(suffix)) return &e;
        }
        return nullptr;
    }
    // The jobs that executed a command of a kind (ENGINE-003).
    static std::vector<std::string> ran(const SessionResult& r, const std::string& kind) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.state == State::succeeded && j.name.find(" " + kind + " ") != std::string::npos) out.push_back(j.name);
        }
        return out;
    }
    // Compiles the entry's command with -fsyntax-only, without its
    // dependency file, in its directory: what it prints if it fails, which
    // names a header it doesn't find.
    static std::optional<std::string> syntaxError(const Entry& e) {
        std::vector<std::string> argv;
        for (std::size_t k = 0; k < e.arguments.size(); ++k) {
            const std::string& a = e.arguments[k];
            if (a == "-MD") continue;
            if (a == "-MF" || a == "-MT" || a == "-MQ") {
                ++k;
                continue;
            }
            if (a == "-c") continue;
            // clang's options of rule 7, which gcc doesn't take: gcc's
            // -nostdinc drops its own directories as -nostdlibinc does.
            if (a.starts_with("--target=") && !e.arguments[0].ends_with("clang++") && !e.arguments[0].ends_with("clang")) continue;
            if (a == "-nostdlibinc" && !e.arguments[0].ends_with("clang++") && !e.arguments[0].ends_with("clang")) {
                argv.push_back("-nostdinc");
                continue;
            }
            if (a == "-o") {
                ++k;
                continue;
            }
            argv.push_back(a);
        }
        argv.push_back("-fsyntax-only");
        std::string failed;
        jolt::ident::OutputOptions o;
        o.dir = e.directory;
        o.failed_output = &failed;
        if (jolt::ident::Output(argv, o)) return std::nullopt;
        std::string cmd;
        for (const auto& a : argv) cmd += a + " ";
        return cmd + "\n" + failed;
    }
    static bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }
};

TEST_F(CompdbTest, IDE002_S01_TheDatabaseMergesTheRequestedTasksCompilesWithItsDependencies) {
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = Join(ws, "compile_commands.json");
    auto es = entries(db);
    ASSERT_EQ(es.size(), 3u) << ReadFile(db);
    EXPECT_EQ(es[0].file, Join(ws, "app/main.cpp"));
    EXPECT_EQ(es[1].file, Join(ws, "lib/a.cpp"));
    EXPECT_EQ(es[2].file, Join(ws, "lib/b.cpp"));
    EXPECT_EQ(es[0].directory, Join(ws, "app"));
    EXPECT_EQ(es[1].directory, Join(ws, "lib"));
    EXPECT_TRUE(has(es[0].arguments, "-I" + Join(ws, "lib/include"))) << ReadFile(db);
    // Every path is absolute; the object below .jolt/compdb.
    for (const auto& e : es) {
        EXPECT_TRUE(e.arguments.at(0).starts_with("/")) << e.arguments.at(0);
        EXPECT_TRUE(e.output.starts_with(Join(ws, ".jolt/compdb/linux-amd64-gcc/"))) << e.output;
        EXPECT_FALSE(IsRegular(e.output)) << e.output;
        EXPECT_EQ(syntaxError(e), std::nullopt);
    }
    EXPECT_TRUE(es[0].output.starts_with(Join(ws, ".jolt/compdb/linux-amd64-gcc/app/"))) << es[0].output;
    // No compile ran, nor anything else; nothing is in .jolt/out.
    EXPECT_TRUE(ran(r, "cxx.compile").empty());
    EXPECT_TRUE(ran(r, "cxx.link").empty());
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/app")));
    EXPECT_EQ(r.compdb_path, db);
    ASSERT_TRUE(r.compdb_entries);
    EXPECT_EQ(*r.compdb_entries, 3u);
    // The last line (rule 15).
    EXPECT_EQ(jolt::cli::CompdbLine(db, 3), std::format("wrote {}: 3 entries", db));
}

TEST_F(CompdbTest, IDE002_S11_OutputWritesTheDatabaseElsewhere) {
    MkdirAll(Join(ws, "build"));
    auto r = compdb({"app"}, "build/cc.json");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(entries(Join(ws, "build/cc.json")).size(), 3u);
    EXPECT_FALSE(Exists(Join(ws, "compile_commands.json")));
    EXPECT_EQ(r.compdb_path, Join(ws, "build/cc.json"));
}

TEST_F(CompdbTest, IDE002_S12_AnOutputPathWhoseDirectoryDoesntExistIsRefusedBeforeAnythingRuns) {
    auto r = compdb({"app"}, "missing/cc.json");
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("missing/cc.json"), std::string::npos) << errors(r);
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
    EXPECT_TRUE(r.jobs.empty());
    // A directory is refused too (rule 11).
    MkdirAll(Join(ws, "dir"));
    r = compdb({"app"}, "dir");
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("dir"), std::string::npos) << errors(r);
}

TEST_F(CompdbTest, IDE002_S14_ARequestWithoutCompilesWritesAnEmptyDatabaseAndWarns) {
    write("docs/jolt.build", R"(task docs {
  use rule.archive { dir = "files" }
}
)");
    write("docs/files/readme.txt", "docs\n");
    auto r = compdb({"docs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(Join(ws, "compile_commands.json")), "[]\n");
    std::string notes;
    for (const auto& n : r.notes) notes += n + "\n";
    EXPECT_NE(notes.find("warning: docs@linux-amd64-gcc"), std::string::npos) << notes;
    EXPECT_NE(notes.find("no C or C++ compiles"), std::string::npos) << notes;
    ASSERT_TRUE(r.compdb_entries);
    EXPECT_EQ(*r.compdb_entries, 0u);
}

TEST_F(CompdbTest, IDE002_S15_BuildLeavesTheDatabaseAloneAndCleanRemovesWhatItPlaced) {
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const std::string db = Join(ws, "compile_commands.json");
    const std::string before = ReadFile(db);
    ASSERT_TRUE(IsDir(Join(ws, ".jolt/compdb")));
    WriteFile(Join(ws, ".jolt/compdb/marker"), "x");
    r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ReadFile(db), before);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/compdb/marker")));
    // jolt clean with a request leaves it.
    gopp::bytes::Buffer out, err;
    jolt::cli::CleanOptions co;
    co.cache_dir = cache;
    co.requests = {"app"};
    EXPECT_EQ(jolt::cli::Clean(co, ws, out, err), 0) << err.String().str();
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/compdb/marker")));
    co.requests.clear();
    co.yes = true;
    EXPECT_EQ(jolt::cli::Clean(co, ws, out, err), 0) << err.String().str();
    EXPECT_FALSE(Exists(Join(ws, ".jolt/compdb")));
    EXPECT_EQ(ReadFile(db), before);
}

TEST_F(CompdbTest, IDE002_S12_CompdbNeverChangesJoltOut) {
    auto r = build({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const std::string program = Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app");
    ASSERT_TRUE(IsRegular(program));
    r = compdb({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(IsRegular(program));
    EXPECT_EQ(entries(Join(ws, "compile_commands.json")).size(), 2u);
}

TEST_F(CompdbTest, IDE002_S17_ASourceCompiledByTwoTaskInstancesHasAnEntryForEach) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib, lib { debug = true }]
  cxx.sources = ["main.cpp"]
}
)");
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto es = entries(Join(ws, "compile_commands.json"));
    std::vector<const Entry*> a;
    for (const auto& e : es) {
        if (e.file == Join(ws, "lib/a.cpp")) a.push_back(&e);
    }
    ASSERT_EQ(a.size(), 2u);
    EXPECT_FALSE(has(a[0]->arguments, "-DDEBUG"));
    EXPECT_TRUE(has(a[1]->arguments, "-DDEBUG"));
    EXPECT_NE(a[0]->output, a[1]->output);
    EXPECT_NE(a[1]->output.find("/lib+debug=true/"), std::string::npos) << a[1]->output;
}

TEST_F(CompdbTest, IDE002_S16_BuildOptionsThatDontApplyAreUsageErrors) {
    for (const char* option : {"--force", "--remote", "--keep-going"}) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main({"compdb", option, "app"}, ws, out, err);
        EXPECT_EQ(code, 2) << option;
        EXPECT_NE(err.String().str().find("unknown flag: " + std::string(option)), std::string::npos) << err.String().str();
    }
}

TEST_F(CompdbTest, IDE002_ARequestThatNamesAJobIsAUsageError) {
    auto r = compdb({"lib:a.cpp.o"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("lib:a.cpp.o"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.jobs.empty());
}

TEST_F(CompdbTest, IDE002_ABareCompdbRequestsTheDefaultTask) {
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    auto r = compdb({});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(entries(Join(ws, "compile_commands.json")).size(), 3u);
}

// S02 and S13: a dependency's generated headers.
class CompdbProtoTest : public CompdbTest {
protected:
    void SetUp() override {
        CompdbTest::SetUp();
        if (IsSkipped()) return;
        if (!OnPath("protoc")) GTEST_SKIP() << "protoc isn't on PATH (nix-shell provides it)";
        if (!pkgconfigModule("protobuf")) GTEST_SKIP() << "no pkg-config module protobuf on PKG_CONFIG_PATH (nix-shell provides it)";
        write("msgs/jolt.build", R"(task msgs {
  pb = use rule.protobuf.cxx { protos = ["msgs.proto"] }
  use rule.cxx.library { use pb }
  requires = [syslib.protobuf]
  export headers { incpaths += pb.incpaths }
}
)");
        write("msgs/msgs.proto", "syntax = \"proto3\";\npackage msgs;\nmessage Hello { string name = 1; }\n");
        write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib, msgs]
  cxx.sources = ["main.cpp"]
}
)");
        write("app/main.cpp", "#include \"lib.h\"\n#include \"msgs.pb.h\"\nint main() { msgs::Hello h; return a() + b(); }\n");
    }
};

TEST_F(CompdbProtoTest, IDE002_S02_ADependencysGeneratedHeadersArePlacedWhereTheEntriesNameThem) {
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The job that generates msgs.pb.h ran, and no compile.
    bool generated = false;
    for (const auto& j : r.jobs) {
        if (j.kind == "job" && j.state == State::succeeded && j.name.starts_with("msgs@") && j.name.find("cxx.compile") == std::string::npos) generated = true;
    }
    EXPECT_TRUE(generated) << printed;
    EXPECT_TRUE(ran(r, "cxx.compile").empty());
    const std::string placed = Join(ws, ".jolt/compdb/linux-amd64-gcc/msgs") + "/";
    auto es = entries(Join(ws, "compile_commands.json"));
    const Entry* main = entryFor(es, "app/main.cpp");
    ASSERT_NE(main, nullptr);
    std::string dir;
    for (const auto& a : main->arguments) {
        if (a.starts_with("-I" + placed)) dir = a.substr(2);
    }
    ASSERT_FALSE(dir.empty()) << ReadFile(Join(ws, "compile_commands.json"));
    EXPECT_TRUE(IsRegular(Join(dir, "msgs.pb.h"))) << dir;
    const Entry* pbcc = entryFor(es, "msgs.pb.cc");
    ASSERT_NE(pbcc, nullptr);
    EXPECT_TRUE(pbcc->file.starts_with(placed)) << pbcc->file;
    EXPECT_TRUE(IsRegular(pbcc->file)) << pbcc->file;
    for (const auto& e : es) EXPECT_EQ(syntaxError(e), std::nullopt);
}

TEST_F(CompdbProtoTest, IDE002_S13_AFailedJobLeavesTheEarlierDatabaseUnchanged) {
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = Join(ws, "compile_commands.json");
    const std::string before = ReadFile(db);
    WriteFile(Join(ws, ".jolt/compdb/marker"), "x");
    write("msgs/msgs.proto", "syntax = \"proto3\";\npackage msgs;\nmessage Hello { string name = 1 }\n");
    r = compdb({"app"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE((errors(r) + printed).find("msgs.proto"), std::string::npos) << errors(r) << printed;
    EXPECT_EQ(ReadFile(db), before);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/compdb/marker")));
    EXPECT_FALSE(r.compdb_entries);
}

// S10: C++20 modules, with clang.
TEST_F(CompdbTest, IDE002_S10_ModuleInterfacesAreCompiledForTheCompilesThatImportThem) {
    if (!OnPath("clang++") || !OnPath("clang-scan-deps")) GTEST_SKIP() << "clang++ or clang-scan-deps isn't on PATH";
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.modules = true
  cxx.sources = ["m.cppm", "a.cpp", "b.cpp"]
}
)");
    write("lib/m.cppm", "export module m;\nexport int m() { return 1; }\n");
    write("lib/a.cpp", "import m;\nint a() { return m(); }\n");
    write("lib/b.cpp", "int b() { return 2; }\n");
    auto r = compdb({"lib@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto compiles = ran(r, "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_NE(compiles[0].find("m.cppm"), std::string::npos) << compiles[0];
    auto es = entries(Join(ws, "compile_commands.json"));
    EXPECT_EQ(es.size(), 3u);
    const Entry* a = entryFor(es, "lib/a.cpp");
    ASSERT_NE(a, nullptr);
    const std::string placed = Join(ws, ".jolt/compdb/linux-amd64-clang/lib") + "/";
    std::string bmi;
    for (const auto& arg : a->arguments) {
        auto at = arg.find(placed);
        if (arg.starts_with("-fmodule-file=") && at != std::string::npos) bmi = arg.substr(at);
    }
    ASSERT_FALSE(bmi.empty()) << ReadFile(Join(ws, "compile_commands.json"));
    EXPECT_TRUE(IsRegular(bmi)) << bmi;
    for (const auto& e : es) EXPECT_EQ(e.file.find("scan"), std::string::npos);
    EXPECT_EQ(syntaxError(*a), std::nullopt);
}

// S03 and S04: the imported compiles of rule.cmake's and rule.meson's
// native modes (CMAKE-002, MESON-002), in a build directory assembled below
// .jolt/compdb.
class CompdbNativeTest : public CompdbTest {
protected:
    // Each entry's directory, which is the same for all; the files it
    // holds that the entries read.
    void checkBuildDirectory(const std::vector<Entry>& es, const std::string& task, const std::vector<std::string>& holds) {
        ASSERT_FALSE(es.empty());
        const std::string placed = Join(ws, ".jolt/compdb/linux-amd64-gcc", task) + "/";
        for (const auto& e : es) {
            EXPECT_EQ(e.directory, es[0].directory);
            EXPECT_TRUE(e.output.starts_with(placed)) << e.output;
            EXPECT_FALSE(IsRegular(e.output)) << e.output;
            EXPECT_EQ(syntaxError(e), std::nullopt);
        }
        EXPECT_TRUE(es[0].directory.starts_with(placed)) << es[0].directory;
        for (const auto& h : holds) EXPECT_TRUE(IsRegular(Join(es[0].directory, h))) << h << " in " << es[0].directory;
    }
    // The imported jobs of a kind that ran, whose first output ends with
    // suffix.
    static std::vector<std::string> ranEdges(const SessionResult& r, const std::string& kind, const std::string& suffix) {
        std::vector<std::string> out;
        for (const auto& n : ran(r, kind)) {
            if (n.ends_with(suffix)) out.push_back(n);
        }
        return out;
    }
};

TEST_F(CompdbNativeTest, IDE002_S03_ANativeModeCMakeProjectsCompilesAreEntriesInItsAssembledBuildDirectory) {
    for (const char* p : {"cmake", "ninja"}) {
        if (!OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    write("third_party/zlib/jolt.build", "task zlib {\n  use rule.cmake\n  cmake.srcdir = \".\"\n  cmake.libs   = [\"z\"]\n}\n");
    write("third_party/zlib/CMakeLists.txt", R"(cmake_minimum_required(VERSION 3.20)
project(z C)
configure_file(zconf.h.in zconf.h)
add_custom_command(OUTPUT gen.h COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/gen.h.in ${CMAKE_CURRENT_BINARY_DIR}/gen.h DEPENDS gen.h.in)
add_library(z deflate.c inflate.c gen.h)
target_include_directories(z PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
install(TARGETS z ARCHIVE DESTINATION lib)
install(FILES zlib.h DESTINATION include)
)");
    write("third_party/zlib/zconf.h.in", "#define Z_CONF 1\n");
    write("third_party/zlib/gen.h.in", "#define Z_GEN 2\n");
    write("third_party/zlib/zlib.h", "#pragma once\nint deflate(void);\nint inflate(void);\n");
    write("third_party/zlib/deflate.c", "#include \"zlib.h\"\n#include \"zconf.h\"\nint deflate(void) { return Z_CONF; }\n");
    write("third_party/zlib/inflate.c", "#include \"zlib.h\"\n#include \"zconf.h\"\n#include \"gen.h\"\nint inflate(void) { return Z_GEN; }\n");
    auto r = compdb({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The configure and import jobs ran, and the custom command whose
    // header a compile reads; no imported compile ran, nor the archive.
    EXPECT_FALSE(ran(r, "cmake.configure").empty()) << printed;
    EXPECT_FALSE(ran(r, "cmake.import").empty()) << printed;
    EXPECT_EQ(ranEdges(r, "cmake.edge", " gen.h").size(), 1u) << printed;
    EXPECT_TRUE(ranEdges(r, "cmake.edge", ".o").empty()) << printed;
    EXPECT_TRUE(ranEdges(r, "cmake.edge", ".a").empty()) << printed;
    EXPECT_TRUE(ran(r, "cmake.install").empty()) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    ASSERT_EQ(es.size(), 2u) << db;
    checkBuildDirectory(es, "zlib", {"zconf.h", "gen.h"});
    const Entry* d = entryFor(es, "deflate.c");
    ASSERT_NE(d, nullptr) << db;
    EXPECT_EQ(d->file, Join(ws, "third_party/zlib/deflate.c"));
    EXPECT_NE(entryFor(es, "inflate.c"), nullptr) << db;
    // The source directory's include directory is the workspace's.
    EXPECT_TRUE(has(d->arguments, "-I" + Join(ws, "third_party/zlib"))) << db;
}

TEST_F(CompdbNativeTest, IDE002_S04_ANativeModeMesonProjectsCompilesAreEntries) {
    for (const char* p : {"meson", "ninja", "python3"}) {
        if (!OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
    }
    // Meson's rule for static libraries runs rm (MESON-002).
    write("build/rules/hosts.rules", "host rm\n");
    write("third_party/pixman/jolt.build", "task pixman {\n  use rule.meson {\n    use host.rm\n    srcdir = \".\"\n    libs   = [\"pix\"]\n  }\n}\n");
    write("third_party/pixman/meson.build", R"(project('pix', 'c')
conf = configuration_data()
conf.set('PIX_VERSION', 3)
configure_file(output : 'config.h', configuration : conf)
library('pix', 'a.c', 'b.c', install : true)
install_headers('pix.h')
)");
    write("third_party/pixman/pix.h", "#pragma once\nint pix_a(void);\nint pix_b(void);\n");
    write("third_party/pixman/a.c", "#include \"pix.h\"\n#include \"config.h\"\nint pix_a(void) { return PIX_VERSION; }\n");
    write("third_party/pixman/b.c", "#include \"pix.h\"\nint pix_b(void) { return 2; }\n");
    auto r = compdb({"pixman"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranEdges(r, "meson.edge", ".o").empty()) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    ASSERT_EQ(es.size(), 2u) << db;
    checkBuildDirectory(es, "pixman", {"config.h"});
    const Entry* a = entryFor(es, "a.c");
    ASSERT_NE(a, nullptr) << db;
    EXPECT_EQ(a->file, Join(ws, "third_party/pixman/a.c"));
    EXPECT_NE(entryFor(es, "b.c"), nullptr) << db;
}

// Unit tests of the database's text and its writing (rules 5, 11).
TEST(IDE002, CompdbJsonIsClangsFormat) {
    EXPECT_EQ(CompdbJson({}), "[]\n");
    CompdbEntry e;
    e.directory = "/ws/app";
    e.file = "/ws/app/main.cpp";
    e.arguments = {"/usr/bin/g++", "-DX=\"a b\"", "-c", "/ws/app/main.cpp"};
    e.output = "/ws/.jolt/compdb/c/app/.out/main.cpp.o";
    EXPECT_EQ(CompdbJson({e}), "[\n  {\n    \"directory\": \"/ws/app\",\n    \"file\": \"/ws/app/main.cpp\",\n    \"arguments\": [\"/usr/bin/g++\", "
                               "\"-DX=\\\"a b\\\"\", \"-c\", \"/ws/app/main.cpp\"],\n    \"output\": \"/ws/.jolt/compdb/c/app/.out/main.cpp.o\"\n  }\n]\n");
    json::Value v;
    EXPECT_FALSE(json::Unmarshal(CompdbJson({e, e}), &v));
    EXPECT_EQ(v.size(), 2u);
}

TEST(IDE002, ReplaceFileReplacesItWhole) {
    const std::string dir = Join(TempDir(), "compdb-replace-" + std::to_string(gopp::os::Getpid()));
    MkdirAll(dir);
    const std::string f = Join(dir, "cc.json");
    WriteFile(f, "old");
    EXPECT_EQ(ReplaceFile(f, "new"), std::nullopt);
    EXPECT_EQ(ReadFile(f), "new");
    // Nothing else is left beside it.
    EXPECT_EQ(ReadDirNames(dir).size(), 1u);
    EXPECT_NE(CompdbOutputError("x/cc.json", Join(dir, "x/cc.json")), std::nullopt);
    EXPECT_NE(CompdbOutputError("d", dir), std::nullopt);
    EXPECT_EQ(CompdbOutputError("cc.json", f), std::nullopt);
    RemoveAll(dir);
}

}  // namespace

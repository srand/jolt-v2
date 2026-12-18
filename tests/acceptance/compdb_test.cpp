// End-to-end tests of jolt compdb (IDE-002): the compilation database of
// the requested task instances and those they require, written without
// running their compiles, with the files its entries name outside the
// workspace placed below .jolt/compdb.
//
// The entries' arguments are checked by running the driver each names with
// them and -fsyntax-only, as a tool that runs the entry's driver does
// (rule 7): each driver must accept its entry's arguments as they are.
#include "cli/build.hpp"
#include "cli/clean.hpp"
#include "cli/main.hpp"
#include "engine/compdb.hpp"
#include "engine/session.hpp"
#include "ident/fingerprint.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>
#include <variant>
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
    bool has_output = false;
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
            // A header source's entry has none (CXX-012 rule 4).
            if (e["output"].IsString()) x.output = e["output"].AsString().str();
            x.has_output = e["output"].IsString();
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
    // Runs the entry's driver with the entry's arguments, -fsyntax-only in
    // place of its outputs (-c and -o, and the dependency file -MD -MF
    // writes in the compile's temp directory, which isn't placed), in its
    // directory, as a tool that runs the driver does (IDE-002 rule 7, S18,
    // S19): what it prints if it fails, which names an option it refuses
    // or a header it doesn't find.
    static std::optional<std::string> syntaxError(const Entry& e) {
        std::vector<std::string> argv;
        for (std::size_t k = 0; k < e.arguments.size(); ++k) {
            const std::string& a = e.arguments[k];
            if (a == "-c" || a == "-MD") continue;
            if (a == "-MF" || a == "-MT" || a == "-MQ") {
                ++k;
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
        int code = jolt::cli::Main({"generate", "compdb", option, "app"}, ws, out, err);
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

// jolt generate compdb through the command line (CLI-002), with the local
// cache under the test's directory: CLI-002's Background, an app without
// lib.
class GenerateCompdbTest : public CompdbTest {
protected:
    void SetUp() override {
        CompdbTest::SetUp();
        if (IsSkipped()) return;
        write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "int main() { return 0; }\n");
    }
    // jolt <args> in the workspace, with $XDG_CACHE_HOME under the test's
    // directory, so that jolt clean removes its local cache only.
    int cli(std::vector<std::string> args, std::string* errOut = nullptr) {
        auto [saved, had] = gopp::os::LookupEnv("XDG_CACHE_HOME");
        gopp::os::Setenv("XDG_CACHE_HOME", Join(Dir(ws), "xdg-cache"));
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        if (had) gopp::os::Setenv("XDG_CACHE_HOME", saved);
        else gopp::os::Unsetenv("XDG_CACHE_HOME");
        if (errOut) *errOut = err.String().str();
        return code;
    }
};

TEST_F(GenerateCompdbTest, CLI002_S01_JoltGenerateCompdbWritesTheCompilationDatabaseAsJoltCompdbDid) {
    std::string err;
    ASSERT_EQ(cli({"generate", "compdb", "app"}, &err), 0) << err;
    const std::string db = Join(ws, "compile_commands.json");
    auto es = entries(db);
    ASSERT_EQ(es.size(), 1u) << ReadFile(db);
    EXPECT_EQ(es[0].file, Join(ws, "app/main.cpp"));
    // The last line printed names the database and its 1 entry.
    std::string last = err.substr(0, err.size() - (err.ends_with("\n") ? 1 : 0));
    last = last.substr(last.rfind('\n') == std::string::npos ? 0 : last.rfind('\n') + 1);
    EXPECT_EQ(last, std::format("wrote {}: 1 entry", db)) << err;
}

TEST_F(GenerateCompdbTest, CLI002_S08_JoltGenerateCompdbKeepsThePlacementDirectoryAndJoltCleanRemovesIt) {
    std::string err;
    ASSERT_EQ(cli({"generate", "compdb", "app"}, &err), 0) << err;
    const std::string db = Join(ws, "compile_commands.json");
    const std::string before = ReadFile(db);
    ASSERT_TRUE(IsDir(Join(ws, ".jolt/compdb")));
    ASSERT_EQ(cli({"clean", "--yes"}, &err), 0) << err;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/compdb")));
    EXPECT_EQ(ReadFile(db), before);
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

// Rule 12 (IDE-004-S16): -o in .jolt/compdb, where the VS Code extension
// writes the database. Emptying .jolt/compdb keeps it, the placed files are
// replaced around it, and the database is then replaced all at once.
TEST_F(CompdbProtoTest, IDE002_Rule12_EmptyingJoltCompdbKeepsTheDatabaseOutputNamesThere) {
    const std::string db = Join(ws, ".jolt/compdb/compile_commands.json");
    MkdirAll(Join(ws, ".jolt/compdb"));
    auto r = compdb({"app"}, ".jolt/compdb/compile_commands.json");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    ASSERT_EQ(r.compdb_path, db);
    const Entry* pbcc = nullptr;
    auto es = entries(db);
    pbcc = entryFor(es, "msgs.pb.cc");
    ASSERT_NE(pbcc, nullptr) << ReadFile(db);
    const std::string placed = pbcc->file;
    ASSERT_TRUE(IsRegular(placed)) << placed;
    EXPECT_FALSE(Exists(Join(ws, "compile_commands.json")));
    // A file the new database doesn't name is removed; the placed files are
    // placed again, and the database is replaced.
    WriteFile(Join(ws, ".jolt/compdb/marker"), "x");
    WriteFile(Join(ws, ".jolt/compdb/linux-amd64-gcc/stale"), "x");
    WriteFile(placed, "stale\n");
    r = compdb({"lib", "app"}, ".jolt/compdb/compile_commands.json");
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/compdb/marker")));
    EXPECT_FALSE(Exists(Join(ws, ".jolt/compdb/linux-amd64-gcc/stale")));
    ASSERT_TRUE(IsRegular(placed)) << placed;
    EXPECT_NE(ReadFile(placed), "stale\n");
    es = entries(db);
    EXPECT_NE(entryFor(es, "msgs.pb.cc"), nullptr) << ReadFile(db);
    for (const auto& e : es) EXPECT_EQ(syntaxError(e), std::nullopt);
    // Nothing is left beside it: no temporary file or directory.
    for (const auto& n : ReadDirNames(Join(ws, ".jolt"))) EXPECT_FALSE(n.ends_with(".new")) << n;
    for (const auto& n : ReadDirNames(Join(ws, ".jolt/compdb"))) EXPECT_TRUE(n == "compile_commands.json" || n == "linux-amd64-gcc") << n;
}

// Rule 12: while .jolt/compdb is emptied and filled again, the file kept
// is never removed: it is the same file, with the same text, afterwards,
// until ReplaceFile replaces it all at once (rule 11).
TEST(IDE002, Rule12_PlaceCompdbNeverRemovesTheKeptFile) {
    const std::string base = Join(TempDir(), "compdb-keep-" + std::to_string(gopp::os::Getpid()));
    RemoveAll(base);
    auto opened = jolt::cache::LocalCache::Open(Join(base, "cache"));
    ASSERT_TRUE(std::holds_alternative<std::unique_ptr<jolt::cache::LocalCache>>(opened));
    auto& cache = *std::get<std::unique_ptr<jolt::cache::LocalCache>>(opened);
    const std::string dir = Join(base, "ws/.jolt/compdb");
    for (const std::string& keep : {std::string("compile_commands.json"), std::string("sub/cc.json")}) {
        RemoveAll(dir);
        WriteFile(Join(dir, keep), "old");
        WriteFile(Join(dir, "c/app/stale.h"), "x");
        WriteFile(Join(dir, "sub/other"), "x");
        auto [before, err] = gopp::os::Stat(Join(dir, keep));
        ASSERT_FALSE(err);
        CompdbPlacement p;
        p.kind = CompdbPlacement::Kind::text;
        p.at = "c/app/gen.h";
        p.path = "new";
        CompdbPlacement q = p;
        q.at = "sub/placed.h";
        EXPECT_EQ(PlaceCompdb(cache, dir, {p, q}, Join(dir, keep)), std::nullopt) << keep;
        auto [after, err2] = gopp::os::Stat(Join(dir, keep));
        ASSERT_FALSE(err2) << keep;
        EXPECT_TRUE(gopp::os::SameFile(before, after)) << keep;
        EXPECT_EQ(ReadFile(Join(dir, keep)), "old");
        EXPECT_EQ(ReadFile(Join(dir, "c/app/gen.h")), "new");
        EXPECT_EQ(ReadFile(Join(dir, "sub/placed.h")), "new");
        EXPECT_FALSE(Exists(Join(dir, "c/app/stale.h")));
        EXPECT_FALSE(Exists(Join(dir, "sub/other")));
        // Nothing is left beside dir.
        for (const auto& n : ReadDirNames(Dir(dir))) EXPECT_EQ(n, "compdb");
    }
    // A file outside dir isn't kept: dir is replaced as before.
    WriteFile(Join(dir, "compile_commands.json"), "old");
    EXPECT_EQ(PlaceCompdb(cache, dir, {}, Join(base, "ws/compile_commands.json")), std::nullopt);
    EXPECT_FALSE(Exists(Join(dir, "compile_commands.json")));
    RemoveAll(base);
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


// S08: a toolchain from a task (DSL-016), with DSL-016's fake SDK, whose
// drivers also answer -E -v as gcc does: its target, and its system
// include directories in the SDK, the C++ driver's with libstdc++'s. Like
// g++, they refuse clang's --target and -nostdlibinc. Every
// run of a driver appends to the file JOLT_TEST_DRIVER_LOG names, which
// only a run outside a job's sandbox gets and can write.
const char* fakeSdkDriver = R"(#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    const char* log = getenv("JOLT_TEST_DRIVER_LOG");
    if (log) {
        FILE* l = fopen(log, "a");
        if (l) {
            fprintf(l, "%s\n", argv[0]);
            fclose(l);
        }
    }
    const char* out = 0;
    const char* lang = 0;
    int e = 0, v = 0;
    for (int i = 1; i < argc; i++) {
        // As g++ does, which a tool that runs the entry's driver runs.
        if (!strncmp(argv[i], "--target", 8) || !strcmp(argv[i], "-nostdlibinc")) {
            fprintf(stderr, "unrecognized command-line option '%s'\n", argv[i]);
            return 1;
        }
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[i + 1];
        if (!strcmp(argv[i], "-x") && i + 1 < argc) lang = argv[i + 1];
        if (!strcmp(argv[i], "-E")) e = 1;
        if (!strcmp(argv[i], "-v")) v = 1;
    }
    if (e && v && lang) {
        char self[4096];
        snprintf(self, sizeof self, "%s", argv[0]);
        const char* bin = dirname(self);
        fprintf(stderr, "Using built-in specs.\nTarget: aarch64-poky-linux\n");
        fprintf(stderr, "#include \"...\" search starts here:\n#include <...> search starts here:\n");
        if (!strcmp(lang, "c++")) fprintf(stderr, " %s/../sysroots/cortexa53-poky-linux/usr/include/c++/13\n", bin);
        fprintf(stderr, " %s/../lib/gcc/aarch64-poky-linux/13/include\n", bin);
        fprintf(stderr, " %s/../sysroots/cortexa53-poky-linux/usr/include\nEnd of search list.\n", bin);
        return 0;
    }
    if (!out) return 0;
    FILE* f = fopen(out, "w");
    if (!f) return 1;
    fprintf(f, "FAKE %s", basename(argv[0]));
    fclose(f);
    return 0;
}
)";

const char* fakeSdkRules = R"(host sh

rule sdk {
  param src: path
  use host.sh
  job {
    inputs  = [src]
    outputs = ["sdk/bin/aarch64-poky-linux-gcc", "sdk/bin/aarch64-poky-linux-g++", "sdk/bin/aarch64-poky-linux-ar", "sdk/sysroots/cortexa53-poky-linux/usr/include/stdio.h", "sdk/sysroots/cortexa53-poky-linux/usr/include/c++/13/cstdio", "sdk/lib/gcc/aarch64-poky-linux/13/include/stddef.h"]
    run     = ["${host.sh}", "-c", "for t in gcc g++ ar; do gcc -o ${out}/sdk/bin/aarch64-poky-linux-$t \"$0\" || exit 1; done; s=${out}/sdk/sysroots/cortexa53-poky-linux/usr/include; echo '#pragma once' > $s/stdio.h && echo '#pragma once' > $s/c++/13/cstdio && echo '#pragma once' > ${out}/sdk/lib/gcc/aarch64-poky-linux/13/include/stddef.h", src]
  }
}

toolchain poky : gcc { task = poky_sdk }
)";

const char* fakeSdkBuild = R"(task poky_sdk {
  use rule.sdk
  sdk.src = "fake.c"

  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/aarch64-poky-linux-gcc"
    cxx     = "sdk/bin/aarch64-poky-linux-g++"
    ar      = "sdk/bin/aarch64-poky-linux-ar"
    sysroot = "sdk/sysroots/cortexa53-poky-linux"
  }
  export env {
    PATH += ["${root}/sdk/bin"]
  }
}
)";

class CompdbSdkTest : public CompdbTest {
protected:
    std::string log;

    void SetUp() override {
        CompdbTest::SetUp();
        if (IsSkipped()) return;
        write("jolt.workspace", std::string(workspaceText) + R"(config sdk {
  os        = "linux"
  arch      = "arm64"
  toolchain = "poky"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
        write("build/rules/sdk.rules", fakeSdkRules);
        write("sdk/jolt.build", fakeSdkBuild);
        write("sdk/fake.c", fakeSdkDriver);
        write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp", "util.c"]
}
)");
        write("app/util.c", "int util(void) { return 0; }\n");
        log = Join(Dir(ws), "driver.log");
        gopp::os::Setenv("JOLT_TEST_DRIVER_LOG", log);
    }
    void TearDown() override {
        gopp::os::Unsetenv("JOLT_TEST_DRIVER_LOG");
        CompdbTest::TearDown();
    }
    // The -isystem directories of an entry, in order.
    static std::vector<std::string> systemDirs(const Entry& e) {
        std::vector<std::string> out;
        for (std::size_t k = 0; k + 1 < e.arguments.size(); ++k) {
            if (e.arguments[k] == "-isystem") out.push_back(e.arguments[k + 1]);
        }
        return out;
    }
};

TEST_F(CompdbSdkTest, IDE002_S08_AToolchainFromATaskIsPlacedAndItsSystemIncludeDirectoriesAreNamed) {
    auto r = compdb({"app@sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    // The toolchain task is built for the configuration's execution
    // platform (DSL-016 rule 4), the instance poky_sdk@sdk.exec, whose
    // directory is sdk.exec/poky_sdk (ENGINE-004 rule 11).
    const std::string toolchain = Join(ws, ".jolt/compdb/sdk.exec/poky_sdk/toolchain") + "/";
    const Entry* main = entryFor(es, "app/main.cpp");
    ASSERT_NE(main, nullptr) << db;
    ASSERT_GE(main->arguments.size(), 3u);
    EXPECT_TRUE(main->arguments[0].starts_with(toolchain)) << db;
    EXPECT_TRUE(main->arguments[0].ends_with("/aarch64-poky-linux-g++")) << db;
    // A gcc toolchain's: -nostdinc, and no clang options (rule 7).
    EXPECT_EQ(main->arguments[1], "-nostdinc") << db;
    for (const auto& a : main->arguments) EXPECT_TRUE(!a.starts_with("--target") && a != "-nostdlibinc") << a << "\n" << db;
    EXPECT_EQ(main->arguments[2], "-isystem") << db;
    auto dirs = systemDirs(*main);
    ASSERT_EQ(dirs.size(), 3u) << db;
    for (const auto& d : dirs) {
        EXPECT_TRUE(d.starts_with(toolchain)) << d;
        EXPECT_TRUE(IsDir(d)) << d;
    }
    // In the driver's search order, libstdc++'s first.
    EXPECT_TRUE(dirs[0].ends_with("/sysroots/cortexa53-poky-linux/usr/include/c++/13")) << dirs[0];
    EXPECT_TRUE(IsRegular(Join(dirs[0], "cstdio"))) << dirs[0];
    EXPECT_TRUE(dirs[1].ends_with("/lib/gcc/aarch64-poky-linux/13/include")) << dirs[1];
    EXPECT_TRUE(dirs[2].ends_with("/sysroots/cortexa53-poky-linux/usr/include")) << dirs[2];
    // A C entry gets the C driver's directories (rule 7).
    const Entry* util = entryFor(es, "app/util.c");
    ASSERT_NE(util, nullptr) << db;
    EXPECT_TRUE(util->arguments[0].ends_with("/aarch64-poky-linux-gcc")) << db;
    EXPECT_EQ(util->arguments[1], "-nostdinc") << db;
    for (const auto& a : util->arguments) EXPECT_TRUE(!a.starts_with("--target") && a != "-nostdlibinc") << a << "\n" << db;
    auto cdirs = systemDirs(*util);
    EXPECT_EQ(cdirs, std::vector<std::string>(dirs.begin() + 1, dirs.end())) << db;
    // The only run of a driver of poky_sdk was in a sandboxed job of its own.
    EXPECT_FALSE(Exists(log)) << ReadFile(log);
    EXPECT_NE(printed.find("succeeded toolchain.discover poky_sdk"), std::string::npos) << printed;
    EXPECT_TRUE(ran(r, "cxx.compile").empty());
    // Its result is kept as a job's artifact: the next database asks no
    // driver again.
    r = compdb({"app@sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("succeeded toolchain.discover poky_sdk"), std::string::npos) << printed;
    EXPECT_EQ(ReadFile(Join(ws, "compile_commands.json")), db);
    EXPECT_FALSE(Exists(log));
    // The entries' drivers accept their arguments, as a tool that runs
    // them does.
    EXPECT_EQ(syntaxError(*main), std::nullopt);
    EXPECT_EQ(syntaxError(*util), std::nullopt);
}

// Rule 7 for the client's own toolchain: a C entry gets the C driver's
// system include directories, a C++ entry the C++ driver's.
TEST_F(CompdbTest, IDE002_Rule7_ACEntryGetsTheCIncludeDirectoriesAndACxxEntryTheCxxOnes) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp", "util.c"]
}
)");
    write("app/util.c", "#include <stdio.h>\nint util(void) { return printf(\"x\"); }\n");
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    auto systemDirs = [](const Entry& e) {
        std::vector<std::string> out;
        for (std::size_t k = 0; k + 1 < e.arguments.size(); ++k) {
            if (e.arguments[k] == "-isystem") out.push_back(e.arguments[k + 1]);
        }
        return out;
    };
    auto libstdcxx = [](const std::vector<std::string>& dirs) {
        return std::any_of(dirs.begin(), dirs.end(), [](const std::string& d) { return d.find("/c++/") != std::string::npos || d.ends_with("/c++"); });
    };
    const Entry* main = entryFor(es, "app/main.cpp");
    const Entry* util = entryFor(es, "app/util.c");
    ASSERT_NE(main, nullptr) << db;
    ASSERT_NE(util, nullptr) << db;
    EXPECT_TRUE(libstdcxx(systemDirs(*main))) << db;
    EXPECT_FALSE(systemDirs(*util).empty()) << db;
    EXPECT_FALSE(libstdcxx(systemDirs(*util))) << db;
    EXPECT_EQ(syntaxError(*main), std::nullopt);
    EXPECT_EQ(syntaxError(*util), std::nullopt);
}

// The -isystem directories that follow the options right after an entry's
// driver, up to its first other argument.
std::vector<std::string> leadingSystemDirs(const std::vector<std::string>& args, std::size_t from) {
    std::vector<std::string> out;
    for (std::size_t k = from; k + 1 < args.size() && args[k] == "-isystem"; k += 2) out.push_back(args[k + 1]);
    return out;
}

// S18: the machine's gcc of linux-amd64-gcc. Its entry is a command g++
// accepts: -nostdinc, then the C++ system include directories that g++
// reports, in its search order, and no clang option.
TEST_F(CompdbTest, IDE002_S18_AGccToolchainsEntriesAreCommandsItsDriverAccepts) {
    write("app/main.cpp", "#include <string>\nint main() { return static_cast<int>(std::string(\"x\").size()) - 1; }\n");
    auto r = compdb({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    const Entry* main = entryFor(es, "app/main.cpp");
    ASSERT_NE(main, nullptr) << db;
    ASSERT_GE(main->arguments.size(), 2u) << db;
    EXPECT_EQ(main->arguments[1], "-nostdinc") << db;
    auto spec = jolt::ident::DiscoverGnuToolchain("gcc", main->arguments[0]);
    ASSERT_TRUE(std::holds_alternative<jolt::ident::ToolchainSpec>(spec)) << std::get<std::string>(spec);
    const auto& want = std::get<jolt::ident::ToolchainSpec>(spec).include_dirs;
    EXPECT_FALSE(want.empty());
    EXPECT_EQ(leadingSystemDirs(main->arguments, 2), want) << db;
    for (const auto& a : main->arguments) EXPECT_TRUE(!a.starts_with("--target") && a != "-nostdlibinc") << a << "\n" << db;
    EXPECT_EQ(syntaxError(*main), std::nullopt);
}

// S19: clang (linux-amd64-clang). Its entry names clang's target and keeps
// its builtin headers with -nostdlibinc: <immintrin.h> is one of them.
TEST_F(CompdbTest, IDE002_S19_AClangToolchainsEntriesKeepClangsBuiltinHeadersAndNameItsTarget) {
    if (!OnPath("clang++") || !OnPath("clang")) GTEST_SKIP() << "clang++ or clang isn't on PATH";
    write("app/main.cpp",
          "#include <immintrin.h>\n#include <string>\nint main() { return static_cast<int>(std::string(\"x\").size()) - 1; }\n");
    auto r = compdb({"app@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    const Entry* main = entryFor(es, "app/main.cpp");
    ASSERT_NE(main, nullptr) << db;
    ASSERT_GE(main->arguments.size(), 3u) << db;
    auto target = jolt::ident::Output({main->arguments[0], "-print-target-triple"});
    ASSERT_TRUE(target) << main->arguments[0];
    std::string triple = *target;
    while (!triple.empty() && (triple.back() == '\n' || triple.back() == '\r')) triple.pop_back();
    EXPECT_EQ(main->arguments[1], "--target=" + triple) << db;
    EXPECT_EQ(main->arguments[2], "-nostdlibinc") << db;
    EXPECT_FALSE(leadingSystemDirs(main->arguments, 3).empty()) << db;
    EXPECT_EQ(syntaxError(*main), std::nullopt);
}

// ---- header sources (CXX-012 rule 4)

// CXX-012 S06: the task's compiles' entries, then its header source's,
// with the first C++ source's arguments as a header's, without output.
TEST_F(CompdbTest, CXX012_S06_TheCompilationDatabaseIndexesAHeaderSource) {
    write("parser/jolt.build", R"(task parser {
  use rule.cxx.library
  cxx.sources = ["src/token.hpp", "src/parse.cpp", "src/lex.cpp"]
  file "src/lex.cpp" {
    cxx.defines += ["LEX"]
  }
}
)");
    write("parser/src/token.hpp", "#pragma once\n#include <string>\ninline std::string token() { return \"t\"; }\n");
    write("parser/src/parse.cpp", "#include \"token.hpp\"\nint parse() { return static_cast<int>(token().size()); }\n");
    write("parser/src/lex.cpp", "#include \"token.hpp\"\nint lex() { return static_cast<int>(token().size()); }\n");
    auto r = compdb({"parser"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    ASSERT_EQ(es.size(), 3u) << db;
    EXPECT_EQ(es[0].file, Join(ws, "parser/src/parse.cpp"));
    EXPECT_EQ(es[1].file, Join(ws, "parser/src/lex.cpp"));
    const Entry& h = es[2];
    EXPECT_EQ(h.file, Join(ws, "parser/src/token.hpp"));
    EXPECT_FALSE(h.has_output) << db;
    EXPECT_EQ(h.directory, es[0].directory);
    // parse.cpp's arguments, without its output and dependency file, with
    // the header in place of its source as c++-header.
    std::vector<std::string> want;
    for (std::size_t k = 0; k < es[0].arguments.size(); ++k) {
        const std::string& a = es[0].arguments[k];
        if (a == "-o" || a == "-MF") {
            ++k;
            continue;
        }
        if (a == "-MD") continue;
        want.push_back(a == es[0].file ? h.file : a == "c++" && k > 0 && es[0].arguments[k - 1] == "-x" ? "c++-header" : a);
    }
    EXPECT_EQ(h.arguments, want) << db;
    EXPECT_TRUE(has(h.arguments, "c++-header")) << db;
    EXPECT_FALSE(has(h.arguments, "-o")) << db;
    EXPECT_FALSE(has(h.arguments, "-DLEX")) << db;
    EXPECT_EQ(syntaxError(h), std::nullopt);
    // Counted in the printed total (IDE-002 rule 15); no job ran for it.
    ASSERT_TRUE(r.compdb_entries);
    EXPECT_EQ(*r.compdb_entries, 3u);
    EXPECT_TRUE(ran(r, "cxx.compile").empty());
}

// CXX-012 rule 4: a task with no C++ source gives its header sources the
// arguments of its first C source, as c-header; one with neither none.
TEST_F(CompdbTest, CXX012_AHeaderSourceOfACTaskIsACHeaderAndOfAnAssemblyTaskHasNoEntry) {
    write("clib/jolt.build", R"(task clib {
  use rule.cxx.library
  cxx.sources = ["start.S", "util.c", "util.h"]
}
)");
    write("clib/util.h", "#pragma once\n#include <stdio.h>\nint util(void);\n");
    write("clib/util.c", "#include \"util.h\"\nint util(void) { return printf(\"x\"); }\n");
    write("clib/start.S", ".globl start\nstart:\n");
    write("alib/jolt.build", R"(task alib {
  use rule.cxx.library
  cxx.sources = ["start.S", "start.h"]
}
)");
    write("alib/start.S", ".globl start\nstart:\n");
    write("alib/start.h", "");
    auto r = compdb({"clib", "alib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string db = ReadFile(Join(ws, "compile_commands.json"));
    auto es = entries(Join(ws, "compile_commands.json"));
    const Entry* c = entryFor(es, "clib/util.c");
    const Entry* h = entryFor(es, "clib/util.h");
    ASSERT_NE(c, nullptr) << db;
    ASSERT_NE(h, nullptr) << db;
    EXPECT_TRUE(has(h->arguments, "c-header")) << db;
    EXPECT_EQ(entryFor(es, "alib/start.h"), nullptr) << db;
    EXPECT_EQ(syntaxError(*h), std::nullopt);
}

// CXX-012 rule 4: a header source's entry from a gcc or clang compile's.
TEST(CXX012, CompdbHeaderEntryOfGccAndClangCompiles) {
    CompdbEntry c;
    c.directory = "/ws/parser";
    c.file = "/ws/parser/src/parse.cpp";
    c.output = "/ws/.jolt/compdb/c/parser/.out/src/parse.cpp.o";
    c.arguments = {"/usr/bin/g++", "-nostdinc", "-isystem", "/inc", "-x", "c++", "-std=c++20", "-g", "-Isrc", "-MD", "-MF",
                   "/ws/.jolt/compdb/c/parser/.tmp/deps.d", "-ffile-prefix-map=/x=/y", "-c", "/ws/parser/src/parse.cpp", "-o", c.output};
    CompdbEntry h = CompdbHeaderEntry(c, "c++", "/ws/parser/src/token.hpp");
    EXPECT_EQ(h.directory, c.directory);
    EXPECT_EQ(h.file, "/ws/parser/src/token.hpp");
    EXPECT_EQ(h.output, "");
    EXPECT_EQ(h.arguments, (std::vector<std::string>{"/usr/bin/g++", "-nostdinc", "-isystem", "/inc", "-x", "c++-header", "-std=c++20", "-g", "-Isrc",
                                                     "-ffile-prefix-map=/x=/y", "-c", "/ws/parser/src/token.hpp"}));
    // A C compile's: c-header.
    c.arguments[5] = "c";
    EXPECT_EQ(CompdbHeaderEntry(c, "c", "/ws/parser/src/token.h").arguments.at(5), "c-header");
    // clang's, with its target, and a module unit's -x c++-module.
    c.arguments = {"/usr/bin/clang++", "--target=x86_64-unknown-linux-gnu", "-nostdlibinc", "-x", "c++-module", "-c", "/ws/parser/src/parse.cpp",
                   "-o", c.output};
    EXPECT_EQ(CompdbHeaderEntry(c, "c++", "/ws/parser/src/token.hpp").arguments,
              (std::vector<std::string>{"/usr/bin/clang++", "--target=x86_64-unknown-linux-gnu", "-nostdlibinc", "-x", "c++-header", "-c",
                                        "/ws/parser/src/token.hpp"}));
    // Its JSON has no output.
    const std::string text = CompdbJson({h});
    EXPECT_EQ(text.find("\"output\""), std::string::npos) << text;
    json::Value v;
    EXPECT_FALSE(json::Unmarshal(text, &v)) << text;
    ASSERT_EQ(v.size(), 1u);
    EXPECT_EQ(v.AsArray()[0]["file"].AsString().str(), "/ws/parser/src/token.hpp");
}

// CXX-012 rule 4 with msvc: the compile's /TP or /TC stays; its object,
// /showIncludes and clang-cl's object file name go.
TEST(CXX012, CompdbHeaderEntryOfAnMsvcCompile) {
    CompdbEntry c;
    c.directory = "C:/ws/parser";
    c.file = "C:/ws/parser/src/parse.cpp";
    c.output = "C:/ws/.jolt/compdb/c/parser/.out/src/parse.cpp.obj";
    c.arguments = {"C:/vs/cl.exe", "/nologo", "/TP", "/std:c++20", "/Od", "/Z7", "/Isrc", "/showIncludes", "/pathmap:C:/x=C:/y",
                   "/clang:-object-file-name=C:/out/src/parse.cpp.obj", "/Brepro", "/c", "/FoC:/ws/.jolt/compdb/c/parser/.out/src/parse.cpp.obj", "--",
                   "C:/ws/parser/src/parse.cpp"};
    CompdbEntry h = CompdbHeaderEntry(c, "c++", "C:/ws/parser/src/token.hpp");
    EXPECT_EQ(h.arguments, (std::vector<std::string>{"C:/vs/cl.exe", "/nologo", "/TP", "/std:c++20", "/Od", "/Z7", "/Isrc", "/pathmap:C:/x=C:/y",
                                                     "/Brepro", "/c", "--", "C:/ws/parser/src/token.hpp"}));
    EXPECT_EQ(h.output, "");
    c.arguments[2] = "/TC";
    EXPECT_EQ(CompdbHeaderEntry(c, "c", "C:/ws/parser/src/token.h").arguments.at(2), "/TC");
}

}  // namespace

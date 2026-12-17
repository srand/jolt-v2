// End-to-end tests of rule.cxx.embed (CXX-014): files embedded in a C or C++
// program through a generated header and source, with gcc 16's #embed, a
// byte array, and an msvc toolchain from a task (JOLT_TEST_XWIN).
#include "cxx/embed.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// CXX-014's Background.
const char* appBuild = R"(task app {
  use rule.cxx.embed {
    files  = ["assets/logo.png", "certs/ca.pem"]
    prefix = "res_"
  }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)";

const char* appMain = R"(#include <cstdio>
#include "embed.h"
int main() {
  std::printf("%zu %d\n", res_assets_logo_png_size, static_cast<int>(res_certs_ca_pem[0]));
  return 0;
}
)";

// A PNG's signature, with a zero byte and 0xff: 10 bytes.
const std::string logo("\x89PNG\r\n\x1a\n\0\xff", 10);

class CxxEmbedTest : public ::testing::Test {
protected:
    std::string ws, cache, printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "cxxembed-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("app/jolt.build", appBuild);
        write("app/main.cpp", appMain);
        write("app/assets/logo.png", logo);
        write("app/certs/ca.pem", "-----BEGIN CERTIFICATE-----\n");
    }
    void TearDown() override {
        if (ws.empty()) return;
        MakeTreeWritable(Dir(ws));
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult run(std::vector<std::string> requests, bool jobs) {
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
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& task, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (i.task != task) continue;
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::string runProgram(const std::string& p) {
        jolt::ident::OutputOptions o;
        o.unset = {"LD_LIBRARY_PATH"};
        return jolt::ident::Output({p}, o).value_or("");
    }
    std::string program(const std::string& task = "app") { return runProgram(Join(ws, ".jolt/out/linux-amd64-gcc", task, "bin", task)); }
    // The contents of the files of the local cache's artifacts whose path
    // ends with suffix, as cxx.embed jobs wrote them.
    std::vector<std::string> inCache(const std::string& suffix) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(cache)) {
            if (rel.ends_with("/files/" + suffix) && IsRegular(Join(cache, rel))) out.push_back(ReadFile(Join(cache, rel)));
        }
        return out;
    }
    bool ran(const std::string& job) const { return printed.find("succeeded app@linux-amd64-gcc " + job + " (") != std::string::npos; }
};

}  // namespace

// S01, rules 1, 2 and 6.
TEST_F(CxxEmbedTest, CXX014_S01_TheEmbeddedFilesAreCompiledIntoTheExecutable) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto embeds = jobs(r, "app", "cxx.embed");
    ASSERT_EQ(embeds.size(), 1u);
    EXPECT_EQ(embeds[0]->outputs,
              (std::vector<std::string>{"embed/embed.c", "embed/embed.data/res_assets_logo_png.bin", "embed/embed.data/res_certs_ca_pem.bin"}));
    // The header's job of its own, which reads no embedded file (rule 2).
    auto headers = jobs(r, "app", "cxx.embed_header");
    ASSERT_EQ(headers.size(), 1u);
    EXPECT_EQ(headers[0]->outputs, (std::vector<std::string>{"include/embed.h", "include/"}));
    EXPECT_TRUE(headers[0]->inputs.empty());
    EXPECT_FALSE(headers[0]->fields.contains("files"));
    EXPECT_TRUE(ran("cxx.embed embed/embed.c")) << printed;
    EXPECT_TRUE(ran("cxx.embed_header include/embed.h")) << printed;
    EXPECT_TRUE(ran("cxx.compile main.cpp.o")) << printed;
    EXPECT_TRUE(ran("cxx.compile embed/embed.c.o")) << printed;
    EXPECT_EQ(program(), "10 45\n");
    // The compile of embed.c has the copies as candidates.
    for (const auto* c : jobs(r, "app", "cxx.compile")) {
        std::vector<std::string> candidates;
        for (const auto& v : c->fields.at("candidates").items) candidates.push_back(v.text);
        EXPECT_EQ(candidates, (std::vector<std::string>{"embed/embed.data/res_assets_logo_png.bin", "embed/embed.data/res_certs_ca_pem.bin"}));
    }
}

// S02, rules 3 and 7.
TEST_F(CxxEmbedTest, CXX014_S02_Gcc16ReadsTheDataWithEmbed) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto sources = inCache("embed/embed.c");
    ASSERT_EQ(sources.size(), 1u);
    const std::string& c = sources[0];
    EXPECT_NE(c.find("const unsigned char res_assets_logo_png[] = {\n#embed \"embed.data/res_assets_logo_png.bin\"\n};\n"), std::string::npos) << c;
    EXPECT_NE(c.find("const size_t res_assets_logo_png_size = 10;"), std::string::npos) << c;
    EXPECT_EQ(c.find(ws), std::string::npos) << c;
    EXPECT_EQ(inCache("embed/embed.data/res_assets_logo_png.bin"), std::vector<std::string>{logo});
    // Byte-identical in another workspace and cache.
    const std::string first = c, header = inCache("include/embed.h").at(0);
    const std::string old = ws;
    ws = Join(Dir(old), "other");
    cache = Join(Dir(old), "cache2");
    for (const auto& rel : WalkTree(old)) {
        if (IsRegular(Join(old, rel)) && !rel.starts_with(".jolt")) write(rel, ReadFile(Join(old, rel)));
    }
    r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(inCache("embed/embed.c"), std::vector<std::string>{first});
    EXPECT_EQ(inCache("include/embed.h"), std::vector<std::string>{header});
}

// S04, rule 2.
TEST_F(CxxEmbedTest, CXX014_S04_TheHeaderIsUsableFromC) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/jolt.build", R"(task app {
  use rule.cxx.embed {
    files  = ["assets/logo.png", "certs/ca.pem"]
    prefix = "res_"
  }
  cxx.sources = ["main.c"]
  use rule.cxx.executable
}
)");
    write("app/main.c", "#include <stdio.h>\n#include \"embed.h\"\nint main(void) {\n  printf(\"%zu\\n\", res_certs_ca_pem_size);\n  return 0;\n}\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cxx.compile main.c.o")) << printed;
    EXPECT_EQ(program(), "28\n");
}

// S05, rule 8.
TEST_F(CxxEmbedTest, CXX014_S05_EditingAnEmbeddedFileRebuildsOnlyWhatReadsIt) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The same size: only the copy that #embed reads changes.
    write("app/certs/ca.pem", "+----BEGIN CERTIFICATE-----\n");
    r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cxx.embed embed/embed.c")) << printed;
    EXPECT_TRUE(ran("cxx.compile embed/embed.c.o")) << printed;
    EXPECT_TRUE(ran("cxx.link app")) << printed;
    EXPECT_FALSE(ran("cxx.embed_header include/embed.h")) << printed;
    EXPECT_FALSE(ran("cxx.compile main.cpp.o")) << printed;
    EXPECT_EQ(program(), "10 43\n");
    // Editing no embedded file runs neither.
    write("app/main.cpp", std::string(appMain) + "// edited\n");
    r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cxx.compile main.cpp.o")) << printed;
    EXPECT_FALSE(ran("cxx.embed embed/embed.c")) << printed;
    EXPECT_FALSE(ran("cxx.embed_header include/embed.h")) << printed;
    EXPECT_FALSE(ran("cxx.compile embed/embed.c.o")) << printed;
}

// S06, rule 5.
TEST_F(CxxEmbedTest, CXX014_S06_TwoFilesWithTheSameIdentifierAreAnError) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.embed {
    files  = ["a-b.txt", "a_b.txt"]
    prefix = "res_"
  }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
    write("app/a-b.txt", "1");
    write("app/a_b.txt", "2");
    auto r = run({"app"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"app\"", "\"a-b.txt\"", "\"a_b.txt\"", "res_a_b_txt", "app/jolt.build:2:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// Rule 5: an <id>_size equal to another file's <id>.
TEST_F(CxxEmbedTest, CXX014_ASizeNamedAsAnotherFilesIdentifierIsAnError) {
    write("app/jolt.build", "task app {\n  use rule.cxx.embed { files = [\"a\", \"a.size\"] }\n}\n");
    write("app/a", "1");
    write("app/a.size", "2");
    auto r = run({"app"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"app\"", "\"a\"", "\"a.size\"", "a_size", "app/jolt.build:2:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// S07, rule 5.
TEST_F(CxxEmbedTest, CXX014_S07_AMissingFileIsAnError) {
    RemoveAll(Join(ws, "app/certs/ca.pem"));
    auto r = run({"app"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"app\"", "\"certs/ca.pem\"", "doesn't exist", "app/jolt.build:2:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// Rule 5: the other evaluation errors, at the use line.
TEST_F(CxxEmbedTest, CXX014_EmptyFilesKeywordsBadHeadersAndTwoUsesOfOneHeaderAreErrors) {
    struct Case {
        std::string build;
        std::vector<std::string> want;
    };
    write("app/int", "1");
    write("app/1.txt", "1");
    const std::vector<Case> cases = {
        {"task app {\n  use rule.cxx.embed { files = [] }\n}\n", {"\"app\"", "files", "empty", "app/jolt.build:2:"}},
        {"task app {\n  use rule.cxx.embed { files = [\"int\"] }\n}\n", {"\"app\"", "\"int\"", "keyword", "prefix", "app/jolt.build:2:"}},
        {"task app {\n  use rule.cxx.embed { files = [\"1.txt\"] }\n}\n", {"\"app\"", "\"1.txt\"", "1_txt", "digit", "prefix", "app/jolt.build:2:"}},
        {"task app {\n  use rule.cxx.embed {\n    files  = [\"1.txt\"]\n    header = \"inc/embed\"\n  }\n}\n", {"\"app\"", "\"inc/embed\"", "app/jolt.build:2:"}},
        {"task app {\n  use rule.cxx.embed {\n    files  = [\"int\"]\n    prefix = \"a_\"\n  }\n  use rule.cxx.embed {\n    files  = [\"1.txt\"]\n    prefix = \"b_\"\n  }\n}\n",
         {"\"app\"", "\"embed\"", "app/jolt.build:2", "app/jolt.build:6"}},
    };
    for (const auto& c : cases) {
        write("app/jolt.build", c.build);
        auto r = run({"app"}, false);
        ASSERT_NE(r.exit_code, 0) << c.build << printed;
        const std::string e = errors(r);
        for (const auto& s : c.want) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << c.build << e;
    }
    // Two uses with other headers are fine.
    write("app/jolt.build",
          "task app {\n  use rule.cxx.embed {\n    files  = [\"int\"]\n    prefix = \"a_\"\n  }\n  use rule.cxx.embed {\n    files  = [\"1.txt\"]\n    prefix = \"b_\"\n    header = \"more\"\n  }\n}\n");
    auto r = run({"app"}, false);
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobs(r, "app", "cxx.embed").size(), 2u);
}

// S08, rules 1 and 4: a file a job of the task produces, named relative to
// the directory output it is below.
TEST_F(CxxEmbedTest, CXX014_S08_AFileAJobOfTheTaskProducesIsEmbedded) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/jolt.build", R"(task app {
  t = use rule.tree { files = { "index.html" = "web/index.html" } }
  use rule.cxx.embed {
    files  = [t.dir / "index.html"]
    prefix = "res_"
  }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
    write("app/web/index.html", "<h1>hi</h1>");
    write("app/main.cpp", "#include <cstdio>\n#include \"embed.h\"\nint main() {\n  std::fwrite(res_index_html, 1, res_index_html_size, stdout);\n  return 0;\n}\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto embeds = jobs(r, "app", "cxx.embed");
    ASSERT_EQ(embeds.size(), 1u);
    auto trees = jobs(r, "app", "tree");
    ASSERT_EQ(trees.size(), 1u);
    // It waits for the tree job.
    ASSERT_EQ(embeds[0]->inputs.size(), 1u);
    EXPECT_EQ(embeds[0]->inputs[0].producer, trees[0]->id);
    EXPECT_EQ(embeds[0]->fields.at("ids").items.at(0).Plain(), "res_index_html");
    EXPECT_LT(printed.find("app@linux-amd64-gcc tree"), printed.find("succeeded app@linux-amd64-gcc cxx.embed embed/")) << printed;
    EXPECT_EQ(program(), "<h1>hi</h1>");
}

// Rule 5: a file of a job's output that the job didn't produce fails the
// cxx.embed job, naming the file.
TEST_F(CxxEmbedTest, CXX014_AFileTheJobDidntProduceFailsTheEmbedJob) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/jolt.build", R"(task app {
  t = use rule.tree { files = { "index.html" = "web/index.html" } }
  use rule.cxx.embed { files = [t.dir / "missing.html"] }
  cxx.sources = ["main.cpp"]
  use rule.cxx.executable
}
)");
    write("app/web/index.html", "x");
    auto r = run({"app"}, true);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r) + printed;
    EXPECT_NE(e.find("cxx.embed"), std::string::npos) << e;
    EXPECT_NE(e.find("missing.html"), std::string::npos) << e;
}

// Rules 3 and 6: the pair compiles without a warning under cxx.warnings =
// "strict" and every cxx.c_std, as C++ too, with #embed (gcc 16) and as a
// byte array.
TEST_F(CxxEmbedTest, CXX014_ThePairCompilesWithStrictWarningsUnderEveryStd) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("app/main.c", "#include <stdio.h>\n#include \"embed.h\"\nint main(void) {\n  puts(res_certs_ca_pem_size == 28u && res_assets_logo_png[9] == 255 ? \"ok\" : \"no\");\n  return 0;\n}\n");
    // The byte array, as an older gcc or msvc gets it, in a task of its own.
    std::vector<jolt::cxx::embed::File> files = {{"res_assets_logo_png", logo}, {"res_certs_ca_pem", "-----BEGIN CERTIFICATE-----\n"}, {"res_empty", ""}};
    write("arr/arr.h", jolt::cxx::embed::HeaderText("arr", {"res_assets_logo_png", "res_certs_ca_pem", "res_empty"}));
    write("arr/arr.c", jolt::cxx::embed::SourceText("arr", files, false));
    write("arr/main.c", "#include <stdio.h>\n#include \"arr.h\"\nint main(void) {\n  puts(res_certs_ca_pem_size == 28u && res_assets_logo_png[9] == 255 ? \"ok\" : \"no\");\n  return 0;\n}\n");
    write("arr/main.cpp", "#include \"arr.h\"\nint f() { return res_empty_size == 0u ? res_empty[0] : 1; }\n");
    for (const char* std : {"c11", "c17", "c23"}) {
        write("app/jolt.build", std::string(R"(task app {
  use rule.cxx.embed {
    files  = ["assets/logo.png", "certs/ca.pem"]
    prefix = "res_"
  }
  cxx.sources  = ["main.c", "main.cpp"]
  cxx.warnings = "strict"
  cxx.c_std    = ")") + std + R"("
  use rule.cxx.executable
}
)");
        write("app/main.cpp", "#include \"embed.h\"\nint f() { return res_assets_logo_png[0]; }\n");
        write("arr/jolt.build", std::string(R"(task arr {
  cxx.sources  = ["arr.c", "main.c", "main.cpp"]
  cxx.headers  = ["arr.h"]
  cxx.warnings = "strict"
  cxx.c_std    = ")") + std + R"("
  use rule.cxx.executable
}
)");
        auto r = run({"app", "arr"}, true);
        ASSERT_EQ(r.exit_code, 0) << std << "\n" << errors(r) << printed;
        EXPECT_EQ(printed.find("warning"), std::string::npos) << std << "\n" << printed;
        EXPECT_EQ(program("app"), "ok\n");
        EXPECT_EQ(program("arr"), "ok\n");
    }
}

// Rule 6: with a result, a library compiles the pair, its headers artifact
// holds the header, and a dependent task includes it through the
// directory the library exports.
TEST_F(CxxEmbedTest, CXX014_AResultFeedsALibraryWhoseDependentsIncludeTheHeader) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("lib/jolt.build", R"(task lib {
  e = use rule.cxx.embed { files = ["data.txt"] }
  cxx.sources = ["lib.c"]
  use rule.cxx.library { use e }
  export headers { incpaths += e.incpaths }
}
)");
    write("lib/data.txt", "abc");
    write("lib/lib.c", "#include \"embed.h\"\nint lib_first(void) { return data_txt[0]; }\n");
    write("app/jolt.build", "task app {\n  requires    = [lib]\n  cxx.sources = [\"main.c\"]\n  use rule.cxx.executable\n}\n");
    write("app/main.c", "#include <stdio.h>\n#include \"embed.h\"\nint lib_first(void);\nint main(void) {\n  printf(\"%zu %d\\n\", data_txt_size, lib_first());\n  return 0;\n}\n");
    auto r = run({"lib", "app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(program(), "3 97\n");
    bool header = false;
    for (const auto& rel : WalkTree(Join(ws, ".jolt/out/linux-amd64-gcc/lib"))) header = header || rel.ends_with("embed.h");
    EXPECT_TRUE(header);
}

// Rule 3: a gcc older than 15 gets a byte array. The toolchain gcc14 is
// the machine's gcc 16 behind a wrapper that reports 14.2.0 (old-g++ and
// old-gcc of the test program); its jobs write the pair, which a C and a
// C++ program built with gcc 16 then read the bytes back from.
TEST_F(CxxEmbedTest, CXX014_AGccOlderThan15GetsAByteArray) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto gxx = OnPath("g++"), gcc = OnPath("gcc"), as = OnPath("as");
    if (!gxx || !gcc || !as) GTEST_SKIP() << "g++, gcc or as isn't on PATH";
    // The real binutils beside the real as, not a Nix shell's wrapper
    // scripts, which a toolchain outside the store doesn't run.
    auto [asReal, aerr] = gopp::filepath::EvalSymlinks(*as);
    ASSERT_FALSE(aerr) << *as;
    const std::string binutils = Dir(asReal.str());
    const std::string bin = jolt::testing::OldGccToolchain(Join(Dir(ws), "oldgcc"), *gxx, *gcc, asReal.str(), Join(binutils, "ld"), Join(binutils, "ar"));
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-gcc14 {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
)");
    write("rules/toolchains.rules", "toolchain gcc14 : gcc {\n  version = \"14\"\n  cxx     = \"" + bin + "/old-g++\"\n  cc      = \"" + bin + "/old-gcc\"\n}\n");
    write("data/jolt.build", R"(task data {
  e = use rule.cxx.embed {
    files  = ["assets/logo.png", "certs/ca.pem", "empty.txt"]
    prefix = "res_"
  }
  export embedded { files = e.sources + e.headers }
}
)");
    write("data/assets/logo.png", logo);
    write("data/certs/ca.pem", "-----BEGIN CERTIFICATE-----\n");
    write("data/empty.txt", "");
    auto r = run({"data@linux-amd64-gcc14"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // A byte array, the empty file as one byte holding 0 with size 0.
    auto sources = inCache("embed/embed.c");
    ASSERT_EQ(sources.size(), 1u) << printed;
    const std::string c = sources[0];
    EXPECT_EQ(c.find("#embed"), std::string::npos) << c;
    EXPECT_NE(c.find("const unsigned char res_assets_logo_png[] = {\n0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0xff\n};\n"
                     "const size_t res_assets_logo_png_size = 10;\n"),
              std::string::npos)
        << c;
    EXPECT_NE(c.find("const unsigned char res_empty_txt[] = {\n0\n};\nconst size_t res_empty_txt_size = 0;"), std::string::npos) << c;
    // The pair, built into a C and a C++ program with gcc 16, with strict
    // warnings: both read the bytes back.
    write("app/embed.c", c);
    write("app/embed.h", inCache("include/embed.h").at(0));
    write("app/main.c", "#include <stdio.h>\n#include \"embed.h\"\nint cxx_first(void);\nint main(void) {\n"
                        "  printf(\"%zu %d %d %zu\\n\", res_assets_logo_png_size, res_assets_logo_png[9], cxx_first(), res_empty_txt_size);\n  return 0;\n}\n");
    write("app/main.cpp", "#include <span>\n#include \"embed.h\"\nextern \"C\" int cxx_first(void) {\n"
                          "  return std::span<const unsigned char>(res_certs_ca_pem, res_certs_ca_pem_size)[0];\n}\n");
    write("app/jolt.build", R"(task app {
  cxx.sources  = ["embed.c", "main.c", "main.cpp"]
  cxx.headers  = ["embed.h"]
  cxx.warnings = "strict"
  use rule.cxx.executable
}
)");
    r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("warning"), std::string::npos) << printed;
    EXPECT_EQ(program(), "10 255 45 0\n");
}

namespace {

// The configuration windows-amd64-msvc names the toolchain winsdk, which
// the task msvc_sdk provides from JOLT_TEST_XWIN and LLVM's clang-cl,
// lld-link and llvm-lib (DSL-016), as msvc_test.cpp's.
class CxxEmbedMsvcTest : public CxxEmbedTest {
protected:
    void SetUp() override {
        for (const char* p : {"clang-cl", "lld-link", "llvm-lib"}) {
            if (!OnPath(p)) GTEST_SKIP() << p << " isn't on PATH: run the tests in nix-shell (shell.nix)";
        }
        const std::string xwin(gopp::os::Getenv("JOLT_TEST_XWIN").view());
        if (xwin.empty()) GTEST_SKIP() << "JOLT_TEST_XWIN isn't set: run the tests in nix-shell (shell.nix)";
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        CxxEmbedTest::SetUp();
        write("jolt.workspace", R"(workspace {
  default_config = windows-amd64-msvc
  rules          = "rules"
}

config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "winsdk"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
        write("rules/toolchains.rules", "toolchain winsdk : msvc { task = msvc_sdk }\n");
        const std::string files = Join(ws, "sdk/files");
        MkdirAll(files);
        for (const auto& rel : WalkTree(xwin)) {
            const std::string src = Join(xwin, rel), dst = Join(files, rel);
            if (IsDir(src)) {
                MkdirAll(dst);
                continue;
            }
            ASSERT_TRUE(CopyFile(src, dst)) << src;
            Chmod(dst, 0644);
        }
        MkdirAll(Join(files, "bin"));
        for (const char* name : {"clang-cl", "lld-link", "llvm-lib"}) {
            ASSERT_TRUE(CopyFile(*OnPath(name), Join(files, "bin", name))) << name;
            Chmod(Join(files, "bin", name), 0755);
        }
        auto crts = ReadDirNames(Join(files, "VC/Tools/MSVC"));
        auto sdks = ReadDirNames(Join(files, "Windows Kits/10/Include"));
        ASSERT_EQ(crts.size(), 1u);
        ASSERT_EQ(sdks.size(), 1u);
        const std::string crt = crts[0], sdk = sdks[0];
        write("sdk/jolt.build", "task msvc_sdk {\n  use rule.tree {\n    files = { \".\" = \"files\" }\n  }\n\n  export toolchain {\n    kind     = \"msvc\"\n"
                                "    cl       = \"tree/bin/clang-cl\"\n    link     = \"tree/bin/lld-link\"\n    lib      = \"tree/bin/llvm-lib\"\n"
                                "    incpaths = [\"tree/VC/Tools/MSVC/" + crt + "/include\", \"tree/Windows Kits/10/Include/" + sdk + "/ucrt\"]\n"
                                "    libpaths = [\"tree/VC/Tools/MSVC/" + crt + "/lib/x64\", \"tree/Windows Kits/10/Lib/" + sdk + "/ucrt/x64\", \"tree/Windows Kits/10/Lib/" +
                                sdk + "/um/x64\"]\n  }\n}\n");
    }
};

}  // namespace

// S03, rules 2 and 3: msvc gets a byte array, without copies, and builds
// the program from it, with strict warnings.
TEST_F(CxxEmbedMsvcTest, CXX014_S03_MsvcGetsAByteArray) {
    write("app/jolt.build", R"(task app {
  use rule.cxx.embed {
    files  = ["assets/logo.png", "certs/ca.pem"]
    prefix = "res_"
  }
  cxx.sources  = ["main.cpp", "main.c"]
  cxx.flags    = ["/MD", "/EHsc"]
  cxx.warnings = "strict"
  use rule.cxx.executable
}
)");
    write("app/main.c", "#include \"embed.h\"\nint first_c(void) { return res_certs_ca_pem[0]; }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto embeds = jobs(r, "app", "cxx.embed");
    ASSERT_EQ(embeds.size(), 1u);
    EXPECT_EQ(embeds[0]->outputs, (std::vector<std::string>{"embed/embed.c"}));
    auto sources = inCache("embed/embed.c");
    ASSERT_EQ(sources.size(), 1u);
    const std::string& c = sources[0];
    EXPECT_EQ(c.find("#embed"), std::string::npos) << c;
    EXPECT_NE(c.find("const unsigned char res_assets_logo_png[] = {\n0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0xff\n};\n"
                     "const size_t res_assets_logo_png_size = 10;\n"),
              std::string::npos)
        << c;
    EXPECT_NE(c.find("const unsigned char res_certs_ca_pem[] = {\n0x2d,"), std::string::npos) << c;
    const std::string exe = Join(ws, ".jolt/out/windows-amd64-msvc/app/bin/app.exe");
    ASSERT_TRUE(IsRegular(exe)) << printed;
    EXPECT_TRUE(ReadFile(exe).starts_with("MZ"));
}

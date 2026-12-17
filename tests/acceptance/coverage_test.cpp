// End-to-end tests of coverage (COVERAGE-001) for C/C++: a coverage
// configuration that sets cxx.coverage with a preset, the library lib and
// its googletest program lib.tests, run by the task unittests with
// rule.googletest.run, and rule.coverage.report.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <regex>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The configurations of the Background: the coverage ones equal the
// others but for use preset.coverage.
const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-gcc-cov {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.coverage
}
config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
config linux-amd64-clang-cov {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
  use preset.coverage
}
)";

// The Background's jolt.build, for the C++ tasks: go.coverage and
// rust.coverage are set where a test has Go and Rust tasks (S08).
const char* preset = R"(preset coverage {
  cxx.coverage     = true
  cxx.optimize     = "none"
  coverage.exclude = ["tests/**"]
}
)";

const char* tasks = R"(
task lib {
  use rule.cxx.library
  cxx.sources = ["src/parser.cpp", "src/lexer.cpp"]
  cxx.headers = ["src/parser.h", "src/lexer.h"]
  export headers { incpaths = ["src"] }
}

task lib.tests {
  requires = [lib, syslib.googletest]
  use rule.cxx.executable
  cxx.sources = ["tests/parser_test.cpp", "tests/lexer_test.cpp"]
}

task unittests {
  requires = [lib.tests]
  use rule.googletest.run
}
)";

// src/parser.cpp: 4 functions, of which the tests call 3. Line 6's if
// has an else no test takes, as no test parses a negative number.
const char* parserSource = R"(#include "parser.h"
#include <vector>
int parse_digit(char c) {
  return c - '0';
}
int parse_sign(char c) { if (c == '-') return -1; else return 1; }
int parse_number(const char* s) {
  int sign = parse_sign(*s);
  int n = 0;
  for (; *s; ++s) n = n * 10 + parse_digit(*s);
  return sign * n;
}
int parse_unused(int x) {
  std::vector<int> v{x};
  return v[0] * 2;
}
)";

// src/lexer.cpp: no test calls it.
const char* lexerSource = R"(#include "lexer.h"
int lex(const char* s) {
  int n = 0;
  while (*s++) ++n;
  return n;
}
)";

std::string parserTest(const std::string& expect = "12") {
    return "#include <gtest/gtest.h>\n#include \"parser.h\"\nTEST(Parser, Number) { EXPECT_EQ(parse_number(\"12\"), " + expect + "); }\n";
}

class CoverageTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "coverage-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", workspaceText);
        write("build/rules/system.rules", "syslib googletest { libs = [\"gtest\"] }\n");
        write("jolt.build", std::string(preset) + tasks);
        write("src/parser.h", "#pragma once\nint parse_digit(char c);\nint parse_sign(char c);\nint parse_number(const char* s);\nint parse_unused(int x);\n");
        write("src/parser.cpp", parserSource);
        write("src/lexer.h", "#pragma once\nint lex(const char* s);\n");
        write("src/lexer.cpp", lexerSource);
        write("tests/parser_test.cpp", parserTest());
        write("tests/lexer_test.cpp", "#include <gtest/gtest.h>\nTEST(Lexer, Nothing) { EXPECT_TRUE(true); }\n"
                                      "int main(int argc, char** argv) { ::testing::InitGoogleTest(&argc, argv); return RUN_ALL_TESTS(); }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    void replace(const std::string& rel, const std::string& from, const std::string& to) {
        std::string s = ReadFile(Join(ws, rel));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), to);
        write(rel, s);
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
    static const InstanceInfo* instance(const SessionResult& r, const std::string& task) {
        for (const auto& i : r.instances) {
            if (i.task == task) return &i;
        }
        return nullptr;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& task, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        if (const InstanceInfo* i = instance(r, task)) {
            for (const auto& j : i->jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
    static std::vector<std::string> argList(const jolt::dsl::DeclaredJob& j) {
        std::vector<std::string> out;
        for (const auto& a : j.run) {
            std::string s;
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
            out.push_back(s);
        }
        return out;
    }
    static bool has(const jolt::dsl::DeclaredJob& j, const std::string& arg) {
        auto l = argList(j);
        return std::find(l.begin(), l.end(), arg) != l.end();
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.started != 0 && j.name.find(" " + kind + " ") != std::string::npos) ++n;
        }
        return n;
    }
    static std::size_t ran(const SessionResult& r) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.started != 0) ++n;
        }
        return n;
    }
    std::string coverageDir(const std::string& config, const std::string& task = "unittests") const {
        return Join(ws, ".jolt/out", config, task, "coverage");
    }
    std::string index(const std::string& config, const std::string& task = "unittests") const {
        return ReadFile(Join(coverageDir(config, task), "html/index.html"));
    }
    // The index's row of a file: lines, functions and branches, each as
    // covered, total and percentage.
    static std::vector<std::string> rowOf(const std::string& index, const std::string& file) {
        std::regex re("<a href=\"files/" + std::regex_replace(file, std::regex(R"([.])"), R"(\.)") +
                      R"(\.html">[^<]*</a></td>(.*?)</tr>)");
        std::smatch m;
        if (!std::regex_search(index, m, re)) return {};
        std::vector<std::string> cells;
        std::string row = m[1];
        std::regex cell(R"(<td(?: class="pct [a-z]+")?>([^<]*)</td>)");
        for (auto it = std::sregex_iterator(row.begin(), row.end(), cell); it != std::sregex_iterator(); ++it) cells.push_back((*it)[1]);
        return cells;
    }
    // Every file of a directory, by its path below it, and its content.
    static std::map<std::string, std::string> tree(const std::string& dir) {
        std::map<std::string, std::string> out;
        std::function<void(const std::string&)> walk = [&](const std::string& rel) {
            for (const auto& n : ReadDirNames(rel.empty() ? dir : Join(dir, rel))) {
                const std::string r = rel.empty() ? n : rel + "/" + n;
                if (IsDir(Join(dir, r))) walk(r);
                else out[r] = ReadFile(Join(dir, r));
            }
        };
        walk("");
        return out;
    }
};

}  // namespace

TEST_F(CoverageTest, COVERAGE001_S01_ACoverageConfigurationInstrumentsTheCxxTasksAndPublishesTheReport) {
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* task : {"lib", "lib.tests"}) {
        auto compiles = jobs(r, task, "cxx.compile");
        ASSERT_FALSE(compiles.empty()) << task;
        for (const auto* c : compiles) {
            EXPECT_TRUE(has(*c, "--coverage")) << args(*c);
            EXPECT_TRUE(has(*c, "-O0")) << args(*c);
        }
    }
    for (const auto* l : jobs(r, "lib.tests", "cxx.link")) EXPECT_TRUE(has(*l, "--coverage")) << args(*l);
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 1u);
    ASSERT_TRUE(IsRegular(Join(coverageDir("linux-amd64-gcc-cov"), "html/index.html"))) << printed;
    EXPECT_TRUE(IsRegular(Join(coverageDir("linux-amd64-gcc-cov"), "data/coverage.data")));
    const std::string idx = index("linux-amd64-gcc-cov");
    auto parser = rowOf(idx, "src/parser.cpp");
    ASSERT_EQ(parser.size(), 9u) << idx;
    EXPECT_EQ(parser[3], "3");
    EXPECT_EQ(parser[4], "4");
    EXPECT_EQ(parser[5], "75.0 %");
    auto lexer = rowOf(idx, "src/lexer.cpp");
    ASSERT_EQ(lexer.size(), 9u) << idx;
    EXPECT_EQ(lexer[3], "0");
    EXPECT_EQ(idx.find("tests/"), std::string::npos) << idx;
    EXPECT_EQ(idx.find("parser.h\""), std::string::npos) << "the header has no executable line";
}

TEST_F(CoverageTest, COVERAGE001_S02_AFilesPageShowsEachLinesHitCountAndMarksWhatDidntRun) {
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string page = ReadFile(Join(coverageDir("linux-amd64-gcc-cov"), "html/files/src/parser.cpp.html"));
    // parse_digit's body runs twice, once for each digit of "12".
    EXPECT_NE(page.find("<tr id=\"L4\"><td>4</td><td>2</td>"), std::string::npos) << page;
    // parse_unused's lines: 0 hits, marked as not covered.
    EXPECT_NE(page.find("<tr id=\"L13\" class=\"miss\"><td>13</td><td>0</td>"), std::string::npos) << page;
    EXPECT_NE(page.find("<tr id=\"L15\" class=\"miss\"><td>15</td><td>0</td>"), std::string::npos) << page;
    // The if of parse_sign, whose else no test takes.
    EXPECT_NE(page.find("<tr id=\"L6\" class=\"partial\"><td>6</td><td>1</td><td>1/2</td>"), std::string::npos) << page;
    // A line without code has no hit count.
    EXPECT_NE(page.find("<tr id=\"L1\"><td>1</td><td></td><td></td>"), std::string::npos) << page;
    // Its functions, with their calls.
    EXPECT_NE(page.find("<tr class=\"miss\"><td>parse_unused(int)</td><td><a href=\"#L13\">13</a></td><td>0</td></tr>"), std::string::npos) << page;
    EXPECT_NE(page.find("<tr><td>parse_number(char const*)</td><td><a href=\"#L7\">7</a></td><td>1</td></tr>"), std::string::npos) << page;
}

TEST_F(CoverageTest, COVERAGE001_S03_WithClangTheCompilesUseClangsInstrumentation) {
    if (!IsRegular("/usr/bin/clang++") || !IsRegular("/usr/bin/llvm-profdata") || !IsRegular("/usr/bin/llvm-cov")) {
        GTEST_SKIP() << "there is no /usr/bin/clang++ with llvm-profdata and llvm-cov";
    }
    // The shell's googletest is built for musl with gcc: lib.tests is a
    // program that writes googletest's report itself.
    replace("jolt.build", "requires = [lib, syslib.googletest]", "requires = [lib]");
    write("tests/parser_test.cpp", R"(#include "parser.h"
#include <cstdio>
#include <cstring>
int main(int argc, char** argv) {
  int ok = parse_number("12") == 12;
  for (int i = 1; i < argc; ++i) {
    if (std::strncmp(argv[i], "--gtest_output=xml:", 19) != 0) continue;
    std::FILE* f = std::fopen(argv[i] + 19, "w");
    std::fprintf(f, "<testsuites tests=\"1\" failures=\"%d\" disabled=\"0\" errors=\"0\">"
                    "<testsuite name=\"Parser\" tests=\"1\"><testcase name=\"Number\" status=\"run\" result=\"completed\"/></testsuite></testsuites>\n", !ok);
    std::fclose(f);
  }
  return ok ? 0 : 1;
}
)");
    write("tests/lexer_test.cpp", "int unused_in_tests() { return 0; }\n");
    write("src/parser.cpp", std::string(parserSource).replace(std::string(parserSource).find("#include <vector>\n"), 18, "\n"));
    replace("src/parser.cpp", "  std::vector<int> v{x};\n  return v[0] * 2;\n", "  int v = x;\n  return v * 2;\n");
    auto r = run({"unittests@linux-amd64-clang-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto* c : jobs(r, "lib", "cxx.compile")) {
        EXPECT_TRUE(has(*c, "-fprofile-instr-generate")) << args(*c);
        EXPECT_TRUE(has(*c, "-fcoverage-mapping")) << args(*c);
        EXPECT_FALSE(has(*c, "--coverage")) << args(*c);
    }
    const std::string idx = index("linux-amd64-clang-cov");
    auto parser = rowOf(idx, "src/parser.cpp");
    ASSERT_EQ(parser.size(), 9u) << idx;
    EXPECT_EQ(parser[3], "3");
    EXPECT_EQ(parser[4], "4");
    EXPECT_EQ(parser[5], "75.0 %");
    EXPECT_EQ(rowOf(idx, "src/lexer.cpp").size(), 9u) << idx;
}

TEST_F(CoverageTest, COVERAGE001_S04_WithoutThePresetNothingIsInstrumented) {
    auto r = run({"unittests@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* task : {"lib", "lib.tests"}) {
        for (const char* kind : {"cxx.compile", "cxx.link", "cxx.archive"}) {
            for (const auto* j : jobs(r, task, kind)) EXPECT_EQ(args(*j).find("coverage"), std::string::npos) << args(*j);
        }
    }
    EXPECT_TRUE(jobs(r, "unittests", "coverage.report").empty());
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 0u);
    EXPECT_FALSE(Exists(coverageDir("linux-amd64-gcc")));
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/unittests/report/lib.tests.xml")));
}

TEST_F(CoverageTest, COVERAGE001_S05_TheDataOfEverySuiteJobAreMergedIntoOneReport) {
    replace("jolt.build", "  use rule.googletest.run\n", "  use rule.googletest.run { parallel = true }\n");
    write("tests/lexer_test.cpp", "#include <gtest/gtest.h>\n#include \"parser.h\"\nTEST(Lexer, Number) { EXPECT_EQ(parse_number(\"7\"), 7); }\n"
                                  "int main(int argc, char** argv) { ::testing::InitGoogleTest(&argc, argv); return RUN_ALL_TESTS(); }\n");
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "googletest.suite"), 2u) << printed;
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 1u) << printed;
    const std::string page = ReadFile(Join(coverageDir("linux-amd64-gcc-cov"), "html/files/src/parser.cpp.html"));
    EXPECT_NE(page.find("<tr><td>parse_number(char const*)</td><td><a href=\"#L7\">7</a></td><td>2</td></tr>"), std::string::npos) << page;
}

TEST_F(CoverageTest, COVERAGE001_S09_FilesOfIncludedWorkspacesGeneratedSourcesAndSystemHeadersArentListed) {
    // The included workspace third_party/zlib, its task built with the
    // configuration's preset.
    replace("jolt.workspace", "  rules          = \"build/rules\"\n", "  rules          = \"build/rules\"\n  include        = [\"third_party/zlib\"]\n");
    write("third_party/zlib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("third_party/zlib/rules/.keep", "");
    write("third_party/zlib/jolt.build", "task zlib {\n  use rule.cxx.library\n  cxx.sources = [\"zlib.c\"]\n  export headers { incpaths = [\".\"] }\n}\n");
    write("third_party/zlib/zlib.c", "int zlib_version(void) { return 13; }\n");
    write("third_party/zlib/zlib.h", "int zlib_version(void);\n");
    replace("jolt.build", "task lib {\n  use rule.cxx.library\n",
            "task lib {\n  requires = [zlib]\n  gen = use rule.tree { files = { \"version.cpp\" = \"gen_src/version.cpp\" } }\n"
            "  use rule.cxx.library { sources = cxx.sources + [gen.dir / \"version.cpp\"] }\n");
    write("gen_src/version.cpp", "int version() { return 1; }\n");
    write("tests/parser_test.cpp", parserTest() + "extern \"C\" int zlib_version(void);\nint version();\n"
                                                  "TEST(Parser, Zlib) { EXPECT_EQ(zlib_version() + version(), 14); }\n");
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string idx = index("linux-amd64-gcc-cov");
    EXPECT_EQ(rowOf(idx, "src/parser.cpp").size(), 9u) << idx;
    EXPECT_EQ(idx.find("zlib"), std::string::npos) << idx;
    EXPECT_EQ(idx.find("version.cpp"), std::string::npos) << idx;
    EXPECT_EQ(idx.find("vector"), std::string::npos) << idx;
    EXPECT_EQ(idx.find("/nix/"), std::string::npos) << idx;
}

TEST_F(CoverageTest, COVERAGE001_S10_ARepeatedCoverageBuildIsFoundInTheCacheWithTheSameReport) {
    auto first = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto before = tree(coverageDir("linux-amd64-gcc-cov"));
    ASSERT_FALSE(before.empty());
    RemoveAll(Join(ws, ".jolt/out"));
    auto again = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ran(again), 0u) << printed;
    EXPECT_EQ(tree(coverageDir("linux-amd64-gcc-cov")), before);
}

// The data don't depend on where the workspace is: a copy of it elsewhere,
// with another cache, writes a byte-identical report (CXX-001, rule 13).
TEST_F(CoverageTest, COVERAGE001_S10_TheReportDoesntDependOnTheWorkspacesDirectory) {
    auto first = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto before = tree(coverageDir("linux-amd64-gcc-cov"));
    const std::string other = Join(base, "elsewhere");
    for (const auto& [rel, text] : tree(ws)) {
        if (!rel.starts_with(".jolt")) WriteFile(Join(other, rel), text);
    }
    ws = other;
    cache = Join(base, "cache2");
    auto again = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(tree(coverageDir("linux-amd64-gcc-cov")), before);
}

TEST_F(CoverageTest, COVERAGE001_S11_AFailedTestPublishesNoCoverageReport) {
    write("tests/parser_test.cpp", parserTest("13"));
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("unittests"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("lib.tests"), std::string::npos) << e;
    EXPECT_NE(e.find("Parser.Number"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 0u) << printed;
    EXPECT_FALSE(Exists(coverageDir("linux-amd64-gcc-cov")));
}

TEST_F(CoverageTest, COVERAGE001_S13_RunningAnUninstrumentedProgramWithCoverageFailsItsJob) {
    replace("jolt.build", "task lib {\n  use rule.cxx.library\n", "task lib {\n  use rule.cxx.library { coverage = false }\n");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable { coverage = false }\n");
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("unittests"), std::string::npos) << e;
    EXPECT_NE(e.find("lib.tests"), std::string::npos) << e;
    EXPECT_NE(e.find("cxx.coverage"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 0u);
}

TEST_F(CoverageTest, COVERAGE001_S14_AnUninstrumentedProgramLinksAnInstrumentedLibrary) {
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable { coverage = false }\n");
    auto r = run({"unittests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const auto* c : jobs(r, "lib.tests", "cxx.compile")) EXPECT_FALSE(has(*c, "--coverage")) << args(*c);
    auto links = jobs(r, "lib.tests", "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_TRUE(has(*links[0], "--coverage")) << args(*links[0]);
    const std::string idx = index("linux-amd64-gcc-cov");
    EXPECT_EQ(rowOf(idx, "src/parser.cpp").size(), 9u) << idx;
    EXPECT_EQ(rowOf(idx, "src/lexer.cpp").size(), 9u) << idx;
    EXPECT_EQ(idx.find("tests/"), std::string::npos) << idx;
}

// ---- rule.coverage.report

TEST_F(CoverageTest, COVERAGE001_S08_RuleCoverageReportMergesTheCoverageOfSeveralTestTasks) {
    // Two C++ test tasks; with Go and Rust below.
    write("jolt.build", std::string(preset) + tasks + R"(
task lexertests {
  requires = [lib.tests]
  use rule.googletest.run { filter = "Parser*" }
}

task coverage {
  requires = [unittests, lexertests]
  use rule.coverage.report
}
)");
    auto r = run({"coverage@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 3u) << printed;
    const std::string idx = index("linux-amd64-gcc-cov", "coverage");
    auto parser = rowOf(idx, "src/parser.cpp");
    ASSERT_EQ(parser.size(), 9u) << idx;
    EXPECT_EQ(parser[3], "3");
    EXPECT_EQ(rowOf(idx, "src/lexer.cpp").size(), 9u) << idx;
    // parse_number ran once in each test task's run of the program:
    // twice merged.
    const std::string page = ReadFile(Join(coverageDir("linux-amd64-gcc-cov", "coverage"), "html/files/src/parser.cpp.html"));
    EXPECT_NE(page.find("<td>parse_number(char const*)</td><td><a href=\"#L7\">7</a></td><td>2</td>"), std::string::npos) << page;
}

TEST_F(CoverageTest, COVERAGE001_S16_RuleCoverageReportWithoutCoverageDataIsAnEvaluationError) {
    write("jolt.build", std::string(preset) + tasks + "\ntask coverage {\n  requires = [unittests]\n  use rule.coverage.report\n}\n");
    auto r = run({"coverage@linux-amd64-gcc"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"coverage\""), std::string::npos) << e;
    EXPECT_NE(e.find("linux-amd64-gcc"), std::string::npos) << e;
    for (const char* name : {"cxx.coverage", "go.coverage", "rust.coverage"}) EXPECT_NE(e.find(name), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 0u) << printed;
}

// The whole of S08: the C++ test task unittests, the Go test task go.tests
// and the Rust test task rust.tests (S06, S07), merged by
// rule.coverage.report. Go and Rust build with the go and the rustc on
// PATH, Rust for musl, which links with gcc as C++ does; without them it
// skips.
TEST_F(CoverageTest, COVERAGE001_S08_RuleCoverageReportMergesCxxGoAndRustTestTasks) {
    auto goVersion = jolt::ident::Output({"go", "env", "GOVERSION"});
    auto sysroot = jolt::ident::Output({"rustc", "--print", "sysroot"});
    if (!goVersion || !goVersion->starts_with("go") || !sysroot) GTEST_SKIP() << "no go and rustc on PATH: Go and Rust aren't merged";
    sysroot->erase(sysroot->find_last_not_of("\n") + 1);
    if (!IsDir(Join(*sysroot, "lib/rustlib/x86_64-unknown-linux-musl/lib")) || !IsRegular(Join(*sysroot, "lib/rustlib/x86_64-unknown-linux-gnu/bin/llvm-cov"))) {
        GTEST_SKIP() << "the rustc on PATH has no standard library for x86_64-unknown-linux-musl or no llvm-tools";
    }
    std::string wsText = workspaceText;
    for (std::size_t at = wsText.find("toolchain = \"gcc\""); at != std::string::npos; at = wsText.find("toolchain = \"gcc\"", at)) {
        wsText.replace(at, 17, "toolchain = [\"gcc\", \"go\", \"rust-musl\"]");
    }
    // rustc's host triple is gnu's: a glibc gcc links what runs on the
    // host (DSL-011).
    if (!jolt::ident::Output({"x86_64-unknown-linux-gnu-gcc", "--version"})) GTEST_SKIP() << "no x86_64-unknown-linux-gnu-gcc for the configuration host";
    wsText.replace(wsText.find("  rules "), 0, "  host_toolchain = \"gcc-gnu\"\n");
    write("jolt.workspace", wsText);
    write("build/rules/toolchains.rules", "toolchain rust-musl : rust { target = \"x86_64-unknown-linux-musl\" }\n\n"
                                          "toolchain gcc-gnu : gcc {\n  cc  = \"x86_64-unknown-linux-gnu-gcc\"\n  cxx = \"x86_64-unknown-linux-gnu-g++\"\n}\n");
    write("jolt.build", std::string(R"(preset coverage {
  cxx.coverage     = true
  go.coverage      = true
  rust.coverage    = true
  cxx.optimize     = "none"
  coverage.exclude = ["tests/**"]
}
)") + tasks + R"(
task go.tests {
  use rule.go.test { module = "go" }
}

task rust.tests {
  use rule.rust.test { workspace = "rust" }
}

task coverage {
  requires = [unittests, go.tests, rust.tests]
  use rule.coverage.report
}
)");
    write("go/go.mod", "module example.com/m\n\ngo 1.21\n");
    write("go/go.sum", "");
    write("go/parse/parse.go", "package parse\n\nfunc Number(s string) int {\n\tn := 0\n\tfor _, c := range s {\n\t\tn = n*10 + int(c-'0')\n\t}\n\treturn n\n}\n");
    write("go/cmd/tool/main.go", "package main\n\nimport \"example.com/m/parse\"\n\nfunc run() int { return parse.Number(\"12\") }\n\nfunc main() { _ = run() }\n");
    write("go/cmd/tool/main_test.go", "package main\n\nimport \"testing\"\n\nfunc TestRun(t *testing.T) {\n\tif run() != 12 {\n\t\tt.Fatal(\"bad\")\n\t}\n}\n");
    write("rust/Cargo.toml", "[workspace]\nmembers = [\"parser\"]\nresolver = \"2\"\n");
    write("rust/Cargo.lock", "# This file is automatically @generated by Cargo.\n# It is not intended for manual editing.\nversion = 4\n\n[[package]]\n"
                             "name = \"parser\"\nversion = \"0.1.0\"\n");
    write("rust/parser/Cargo.toml", "[package]\nname = \"parser\"\nversion = \"0.1.0\"\nedition = \"2021\"\n");
    write("rust/parser/src/lib.rs", "pub fn double(x: i32) -> i32 {\n    x * 2\n}\n\npub fn unused(x: i32) -> i32 {\n    -x\n}\n\n#[cfg(test)]\nmod tests {\n"
                                    "    #[test]\n    fn double() {\n        assert_eq!(super::double(2), 4);\n    }\n}\n");
    auto r = run({"coverage@linux-amd64-gcc-cov", "unittests@linux-amd64-gcc-cov", "go.tests@linux-amd64-gcc-cov", "rust.tests@linux-amd64-gcc-cov"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Each test task's report and the merged one.
    EXPECT_EQ(ranOfKind(r, "coverage.report"), 4u) << printed;
    const std::string idx = index("linux-amd64-gcc-cov", "coverage");
    std::int64_t lines = 0, hit = 0;
    for (const auto& [task, files] : std::vector<std::pair<std::string, std::vector<std::string>>>{
             {"unittests", {"src/parser.cpp", "src/lexer.cpp"}}, {"go.tests", {"go/parse/parse.go", "go/cmd/tool/main.go"}}, {"rust.tests", {"rust/parser/src/lib.rs"}}}) {
        const std::string own = index("linux-amd64-gcc-cov", task);
        for (const auto& f : files) {
            auto merged = rowOf(idx, f);
            ASSERT_EQ(merged.size(), 9u) << f << "\n" << idx;
            // As the test task's own report shows it.
            EXPECT_EQ(merged, rowOf(own, f)) << f;
            hit += std::stoll(merged[0]);
            lines += std::stoll(merged[1]);
        }
    }
    // Totals over all of them.
    EXPECT_NE(idx.find("<tr class=\"total\"><td>Total</td><td>" + std::to_string(hit) + "</td><td>" + std::to_string(lines) + "</td>"), std::string::npos) << idx;
    EXPECT_EQ(idx.find("tests/"), std::string::npos) << idx;
}

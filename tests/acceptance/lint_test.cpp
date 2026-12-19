// End-to-end tests of rule.lint (LINT-001): the tasks lint.sh and
// format.cxx of the Background, which check shell scripts with shellcheck
// and format C++ sources with clang-format, and the tasks of the scenarios
// that run ruff and a program a task builds. The programs are the ones on
// PATH, which nix-shell provides (shell.nix): a test whose program isn't
// there is skipped, naming it.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* background = R"(task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/*.sh")
  }
}
task format.cxx {
  use rule.lint {
    use preset.lint.clang_format
    files = glob("src/*.cpp")
  }
}
)";

const char* cleanScript = "#!/bin/sh\necho \"hello\"\n";

// scripts/b.sh: line 12 is "echo $1" when it has shellcheck's finding.
std::string scriptB(bool finding) {
    std::string s = "#!/bin/sh\n";
    for (int k = 2; k <= 11; ++k) s += std::format("# line {}\n", k);
    s += finding ? "echo $1\n" : "echo \"$1\"\n";
    return s;
}

// src/parse.cpp: five lines, the third "int  x;" when it isn't formatted.
std::string parseSource(bool formatted) {
    return std::string("// One.\n// Two.\n") + (formatted ? "int x;\n" : "int  x;\n") + "// Four.\n// Five.\n";
}

const char* cfg = "linux-amd64-gcc";

class LintTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed, savedPath;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "lint-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("build/rules/.keep", "");
        write("jolt.build", background);
        write("scripts/a.sh", cleanScript);
        write("scripts/b.sh", scriptB(false));
        write("scripts/c.sh", cleanScript);
        write("src/.clang-format", "BasedOnStyle: LLVM\n");
        write("src/parse.cpp", parseSource(true));
        write("src/lex.cpp", "// Lexer.\nint y;\n");
    }
    void TearDown() override {
        if (!savedPath.empty()) gopp::os::Setenv("PATH", savedPath);
        if (!base.empty()) RemoveAll(base);
    }
    // The program on PATH, or the reason the test is skipped.
    static std::optional<std::string> need(const std::string& program) {
        if (OnPath(program)) return std::nullopt;
        return std::format("no {} on PATH: its test of rule.lint is skipped (LINT-001); nix-shell provides one", program);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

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
    // The names of the lint.run jobs that ran, without their task.
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind != "job" || j.started == 0) continue;
            const std::size_t at = j.name.find(" lint.run ");
            if (at != std::string::npos) out.push_back(j.name.substr(at + 10));
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    std::string out(const std::string& task, const std::string& rel) const { return Join(ws, ".jolt/out", cfg, task, rel); }
    static std::size_t count(const std::string& s, const std::string& what) {
        std::size_t n = 0;
        for (std::size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) ++n;
        return n;
    }
};

}  // namespace

// S01, rules 3 and 5.
TEST_F(LintTest, LINT001_S01_ALintersFindingFailsTheFilesJobAndShowsItsFileAndLine) {
    if (auto why = need("shellcheck")) GTEST_SKIP() << *why;
    write("scripts/b.sh", scriptB(true));
    auto r = run({"lint.sh"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::size_t line = printed.find(std::format("failed lint.sh@{} lint.run scripts/b.sh", cfg));
    ASSERT_NE(line, std::string::npos) << printed;
    EXPECT_NE(printed.find("scripts/b.sh:12:6: note: Double quote to prevent globbing and word splitting. [SC2086]", line), std::string::npos) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("lint.sh"), std::string::npos) << e;
    EXPECT_NE(e.find("scripts/b.sh"), std::string::npos) << e;
    EXPECT_EQ(e.find("scripts/a.sh"), std::string::npos) << e;
}

// S02, rules 7 and 10.
TEST_F(LintTest, LINT001_S02_CleanFilesAreFoundInTheCache) {
    if (auto why = need("shellcheck")) GTEST_SKIP() << *why;
    auto r = run({"lint.sh"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"scripts/a.sh", "scripts/b.sh", "scripts/c.sh"})) << printed;
    auto again = run({"lint.sh"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_TRUE(ran(again).empty()) << printed;
    for (const char* f : {"scripts/a.sh.lint", "scripts/b.sh.lint", "scripts/c.sh.lint"}) {
        EXPECT_TRUE(IsRegular(out("lint.sh", std::string("lint/") + f))) << f;
        EXPECT_EQ(ReadFile(out("lint.sh", std::string("lint/") + f)), "") << f;
    }
}

// S03, rule 2.
TEST_F(LintTest, LINT001_S03_AChangedFileRunsOnlyItsOwnJobAgain) {
    if (auto why = need("shellcheck")) GTEST_SKIP() << *why;
    ASSERT_EQ(run({"lint.sh"}).exit_code, 0) << printed;
    write("scripts/c.sh", "#!/bin/sh\necho \"edited\"\n");
    auto r = run({"lint.sh"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"scripts/c.sh"})) << printed;
}

// S04, rules 5, 8 and 9.
TEST_F(LintTest, LINT001_S04_EveryFailingFileIsNamedInOneBuild) {
    if (auto why = need("shellcheck")) GTEST_SKIP() << *why;
    write("scripts/a.sh", "#!/bin/sh\necho $1\n");
    write("scripts/c.sh", "#!/bin/sh\nls $2\n");
    auto r = run({"lint.sh"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"scripts/a.sh", "scripts/b.sh", "scripts/c.sh"})) << printed;
    const std::string e = errors(r);
    EXPECT_EQ(count(e, "scripts/a.sh"), 1u) << e;
    EXPECT_EQ(count(e, "scripts/c.sh"), 1u) << e;
    EXPECT_EQ(count(e, "scripts/b.sh"), 0u) << e;
    const std::string report = ReadFile(out("lint.sh", "junit/lint.sh.xml"));
    EXPECT_EQ(count(report, "<testcase "), 3u) << report;
    EXPECT_EQ(count(report, "<failure "), 2u) << report;
    EXPECT_NE(report.find("<testcase name=\"scripts/b.sh\" classname=\"lint.check\"/>"), std::string::npos) << report;
    for (const char* f : {"scripts/a.sh", "scripts/c.sh"}) {
        const std::size_t at = report.find(std::format("<testcase name=\"{}\" classname=\"lint.check\">", f));
        ASSERT_NE(at, std::string::npos) << f << report;
        EXPECT_EQ(report.find("<failure message=\"exit status 1\">", at), report.find("<failure ", at)) << report;
    }
    // Neither the lint nor the report artifact is published (rule 9).
    EXPECT_FALSE(IsRegular(out("lint.sh", "report/lint.sh.xml")));
    EXPECT_FALSE(IsRegular(out("lint.sh", "lint/scripts/b.sh.lint")));
}

// S05, rules 6 and 7.
TEST_F(LintTest, LINT001_S05_AFileThatIsntFormattedFailsWithAUnifiedDiff) {
    if (auto why = need("clang-format")) GTEST_SKIP() << *why;
    write("src/parse.cpp", parseSource(false));
    auto r = run({"format.cxx"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::size_t line = printed.find(std::format("failed format.cxx@{} lint.run src/parse.cpp", cfg));
    ASSERT_NE(line, std::string::npos) << printed;
    for (const char* text : {"--- a/src/parse.cpp\n", "+++ b/src/parse.cpp\n", "@@ -1,5 +1,5 @@\n", "\n-int  x;\n", "\n+int x;\n"}) {
        EXPECT_NE(printed.find(text, line), std::string::npos) << text << "\n" << printed;
    }
    EXPECT_EQ(ReadFile(out("format.cxx", "formatted/src/parse.cpp")), parseSource(true));
    EXPECT_EQ(ReadFile(Join(ws, "src/parse.cpp")), parseSource(false));
    EXPECT_NE(errors(r).find("src/parse.cpp"), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("src/lex.cpp"), std::string::npos) << errors(r);
}

// S06, rules 4 and 10.
TEST_F(LintTest, LINT001_S06_EditingAConfigurationFileFoundInAParentDirectoryChecksTheFilesAgain) {
    if (auto why = need("clang-format")) GTEST_SKIP() << *why;
    auto first = run({"format.cxx"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // The jobs read src/.clang-format; there is none at the root.
    for (const auto* j : jobs(first, "format.cxx", "lint.run")) {
        std::vector<std::string> inputs;
        for (const auto& v : j->inputs) inputs.push_back(v.text);
        EXPECT_NE(std::find(inputs.begin(), inputs.end(), "src/.clang-format"), inputs.end());
    }
    write("src/.clang-format", "BasedOnStyle: Google\n");
    auto r = run({"format.cxx"});
    EXPECT_EQ(ran(r), (std::vector<std::string>{"src/lex.cpp", "src/parse.cpp"})) << printed;
}

// S07, rules 2 and 3.
TEST_F(LintTest, LINT001_S07_FilesAreCheckedInBatchesForAToolThatStartsSlowly) {
    if (auto why = need("ruff")) GTEST_SKIP() << *why;
    write("jolt.build", std::string(background) + R"(task lint.py {
  use rule.lint {
    use preset.lint.ruff_check
    files = glob("big/*.py")
    batch = 8
  }
}
)");
    // Each file has a finding, which ruff names: each run names the files
    // of its batch, once.
    for (int k = 0; k < 20; ++k) write(std::format("big/f{:02}.py", k), "import os\n");
    auto r = run({"lint.py"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"big/f00.py +8", "big/f08.py +8", "big/f16.py +4"})) << printed;
    auto js = jobs(r, "lint.py", "lint.run");
    ASSERT_EQ(js.size(), 3u);
    std::vector<std::size_t> sizes;
    for (const auto* j : js) sizes.push_back(j->fields.at("files").items.size());
    EXPECT_EQ(sizes, (std::vector<std::size_t>{8, 8, 4}));
    for (const auto* j : js) {
        std::vector<std::string> args;
        bool after = false;
        for (const auto& a : j->run) {
            if (after) args.push_back(a.Plain());
            after = after || (a.IsPlainString() && a.Plain() == "--");
        }
        ASSERT_EQ(args.size(), 4u);
        EXPECT_EQ(std::vector<std::string>(args.begin() + 1, args.end()), (std::vector<std::string>{"check", "--no-cache", "--output-format=concise"}));
    }
    EXPECT_EQ(count(printed, "Found 8 errors"), 2u) << printed;
    EXPECT_EQ(count(printed, "Found 4 errors"), 1u) << printed;
    for (int k = 0; k < 20; ++k) EXPECT_EQ(count(printed, std::format("big/f{:02}.py:1:8: F401", k)), 1u) << k << printed;
    // Each failed file is named once.
    for (int k = 0; k < 20; ++k) EXPECT_EQ(count(errors(r), std::format("big/f{:02}.py", k)), 1u) << k << errors(r);
}

// S08, rules 3, 4 and 12.
TEST_F(LintTest, LINT001_S08_AFormatterReadsTheFileFromItsStandardInput) {
    if (auto why = need("ruff")) GTEST_SKIP() << *why;
    write("jolt.build", std::string(background) + R"(task format.py {
  use rule.lint {
    use preset.lint.ruff_format
    files = ["tools/gen.py"]
  }
}
)");
    // ruff reads the configuration of the workspace's root, where it runs
    // with --stdin-filename tools/gen.py.
    write("pyproject.toml", "[tool.ruff.format]\nquote-style = \"single\"\n");
    write("tools/gen.py", "x = \"a\"\n");
    auto r = run({"format.py"});
    ASSERT_NE(r.exit_code, 0) << printed;
    for (const char* text : {"--- a/tools/gen.py\n", "+++ b/tools/gen.py\n", "\n-x = \"a\"\n", "\n+x = 'a'\n"}) {
        EXPECT_NE(printed.find(text), std::string::npos) << text << "\n" << printed;
    }
    auto js = jobs(r, "format.py", "lint.run");
    ASSERT_EQ(js.size(), 1u);
    std::vector<std::string> args;
    for (const auto& a : js[0]->run) args.push_back(a.IsPlainString() ? a.Plain() : std::string("<program>"));
    EXPECT_NE(std::find(args.begin(), args.end(), "--stdin"), args.end());
    auto dash = std::find(args.begin(), args.end(), "--");
    ASSERT_NE(dash, args.end());
    EXPECT_EQ(std::vector<std::string>(dash + 1, args.end()), (std::vector<std::string>{"<program>", "format", "--no-cache", "--stdin-filename", "${file}"}));
    std::vector<std::string> inputs;
    for (const auto& v : js[0]->inputs) inputs.push_back(v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"tools/gen.py", "pyproject.toml"}));
    // And once formatted, it passes.
    write("tools/gen.py", "x = 'a'\n");
    auto again = run({"format.py"});
    EXPECT_EQ(again.exit_code, 0) << errors(again) << printed;
}

// S09, rule 8.
TEST_F(LintTest, LINT001_S09_ASuccessfulRunPublishesAJUnitReportWithOneTestcasePerFile) {
    if (auto why = need("shellcheck")) GTEST_SKIP() << *why;
    auto r = run({"lint.sh"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string report = ReadFile(out("lint.sh", "report/lint.sh.xml"));
    for (const char* f : {"scripts/a.sh", "scripts/b.sh", "scripts/c.sh"}) {
        EXPECT_NE(report.find(std::format("<testcase name=\"{}\" classname=\"lint.check\"/>", f)), std::string::npos) << f << report;
    }
    EXPECT_EQ(count(report, "<testcase "), 3u) << report;
    EXPECT_EQ(report.find("<failure"), std::string::npos) << report;
    EXPECT_NE(report.find("<testsuite name=\"lint.sh\""), std::string::npos) << report;
}

// S10, rules 1 and 10: the program of a task's bin artifact.
TEST_F(LintTest, LINT001_S10_TheToolIsAProgramThatATaskBuilds) {
    write("jolt.build", std::string(background) + R"(task checker {
  use rule.cxx.executable
  cxx.sources = ["checker/main.cpp"]
}
task lint.cfg {
  use rule.lint {
    files   = glob("conf/*.ini")
    program = task checker@exec
  }
}
)");
    // checker fails a file whose first character isn't "[", naming it.
    auto checker = [](const std::string& note) {
        return "#include <cstdio>\n// " + note +
               "\nint main(int argc, char** argv) {\n  int bad = 0;\n  for (int k = 1; k < argc; ++k) {\n"
               "    FILE* f = std::fopen(argv[k], \"r\");\n    if (!f || std::fgetc(f) != '[') {\n"
               "      std::printf(\"%s:1:1: error: not a section\\n\", argv[k]);\n      bad = 1;\n    }\n    if (f) std::fclose(f);\n  }\n"
               "  return bad;\n}\n";
    };
    write("checker/main.cpp", checker("one"));
    write("conf/a.ini", "[a]\n");
    write("conf/b.ini", "[b]\n");
    auto r = run({"lint.cfg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"conf/a.ini", "conf/b.ini"})) << printed;
    // They waited for the link of checker: its line comes before theirs.
    const auto link = printed.find(" cxx.link checker");
    const auto firstLint = printed.find(" lint.run ");
    ASSERT_NE(link, std::string::npos) << printed;
    EXPECT_LT(link, firstLint) << printed;
    // Another checker runs them again; a finding fails its file.
    write("checker/main.cpp", checker("two"));
    auto again = run({"lint.cfg"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ran(again), (std::vector<std::string>{"conf/a.ini", "conf/b.ini"})) << printed;
    write("conf/b.ini", "b\n");
    auto bad = run({"lint.cfg"});
    ASSERT_NE(bad.exit_code, 0) << printed;
    EXPECT_NE(printed.find("conf/b.ini:1:1: error: not a section"), std::string::npos) << printed;
}

// S11, rule 11. The scenario sets lint.batch and lint.args in task scope,
// where the preset in the Background's use block would override them
// (DSL-008 rule 10, DSL-020 rule 5): they are set in the use block here.
TEST_F(LintTest, LINT001_S11_AFilePlaceholderInsideAnArgumentWithBatchesIsAnEvaluationError) {
    write("jolt.build", R"(task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/*.sh")
    batch = 4
    args  = ["--source-path=\${file}"]
  }
}
)");
    auto r = run({"lint.sh"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"lint.sh\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"--source-path=${file}\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.build:6:"), std::string::npos) << e;
}

// Rule 11: the other evaluation errors.
TEST_F(LintTest, LINT001_TheOtherEvaluationErrors) {
    write("jolt.build", "task lint.sh {\n  use rule.lint {\n    use preset.lint.shellcheck\n    files = glob(\"none/*.sh\")\n  }\n}\n");
    auto r = run({"lint.sh"}, false);
    EXPECT_NE(errors(r).find("jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("empty list"), std::string::npos) << errors(r);

    write("jolt.build", "task lint.sh {\n  use rule.lint {\n    use preset.lint.shellcheck\n    files = glob(\"scripts/*.sh\")\n    batch = 0\n  }\n}\n");
    r = run({"lint.sh"}, false);
    EXPECT_NE(errors(r).find("jolt.build:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("to 0"), std::string::npos) << errors(r);

    write("jolt.build", R"(task gen {
  use rule.tree { files = { "a.sh" = "scripts/a.sh" } }
}
task lint.sh {
  requires = [gen]
  use rule.lint {
    use preset.lint.shellcheck
    files = ["gen/a.sh", gen.tree.dir / "a.sh"]
  }
}
)");
    // gen.tree.dir is the root of the laid-out tree artifact (DSL-037 rule
    // 9), so its a.sh is named gen/a.sh, as the workspace's gen/a.sh is.
    write("gen/a.sh", cleanScript);
    r = run({"lint.sh"}, false);
    EXPECT_NE(errors(r).find("two files named"), std::string::npos) << errors(r);

    write("jolt.build", R"(task lint.sh {
  use rule.lint {
    use preset.lint.shellcheck
    files = glob("scripts/*.sh")
  }
  use rule.lint {
    use preset.lint.shellcheck
    files = ["scripts/a.sh"]
  }
}
)");
    r = run({"lint.sh"}, false);
    EXPECT_NE(errors(r).find("uses rule.lint twice, at "), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("jolt.build line 2 and "), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("jolt.build line 6"), std::string::npos) << errors(r);
}

// Rule 13: a workspace may define the presets' programs itself.
TEST_F(LintTest, LINT001_AWorkspaceMayDefineTheBuiltinHostPrograms) {
    write("build/rules/hosts.rules", "host shellcheck\nhost clang-format\n");
    auto r = run({"lint.sh", "format.cxx"}, false);
    EXPECT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// S12, rule 10.
TEST_F(LintTest, LINT001_S12_ReplacingTheToolChecksTheFilesAgain) {
    auto found = OnPath("shellcheck");
    if (!found) GTEST_SKIP() << *need("shellcheck");
    // A copy of shellcheck first on PATH, which the test changes.
    MkdirAll(Join(base, "bin"));
    ASSERT_TRUE(CopyFile(*found, Join(base, "bin/shellcheck")));
    Chmod(Join(base, "bin/shellcheck"), 0755);
    savedPath = gopp::os::Getenv("PATH").view();
    gopp::os::Setenv("PATH", Join(base, "bin") + ":" + savedPath);
    ASSERT_EQ(run({"lint.sh"}).exit_code, 0) << printed;
    EXPECT_TRUE(ran(run({"lint.sh"})).empty()) << printed;
    ASSERT_TRUE(AppendFile(Join(base, "bin/shellcheck"), "\n# another version\n"));
    auto r = run({"lint.sh"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ran(r), (std::vector<std::string>{"scripts/a.sh", "scripts/b.sh", "scripts/c.sh"})) << printed;
}

// Unit tests of rule.lint's parts (LINT-001): the names of files, their
// batches, the errors of rule 11, the unified diff of rule 6, the commands
// of the lint.run jobs, and the lint helper, run on files with the test
// program as the linter or formatter (tests/sandbox/helper.hpp).
#include "lint/lint.hpp"

#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <format>

using namespace jolt::lint;
using jolt::dsl::Segment;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

Value files(std::vector<Value> items) { return Value::List(std::move(items)); }
Value strings(std::vector<std::string> items) {
    std::vector<Value> v;
    for (auto& s : items) v.push_back(Value::String(std::move(s)));
    return Value::List(std::move(v));
}
Value hostProgram(const std::string& name) {
    Value v = Value::String("");
    v.segments.push_back(Segment{Segment::Kind::placeholder, "host." + name});
    return v;
}

jolt::cxx::FieldValues runFields(std::vector<Value> fs) {
    jolt::cxx::FieldValues f;
    f["files"] = files(std::move(fs));
    f["program"] = hostProgram("shellcheck");
    f["args"] = strings({"--format=gcc"});
    f["mode"] = Value::String("check");
    f["stdin"] = Value::Bool(false);
    f["config"] = files({});
    f["config_names"] = strings({});
    f["batch"] = Value::Int(1);
    return f;
}

// The arguments of a command, placeholders as <name>, paths as [path].
std::vector<std::string> argList(const std::vector<Value>& run) {
    std::vector<std::string> out;
    for (const auto& a : run) {
        std::string s;
        for (const auto& seg : a.segments) {
            if (seg.kind == Segment::Kind::text) s += seg.text;
            else if (seg.kind == Segment::Kind::placeholder) s += "<" + seg.text + ">";
            else s += "[" + seg.text + "]";
        }
        out.push_back(s);
    }
    return out;
}

}  // namespace

// Rule 7: a workspace file by its path, a produced one by its task and its
// path in the output.
TEST(LINT001, NamesOfFiles) {
    EXPECT_EQ(Name(Value::Path("scripts/a.sh")), "scripts/a.sh");
    EXPECT_EQ(Name(Value::Generated("gen@linux-amd64-gcc/tree#0", "include/version.h")), "gen/include/version.h");
    EXPECT_EQ(Name(Value::Generated("gen:v=1@linux/rule#3", "x.h")), "gen/x.h");
}

// Rule 2: batches of n consecutive files, the last one smaller.
TEST(LINT001, BatchesOfConsecutiveFiles) {
    std::vector<Value> all;
    for (int k = 0; k < 20; ++k) all.push_back(Value::Path(std::format("big/f{:02}.py", k)));
    auto b = Batches(all, 8);
    ASSERT_EQ(b.size(), 3u);
    EXPECT_EQ(b[0].size(), 8u);
    EXPECT_EQ(b[1].size(), 8u);
    EXPECT_EQ(b[2].size(), 4u);
    EXPECT_EQ(b[1].front().text, "big/f08.py");
    EXPECT_EQ(b[2].back().text, "big/f19.py");
    EXPECT_EQ(Batches(all, 1).size(), 20u);
}

// Rule 2: a job is named by its first file, and for a batch of more than
// one, + and the number of its other files.
TEST(LINT001, JobLabels) {
    jolt::dsl::DeclaredJob j;
    j.kind = "lint.run";
    j.fields = runFields({Value::Path("scripts/a.sh")});
    EXPECT_EQ(Label(j), "scripts/a.sh");
    j.fields["files"] = files({Value::Path("big/a.py"), Value::Path("big/b.py"), Value::Path("big/c.py")});
    EXPECT_EQ(Label(j), "big/a.py +2");
}

// Rule 11.
TEST(LINT001, EvaluationErrorsOfTheFields) {
    auto f = runFields({});
    auto e = Check(f, "lint.sh");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "files");
    EXPECT_NE(e->message.find("\"lint.sh\""), std::string::npos) << e->message;

    f = runFields({Value::Path("a.sh")});
    f["batch"] = Value::Int(0);
    e = Check(f, "lint.sh");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "batch");
    EXPECT_NE(e->message.find("to 0"), std::string::npos) << e->message;

    f = runFields({Value::Path("a.sh")});
    f["batch"] = Value::Int(4);
    f["args"] = strings({"--source-path=${file}"});
    e = Check(f, "lint.sh");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "args");
    EXPECT_NE(e->message.find("\"--source-path=${file}\""), std::string::npos) << e->message;
    // ${file} alone, one file a run, or one file per run: no error.
    f["args"] = strings({"${file}"});
    EXPECT_FALSE(Check(f, "lint.sh"));
    f["args"] = strings({"--source-path=${file}"});
    f["batch"] = Value::Int(1);
    EXPECT_FALSE(Check(f, "lint.sh"));
    f["batch"] = Value::Int(4);
    f["mode"] = Value::String("format");
    EXPECT_FALSE(Check(f, "lint.sh"));
    f["mode"] = Value::String("check");
    f["stdin"] = Value::Bool(true);
    EXPECT_FALSE(Check(f, "lint.sh"));

    f = runFields({Value::Path("gen/x.h"), Value::Generated("gen@c/tree#0", "x.h")});
    e = Check(f, "lint.sh");
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "files");
    EXPECT_NE(e->message.find("\"gen/x.h\""), std::string::npos) << e->message;
    EXPECT_NE(e->message.find("the workspace file gen/x.h"), std::string::npos) << e->message;
    EXPECT_NE(e->message.find("x.h of the task \"gen\""), std::string::npos) << e->message;
}

// Rules 2 to 4, 7 and 8: a job's inputs, outputs and command.
TEST(LINT001, TheCommandOfALintRunJob) {
    auto f = runFields({Value::Path("scripts/a.sh"), Value::Generated("gen@c/tree#0", "x.sh")});
    f["config"] = files({Value::Path("lint.conf")});
    f["config_names"] = strings({".shellcheckrc"});
    jolt::cxx::Context ctx;
    ctx.task_name = "lint.sh";
    ctx.read_file = [](const std::string& p) -> std::optional<std::string> {
        if (p == "scripts/.shellcheckrc" || p == ".shellcheckrc") return std::string("x");
        return std::nullopt;
    };
    auto cmd = jolt::lint::Translate("lint.run", f, ctx);
    ASSERT_TRUE(std::holds_alternative<jolt::cxx::Command>(cmd)) << std::get<std::string>(cmd);
    const auto& c = std::get<jolt::cxx::Command>(cmd);
    std::vector<std::string> inputs;
    for (const auto& in : c.inputs) inputs.push_back(in.producer.empty() ? in.text : in.producer + ":" + in.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"scripts/a.sh", "gen@c/tree#0:x.sh", "lint.conf", "scripts/.shellcheckrc", ".shellcheckrc"}));
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"scripts/a.sh.lint", "gen/x.sh.lint", "scripts/a.sh.lint.xml"}));
    EXPECT_EQ(argList(c.run), (std::vector<std::string>{"<lint.helper>", "--mode=check", "--suite=lint.sh", "--out=<out>", "--report=scripts/a.sh.lint.xml",
                                                         "--file=scripts/a.sh", "--name=scripts/a.sh", "--file=[x.sh]", "--name=gen/x.sh", "--",
                                                         "<host.shellcheck>", "--format=gcc"}));

    f["mode"] = Value::String("format");
    f["stdin"] = Value::Bool(true);
    auto fmt = std::get<jolt::cxx::Command>(jolt::lint::Translate("lint.run", f, ctx));
    EXPECT_EQ(fmt.outputs, (std::vector<std::string>{"scripts/a.sh", "gen/x.sh", "scripts/a.sh.lint.xml"}));
    EXPECT_EQ(argList(fmt.run)[2], "--stdin");

    jolt::cxx::FieldValues r;
    r["reports"] = files({Value::Generated("lint.sh@c/lint#0", "a.lint.xml")});
    auto rep = std::get<jolt::cxx::Command>(jolt::lint::Translate("lint.report", r, ctx));
    EXPECT_EQ(rep.outputs, (std::vector<std::string>{"lint.sh.xml"}));
    EXPECT_TRUE(rep.run.empty());
}

// Rule 6: diff -u's hunks, with three lines of context.
TEST(LINT001, UnifiedDiffOfAFormattedFile) {
    EXPECT_EQ(UnifiedDiff("src/parse.cpp", "same\n", "same\n"), "");
    EXPECT_EQ(UnifiedDiff("src/parse.cpp", "// One.\n// Two.\nint  x;\n// Four.\n// Five.\n", "// One.\n// Two.\nint x;\n// Four.\n// Five.\n"),
              "--- a/src/parse.cpp\n+++ b/src/parse.cpp\n@@ -1,5 +1,5 @@\n // One.\n // Two.\n-int  x;\n+int x;\n // Four.\n // Five.\n");
    // Two changes far apart: two hunks; near each other: one.
    std::string before, after;
    for (int k = 1; k <= 20; ++k) {
        before += std::format("l{}\n", k);
        after += k == 2 ? "L2\n" : k == 18 ? "L18\n" : std::format("l{}\n", k);
    }
    EXPECT_EQ(UnifiedDiff("f", before, after), "--- a/f\n+++ b/f\n@@ -1,5 +1,5 @@\n l1\n-l2\n+L2\n l3\n l4\n l5\n"
                                               "@@ -15,6 +15,6 @@\n l15\n l16\n l17\n-l18\n+L18\n l19\n l20\n");
    after.clear();
    for (int k = 1; k <= 20; ++k) after += k == 2 ? "L2\n" : k == 9 ? "L9\n" : std::format("l{}\n", k);
    EXPECT_EQ(UnifiedDiff("f", before, after),
              "--- a/f\n+++ b/f\n@@ -1,12 +1,12 @@\n l1\n-l2\n+L2\n l3\n l4\n l5\n l6\n l7\n l8\n-l9\n+L9\n l10\n l11\n l12\n");
    // Lines added to an empty file, and a last line without a newline.
    EXPECT_EQ(UnifiedDiff("e", "", "a\nb\n"), "--- a/e\n+++ b/e\n@@ -0,0 +1,2 @@\n+a\n+b\n");
    EXPECT_EQ(UnifiedDiff("n", "a\nb", "a\nb\n"), "--- a/n\n+++ b/n\n@@ -1,2 +1,2 @@\n a\n-b\n\\ No newline at end of file\n+b\n");
    // Lines inserted and deleted.
    EXPECT_EQ(UnifiedDiff("i", "a\nb\nc\n", "a\nx\nb\n"), "--- a/i\n+++ b/i\n@@ -1,3 +1,3 @@\n a\n+x\n b\n-c\n");
    // As diff -u writes a range: a count of 1 is left out with its comma,
    // and an empty range has the line before it and a count of 0.
    EXPECT_EQ(UnifiedDiff("s", "a\n", "b\n"), "--- a/s\n+++ b/s\n@@ -1 +1 @@\n-a\n+b\n");
    EXPECT_EQ(UnifiedDiff("s", "a\n", "x\na\n"), "--- a/s\n+++ b/s\n@@ -1 +1,2 @@\n+x\n a\n");
    EXPECT_EQ(UnifiedDiff("s", "a\nb\n", "a\n"), "--- a/s\n+++ b/s\n@@ -1,2 +1 @@\n a\n-b\n");
    EXPECT_EQ(UnifiedDiff("s", "a\n", ""), "--- a/s\n+++ b/s\n@@ -1 +0,0 @@\n-a\n");
    EXPECT_EQ(UnifiedDiff("s", "x", "y"), "--- a/s\n+++ b/s\n@@ -1 +1 @@\n-x\n\\ No newline at end of file\n+y\n\\ No newline at end of file\n");
}

// Rules 4 and 13: the presets' programs are builtin host programs, without
// dirs, that a workspace may define itself.
TEST(LINT001, BuiltinHostPrograms) {
    for (const char* name : {"clang-format", "shellcheck", "ruff", "gofmt", "rustfmt"}) {
        auto h = FallbackHost(name);
        ASSERT_TRUE(h) << name;
        EXPECT_EQ(h->name, name);
        ASSERT_TRUE(h->evaluated_dirs);
        EXPECT_TRUE(h->evaluated_dirs->empty());
    }
    EXPECT_FALSE(FallbackHost("clang-tidy"));
}

namespace {

// The lint helper run in this process on files in a directory of its own,
// with the test program as the program.
class LintHelperTest : public ::testing::Test {
protected:
    std::string base;
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "lint-helper-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        MkdirAll(Join(base, "out"));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    std::string file(const std::string& name, const std::string& text) {
        WriteFile(Join(base, name), text);
        return Join(base, name);
    }
    int helper(std::vector<std::string> options, std::vector<std::string> program) {
        std::vector<std::string> args{"jolt-lint"};
        for (auto& o : options) args.push_back(std::move(o));
        args.push_back("--out=" + Join(base, "out"));
        args.push_back("--report=r.xml");
        args.push_back("--suite=t");
        args.push_back("--");
        args.push_back(HelperProgram());
        args.push_back("__jolt-test");
        for (auto& p : program) args.push_back(std::move(p));
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        return ProgramMain(static_cast<int>(args.size()), argv.data()).value_or(-1);
    }
    std::string report() { return ReadFile(Join(base, "out/r.xml")); }
};

}  // namespace

// Rule 6: a formatter whose output is the file passes; the formatted file
// is in the output.
// Rule 6: the hunks are the ones diff -u writes, compared with its output
// (without its header lines, which hold timestamps).
TEST_F(LintHelperTest, LINT001_UnifiedDiffIsTheOneDiffWrites) {
    auto diff = OnPath("diff");
    if (!diff) GTEST_SKIP() << "diff isn't on PATH";
    auto numbered = [](int n, auto&& line) {
        std::string s;
        for (int k = 1; k <= n; ++k) s += line(k);
        return s;
    };
    auto plain = [](int k) { return std::format("l{}\n", k); };
    const std::string ten = numbered(10, plain);
    const std::vector<std::pair<std::string, std::string>> cases{
        {"a\n", "b\n"},                                                                          // a single line changed
        {ten, numbered(10, [](int k) { return k == 5 ? std::string("L5\n") : std::format("l{}\n", k); })},  // a line changed in the middle
        {ten, "new\n" + ten},                                                                     // insertion at the start
        {"a\n", "x\na\n"},                                                                        // insertion at the start of one line
        {ten, numbered(9, plain)},                                                                // deletion at the end
        {"a\nb\n", "a\n"},                                                                        // deletion at the end, one line left
        {ten, ten + "l11\n"},                                                                     // insertion at the end
        {"a\nb", "a\nb\n"},                                                                       // a file without a trailing newline
        {"a\nb\n", "a\nb"},                                                                       // ... and a formatted content without one
        {"x", "y"},                                                                              // both without one
        {numbered(12, plain), numbered(12, [](int k) { return k == 12 ? std::string("l12") : std::format("l{}\n", k); })},
        {"", "a\n"},                                                                              // empty ranges
        {"", "a\nb\n"},
        {"a\n", ""},
        {numbered(20, plain), numbered(20, [](int k) { return k == 2 ? std::string("L2\n") : k == 18 ? std::string("L18\n") : std::format("l{}\n", k); })},
    };
    auto withoutHeader = [](const std::string& d) {
        const std::size_t first = d.find('\n');
        const std::size_t second = first == std::string::npos ? first : d.find('\n', first + 1);
        return second == std::string::npos ? std::string() : d.substr(second + 1);
    };
    int n = 0;
    for (const auto& [before, after] : cases) {
        ++n;
        const std::string a = file(std::format("before{}", n), before), b = file(std::format("after{}", n), after);
        std::string written;
        jolt::ident::OutputOptions o;
        o.with_stderr = false;
        o.failed_output = &written;
        auto same = jolt::ident::Output({*diff, "-u", a, b}, o);
        ASSERT_FALSE(same) << "case " << n;  // diff exits with 1: the files differ
        ASSERT_TRUE(written.starts_with("--- ")) << "case " << n << ": " << written;
        const std::string ours = UnifiedDiff("f", before, after);
        EXPECT_EQ(withoutHeader(ours), withoutHeader(written)) << "case " << n;
        EXPECT_TRUE(ours.starts_with("--- a/f\n+++ b/f\n")) << "case " << n;
    }
}

TEST_F(LintHelperTest, LINT001_AFormatterThatChangesNothingPasses) {
    const std::string a = file("a.txt", "one\ntwo\n");
    EXPECT_EQ(helper({"--mode=format", "--file=" + a, "--name=a.txt"}, {"read", "${file}"}), 0);
    EXPECT_EQ(ReadFile(Join(base, "out/a.txt")), "one\ntwo\n");
    EXPECT_NE(report().find("<testcase name=\"a.txt\" classname=\"lint.format\"/>"), std::string::npos) << report();
    EXPECT_TRUE(FailedFiles(report()).empty());
}

// Rule 6: output that differs fails the file with "not formatted"; with
// --stdin the file is on the program's standard input.
TEST_F(LintHelperTest, LINT001_AFormatterThatChangesTheFileFailsIt) {
    const std::string a = file("a.txt", "one\n");
    const std::string b = file("b.txt", "fixed\n");
    EXPECT_EQ(helper({"--mode=format", "--stdin", "--file=" + a, "--name=a.txt", "--file=" + b, "--name=b.txt"}, {"exit", "fixed", "", "0"}), 1);
    EXPECT_EQ(ReadFile(Join(base, "out/a.txt")), "fixed\n");
    EXPECT_EQ(FailedFiles(report()), (std::vector<std::string>{"a.txt"}));
    EXPECT_NE(report().find("message=\"not formatted\""), std::string::npos) << report();
    EXPECT_NE(report().find("-one\n+fixed"), std::string::npos) << report();
}

// Rule 5: of a failed run on a batch, the files its output names failed,
// or all of them if it names none; mode check writes the .lint files.
TEST_F(LintHelperTest, LINT001_AFailedRunFailsTheFilesItsOutputNames) {
    const std::string a = file("a.sh", "a\n");
    const std::string b = file("b.sh", "b\n");
    EXPECT_EQ(helper({"--mode=check", "--file=" + a, "--name=a.sh", "--file=" + b, "--name=b.sh"}, {"exit", a + ":1:1: bad", "", "1"}), 1);
    EXPECT_EQ(FailedFiles(report()), (std::vector<std::string>{"a.sh"}));
    EXPECT_NE(report().find("message=\"exit status 1\""), std::string::npos) << report();
    EXPECT_TRUE(Exists(Join(base, "out/a.sh.lint")));
    EXPECT_TRUE(Exists(Join(base, "out/b.sh.lint")));

    EXPECT_EQ(helper({"--mode=check", "--file=" + a, "--name=a.sh", "--file=" + b, "--name=b.sh"}, {"exit", "something failed", "", "2"}), 1);
    EXPECT_EQ(FailedFiles(report()), (std::vector<std::string>{"a.sh", "b.sh"}));

    EXPECT_EQ(helper({"--mode=check", "--file=" + a, "--name=a.sh", "--file=" + b, "--name=b.sh"}, {"exit", "", "", "0"}), 0);
    EXPECT_TRUE(FailedFiles(report()).empty());
    EXPECT_NE(report().find("tests=\"2\" failures=\"0\""), std::string::npos) << report();
}

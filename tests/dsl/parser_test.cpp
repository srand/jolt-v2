// Tests of the recipe parser (DSL-001). Scenario tests are named after the
// scenario IDs.
#include "dsl/parser.hpp"

#include "dsl/corpus.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace jolt::dsl;

namespace {

ParseResult parse(std::string path, std::string text) {
    return Parse(SourceFile{path, std::move(text), KindOf(path)});
}

// Parses text that must have no syntax error and returns its dump.
std::string dump(std::string path, std::string text) {
    auto r = parse(path, std::move(text));
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    return Dump(*r.file);
}

SyntaxError error(std::string path, std::string text) {
    auto r = parse(path, std::move(text));
    if (!r.error) {
        ADD_FAILURE() << "expected a syntax error in:\n" << text;
        return {};
    }
    return *r.error;
}

}  // namespace

// ---- scenarios

TEST(DSL001, S01_WellFormedRecipeParses) {
    EXPECT_EQ(dump("app/jolt.build", R"(# The application
task app {
  sources = ["main.cpp"]
  defines = { LEVEL = "2" }
}
)"),
              R"((task app (= sources (list "main.cpp")) (= defines (map (LEVEL "2")))))");
}

TEST(DSL001, S02_SyntaxErrorNamesFileLineColumn) {
    auto e = error("app/jolt.build", "task app {\n  # sources\n  sources = [\"main.cpp\"\n  defines = []\n}\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_EQ(e.pos.col, 24);  // just after "main.cpp"
    EXPECT_NE(e.message.find("\"]\""), std::string::npos) << e.message;
    EXPECT_EQ(e.String().rfind("app/jolt.build:3:24: ", 0), 0u) << e.String();
}

TEST(DSL001, S04_RuleMayNotBeDefinedInRecipe) {
    auto e = error("app/jolt.build", "task app {\n}\n\n\n\n\nrule mine { }\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 7);
    EXPECT_NE(e.message.find(".rules file"), std::string::npos) << e.message;
}

TEST(DSL001, S05_TwoStatementsOnOneLineAreAnError) {
    auto e = error("app/jolt.build", "task app {\n  sources = [\"main.cpp\"]  defines = [\"X\"]\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 27);  // "defines"
    EXPECT_NE(e.message.find("its own line"), std::string::npos) << e.message;
}

TEST(DSL001, S06_AnUnknownEscapeInAStringIsASyntaxError) {
    auto e = error("app/jolt.build", "task app {\n  # 2\n  cxx.defines = [\"A\\qB\"]\n}\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_EQ(e.pos.col, 20);  // "\q"
    for (const char* esc : {"\\q", "\\\"", "\\\\", "\\n", "\\t", "\\$"}) EXPECT_NE(e.message.find(esc), std::string::npos) << esc << ": " << e.message;
}

TEST(DSL001, S08_ADottedMapKeyWrittenAsANameIsASyntaxError) {
    auto e = error("app/jolt.build", "task app {\n  # 2\n  # 3\n  cxx.defines = [\"X\"] + [for k in { a.b = \"1\" }: k]\n}\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_EQ(e.pos.col, 38);  // the "."
    EXPECT_NE(e.message.find("expected \"=\" after \"a\""), std::string::npos) << e.message;
}

TEST(DSL001, S10_AnInterpolationInAMapKeyIsASyntaxError) {
    auto e = error("app/jolt.build", "task app {\n  # 2\n  # 3\n  cxx.defines = [for k in { \"lib${name}\" = \"1\" }: k]\n}\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_EQ(e.pos.col, 29);  // the key
    EXPECT_NE(e.message.find("map comprehension"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("{for x in xs: key = value}"), std::string::npos) << e.message;
    // Also in a key written as a name.
    e = error("app/jolt.build", "task app {\n  x = { lib${name} = \"1\" }\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 9);
    EXPECT_NE(e.message.find("map comprehension"), std::string::npos) << e.message;
}

// ---- rules of DSL-001 that the scenarios don't pin down

TEST(DSL001, OneStatementBlockMayBeOnOneLine) {
    EXPECT_EQ(dump("jolt.workspace", "workspace {\n  cache { url = \"https://c:9090\" }\n}\n"),
              R"((workspace (cache (= url "https://c:9090"))))");
}

TEST(DSL001, OneLineBlockWithTwoStatementsIsAnError) {
    auto e = error("jolt.workspace", "config c { os = \"linux\"\n  arch = \"amd64\"\n}\n");
    EXPECT_EQ(e.pos.line, 1);
    EXPECT_EQ(e.pos.col, 12);
    EXPECT_NE(e.message.find("its own line"), std::string::npos);
}

TEST(DSL001, ClassBlocksBelongInClassesFiles) {
    auto e = error("app/jolt.build", "class lib {\n}\n");
    EXPECT_NE(e.message.find(".classes file"), std::string::npos) << e.message;
}

TEST(DSL001, OtherTopLevelStatementsAreRefusedInRecipes) {
    auto e = error("app/jolt.build", "x = 1\n");
    EXPECT_NE(e.message.find("only task, component, preset and override blocks"), std::string::npos) << e.message;  // DSL-020, DSL-028
}

TEST(DSL001, RulesMayBeDefinedInRulesFiles) {
    EXPECT_EQ(dump("build/rules/x.rules", "rule mine {\n}\n"), "(rule mine)");
}

TEST(DSL001, CommentsRunToTheEndOfTheLine) {
    EXPECT_EQ(dump("a/jolt.build", "# x\ntask a { # y\n  # z\n  s = 1 # w\n}\n# end\n"), "(task a (= s 1))");
}

TEST(DSL001, StringsInterpolateExpressions) {
    auto r = parse("a.rules", "rule r {\n  outputs = [\"${p.stem}.pb.cc\"]\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    const Expr& s = *r.file->stmts[0].body->stmts[0].value->args[0];
    ASSERT_EQ(s.parts.size(), 2u);
    ASSERT_TRUE(s.parts[0].expr);
    EXPECT_EQ(Dump(*s.parts[0].expr), "(. p stem)");
    EXPECT_EQ(s.parts[1].text, ".pb.cc");
}

TEST(DSL001, ErrorsInsideInterpolationHaveTheirPositionInTheFile) {
    auto e = error("a.rules", "rule r {\n  x = \"ab${p +}\"\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 15);  // the "}" after "+"
}

TEST(DSL001, UnknownEscapeIsAnError) {
    auto e = error("a.rules", "rule r {\n  x = \"a\\qb\"\n}\n");
    EXPECT_EQ(e.pos.col, 9);
    EXPECT_NE(e.message.find("unknown escape"), std::string::npos);
}

TEST(DSL001, ListsAndMaps) {
    EXPECT_EQ(dump("a/jolt.build", "task a {\n  x = [1, 2,]\n  y = {}\n  z = { a = 1, \"b c\" = 2 }\n}\n"),
              R"((task a (= x (list 1 2)) (= y (map)) (= z (map (a 1) ("b c" 2)))))");
}

TEST(DSL001, MissingBraceAfterKeywordSaysWhatWasExpected) {
    auto e = error("a/jolt.build", "task a {\n  sources [\"a.cpp\"]\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("\"=\""), std::string::npos) << e.message;
}

TEST(DSL001, UnclosedBlockIsReportedAtTheEnd) {
    auto e = error("a/jolt.build", "task a {\n  x = 1\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("\"}\""), std::string::npos) << e.message;
}

TEST(DSL001, Expressions) {
    EXPECT_EQ(dump("a/jolt.build", R"(task lib {
  param backend: string in ["epoll", "iocp"] = config.os == "windows" ? "iocp" : "epoll"
  param defines: list<string> per_file
  param m: map<string, int> = {}
  x = !debug && a || "b" in xs
  y = [for s in sources if s.ext == ".cpp": s.stem]
  z = glob("src/*.cpp") + ["x.cpp"]
  w = (a)
}
)"),
              "(task lib"
              " (param backend string in (list \"epoll\" \"iocp\") = (? (== (. config os) \"windows\") \"iocp\" \"epoll\"))"
              " (param defines list<string> per_file)"
              " (param m map<string, int> = (map))"
              " (= x (|| (&& (! debug) a) (in \"b\" xs)))"
              " (= y (for s sources (== (. s ext) \".cpp\") (. s stem)))"
              " (= z (+ (call glob \"src/*.cpp\") (list \"x.cpp\")))"
              " (= w (paren a)))");
}

TEST(DSL001, DependencyForms) {
    EXPECT_EQ(dump("a/jolt.build", R"(task app {
  requires = [lib { debug = true }, firmware@cortex-m4-gcc, private zlib@x, fw@arm { debug = true }, codegen@exec]
}
)"),
              "(task app (= requires (list (bind lib (debug true)) (at firmware cortex-m4-gcc) (private (at zlib x))"
              " (bind (at fw arm) (debug true)) (at codegen exec))))");
}

// A tool names its configuration the same way (DSL-007, DSL-008).
TEST(DSL007, ToolNamesItsConfigurationWithAt) {
    EXPECT_EQ(dump("x.rules", "rule r {\n  tool protoc = task protoc@exec\n}\n"), "(rule r (tool protoc (at protoc exec)))");
}

// Brackets right after a name are always an index, so the older
// [config = <name>] is no longer valid syntax (DSL-003, DSL-007).
TEST(DSL003, BracketsAfterANameAreAnIndexNotAttributes) {
    auto r = parse("app/jolt.build", "task app {\n  requires = [firmware [config = cortex-m4-gcc]]\n}\n");
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->pos.line, 2);
}

TEST(DSL001, Quantities) {
    EXPECT_EQ(dump("a.rules", "rule r {\n  job {\n    resources {\n      memory = 12 GiB\n      timeout = 30 min\n      cpus = 8\n    }\n  }\n}\n"),
              "(rule r (job (resources (= memory (qty 12 GiB)) (= timeout (qty 30 min)) (= cpus 8))))");
}

TEST(DSL001, NamePatternsAsTaskNames) {
    auto r = parse("x.classes", "class c {\n  task ${name}.valgrind {\n  }\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    EXPECT_EQ(Dump(*r.file), "(class c (task (. ${name} valgrind)))");
    const Expr& label = *r.file->stmts[0].body->stmts[0].label;
    ASSERT_EQ(label.args[0]->parts.size(), 1u);
    EXPECT_EQ(Dump(*label.args[0]->parts[0].expr), "name");
}

TEST(DSL001, CommentsAndBlankLinesAreKept) {
    auto r = parse("a/jolt.build", "# head\ntask a {\n  x = 1 # one\n\n  # two\n  y = [\n    1, # first\n    2,\n  ]\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    const Stmt& t = r.file->stmts[0];
    ASSERT_EQ(t.trivia.comments.size(), 1u);
    EXPECT_EQ(t.trivia.comments[0].text, " head");
    const auto& body = t.body->stmts;
    ASSERT_EQ(body.size(), 2u);
    ASSERT_TRUE(body[0].trivia.trailing);
    EXPECT_EQ(body[0].trivia.trailing->text, " one");
    EXPECT_TRUE(body[1].trivia.blank_before);
    ASSERT_EQ(body[1].trivia.comments.size(), 1u);
    const Expr& list = *body[1].value;
    EXPECT_TRUE(list.multiline);
    ASSERT_EQ(list.item_trivia.size(), 2u);
    ASSERT_TRUE(list.item_trivia[0].trailing);
    EXPECT_EQ(list.item_trivia[0].trailing->text, " first");
    EXPECT_TRUE(r.file->stray.empty());
}

// ---- every recipe snippet of the approved requirements parses

TEST(DSL001, RequirementSnippetsParse) {
    for (const auto& s : corpus::snippets) {
        auto r = parse(s.path, s.text);
        EXPECT_FALSE(r.error) << (r.error ? r.error->String() : "") << "\nin:\n" << s.text;
    }
}

TEST(DSL001, IndexesAndMapComprehensionsParse) {
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  x = l[0]\n}\n"), "(task app (= x (index l 0)))");
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  x = {for p in l if c: p = v}\n}\n"), "(task app (= x (mapfor p l c p v)))");
    // Brackets after a name are always an index (DSL-003).
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  x = t [n]\n}\n"), "(task app (= x (index t n)))");
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  x = t[n]\n}\n"), "(task app (= x (index t n)))");
}

// A param name, and the name provides adds to, may be dotted (DSL-008).
TEST(DSL008, ParamAndProvidesNamesMayBeDotted) {
    EXPECT_EQ(dump("x.rules", "rule r {\n  param cxx.std: string = \"c++20\"\n  provide cxx.sources += outputs(\".pb.cc\")\n  x = cxx.std\n}\n"),
              "(rule r (param cxx.std string = \"c++20\") (provide cxx.sources += (call outputs \".pb.cc\")) (= x (. cxx std)))");
}

// provides, the earlier spelling of provide, still parses as provide,
// with the same meaning (DSL-008).
TEST(DSL008, TheEarlierSpellingProvidesParsesAsProvide) {
    EXPECT_EQ(dump("x.rules", "rule r {\n  provides sources += outputs(\".pb.cc\")\n}\n"),
              dump("x.rules", "rule r {\n  provide sources += outputs(\".pb.cc\")\n}\n"));
    EXPECT_EQ(dump("x.rules", "rule r {\n  provides dir = outputs(\"tree/\")[0]\n}\n"),
              "(rule r (provide dir = (index (call outputs \"tree/\") 0)))");
}

// ---- rule results (DSL-008, DSL-020)

TEST(DSL008Syntax, AUseAssignedToASymbol) {
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  pp = use rule.cxx.preprocess { sources = [\"a.cpp\"] }\n}\n"),
              "(task app (use pp rule.cxx.preprocess (= sources (list \"a.cpp\"))))");
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  use rule.cxx.preprocess\n}\n"), "(task app (use rule.cxx.preprocess))");
    // An assignment of a name is still an assignment.
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  use = 1\n  inherit = 2\n  family = 3\n}\n"), "(task app (= use 1) (= inherit 2) (= family 3))");
}

TEST(DSL008Syntax, InheritNoneAndList) {
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  use rule.cxx.library {\n    inherit none\n  }\n}\n"), "(task app (use rule.cxx.library (inherit none)))");
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  use rule.cxx.library {\n    inherit [std, warnings]\n  }\n}\n"),
              "(task app (use rule.cxx.library (inherit std warnings)))");
    auto e = error("app/jolt.build", "task app {\n  inherit none\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("inherit"), std::string::npos);
    EXPECT_NE(e.message.find("use block"), std::string::npos);
    EXPECT_EQ(error("app/jolt.build", "task app {\n  use rule.x {\n    inherit std\n  }\n}\n").pos.line, 3);
}

// param <name>: <type> from <address> declares a rule param's task-scope
// address, right after its type (DSL-008).
TEST(DSL008Syntax, AParamFromAnAddress) {
    EXPECT_EQ(dump("x.rules", "rule tidy.run {\n  param defines: list<string> from cxx.defines = [] per_file\n}\n"),
              "(rule (. tidy run) (param defines list<string> from cxx.defines = (list) per_file))");
    EXPECT_EQ(dump("x.rules", "rule tidy.run {\n  param std: string from cxx.std in [\"c++20\"]\n}\n"),
              "(rule (. tidy run) (param std string from cxx.std in (list \"c++20\")))");
    // One part parses; CollectRules reports it with the rule's file.
    EXPECT_EQ(dump("x.rules", "rule tidy.run {\n  param defines: list<string> from defines\n}\n"),
              "(rule (. tidy run) (param defines list<string> from defines))");
    // It belongs to a rule's param.
    auto e = error("app/jolt.build", "task app {\n  param filter: string from cxx.filter = \"*\"\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("rule's param"), std::string::npos) << e.message;
}

TEST(DSL008Syntax, PresetInAUseBlock) {
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  use rule.cxx.library {\n    use preset.std\n  }\n}\n"),
              "(task app (use rule.cxx.library (use preset.std)))");
}

// ---- names (DSL-004, DSL-005)

// A definition's name may have parts that start with a digit: evaluation
// reports them against the naming rule, with the name and the part.
TEST(DSL004Parser, DefinitionNamesMayHavePartsThatStartWithADigit) {
    EXPECT_EQ(dump("gfx/jolt.build", "task gfx.2d {\n}\n"), "(task (. gfx 2d))");
    EXPECT_EQ(dump("gfx/jolt.build", "task gfx.2 {\n}\n"), "(task (. gfx 2))");
    EXPECT_EQ(dump("x.rules", "rule 3d {\n}\n"), "(rule 3d)");
    EXPECT_EQ(dump("jolt.workspace", "config 64bit-gcc {\n}\n"), "(config 64bit-gcc)");
}

// Hyphens are lexed into names; evaluation decides where they are allowed.
TEST(DSL004Parser, HyphensInDefinitionNamesParse) {
    EXPECT_EQ(dump("net/jolt.build", "task net-utils {\n}\n"), "(task net-utils)");
}

// Anywhere else, a name that starts with a digit is a number followed by a
// letter, as before.
TEST(DSL004Parser, ANumberFollowedByALetterIsAnErrorElsewhere) {
    for (std::string text : {"task a {\n  x = 2d\n}\n", "task a {\n  2d = 1\n}\n", "task a {\n  requires = [b@64bit]\n}\n", "task a {\n  x = b.2d\n}\n",
                             "task a {\n  x = 4GiB\n}\n", "task a : 2d {\n}\n", "syslib 3ssl {\n}\n"}) {
        SCOPED_TRACE(text);
        auto e = error(text.starts_with("syslib") ? "x.rules" : "a/jolt.build", text);
        EXPECT_NE(e.message.find("after a number: expected a space"), std::string::npos) << e.String();
    }
    auto e = error("a/jolt.build", "task a {\n  x = 22d\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 9);  // the "d"
}

// A configuration's name after "@" may have parts joined by "." (DSL-005).
TEST(DSL005Parser, AConfigurationAfterAtMayBeDotted) {
    EXPECT_EQ(dump("a/jolt.build", "task a {\n  requires = [b@linux.amd64-gcc]\n}\n"), "(task a (= requires (list (at b linux.amd64-gcc))))");
}

// The path operator / applies left to right and binds tighter than +, the
// comparisons and the logical operators, and looser than member access,
// calls and indexes (DSL-002).
TEST(DSL002, ThePathOperatorIsLeftAssociativeAndBindsTighterThanPlus) {
    EXPECT_EQ(dump("a/jolt.build", R"(task t {
  a = p / "a" / "b"
  b = [p / "a"] + [src.download.dir / "c/d"]
  c = p / "a" == q && r / "b" in xs
  d = xs[0] / "a"
  e = (p / "a").name
  f = c ? p / "x" : q
  g = p / "a" + q
}
)"),
              "(task t"
              " (= a (/ (/ p \"a\") \"b\"))"
              " (= b (+ (list (/ p \"a\")) (list (/ (. (. src download) dir) \"c/d\"))))"
              " (= c (&& (== (/ p \"a\") q) (in (/ r \"b\") xs)))"
              " (= d (/ (index xs 0) \"a\"))"
              " (= e (. (paren (/ p \"a\")) name))"
              " (= f (? c (/ p \"x\") q))"
              " (= g (+ (/ p \"a\") q)))");
}

TEST(DSL002, AMissingRightSideOfThePathOperatorIsASyntaxError) {
    auto e = error("a/jolt.build", "task t {\n  a = p /\n}\n");
    EXPECT_EQ(e.pos.line, 2);
}

// param <name>: int in <min>..<max> declares the param's range (DSL-043):
// either bound may be left out, not both, and each is an int literal.
TEST(DSL043Parser, ARangeAfterInIsParsedWithItsBounds) {
    EXPECT_EQ(dump("lib/jolt.build", "task lib {\n  param jobs: int in 1..64 = 4\n  param level: int in ..9\n  param retries: int? in 1.. = none\n}\n"),
              "(task lib (param jobs int in 1..64 = 4) (param level int in ..9) (param retries int? in 1.. = none))");
    // White space around .. is accepted, and a rule's param has one too.
    EXPECT_EQ(dump("x.rules", "rule r {\n  param n: int from cxx.n in 1 .. 3 = 2 per_file\n  param m: int in 5 ..\n  x = 1\n}\n"),
              "(rule r (param n int from cxx.n in 1..3 = 2 per_file) (param m int in 5..) (= x 1))");
    // A list of allowed values is still an expression.
    EXPECT_EQ(dump("lib/jolt.build", "task lib {\n  param width: int in [8, 16]\n}\n"), "(task lib (param width int in (list 8 16)))");
}

TEST(DSL043Parser, AMalformedRangeIsASyntaxError) {
    auto err = [](const std::string& line) { return "error: " + error("lib/jolt.build", "task lib {\n" + line + "\n}\n").String(); };
    EXPECT_EQ(err("  param jobs: int in .. = 4"), "error: lib/jolt.build:2:22: a range needs a bound: <min>..<max>, <min>.. or ..<max>, as in 1..64, 1.. or ..64");
    EXPECT_EQ(err("  param jobs: int in .."), "error: lib/jolt.build:2:22: a range needs a bound: <min>..<max>, <min>.. or ..<max>, as in 1..64, 1.. or ..64");
    EXPECT_EQ(err("  param jobs: int in 1..cpus"), "error: lib/jolt.build:2:25: a bound of a range is an int literal, as in 1..64");
    EXPECT_EQ(err("  param jobs: int in 1..\"8\""), "error: lib/jolt.build:2:25: a bound of a range is an int literal, as in 1..64");
    EXPECT_EQ(err("  param jobs: int in cpus..8"), "error: lib/jolt.build:2:26: a bound of a range is an int literal, as in 1..64");
    EXPECT_EQ(err("  param jobs: int in [1..8]"), "error: lib/jolt.build:2:24: a range, as 1..9, is written only after in in a param's declaration: param jobs: int in 1..9");
    // In an expression: the language has no ranges there.
    EXPECT_EQ(err("  let small = level in 1..9"), "error: lib/jolt.build:2:25: a range, as 1..9, is written only after in in a param's declaration: param jobs: int in 1..9");
    EXPECT_EQ(err("  x = a..b"), "error: lib/jolt.build:2:8: a range, as 1..9, is written only after in in a param's declaration: param jobs: int in 1..9");
}

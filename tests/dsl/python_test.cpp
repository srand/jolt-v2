// Unit tests of a job's run written in Python (DSL-025): the end of a
// python { ... } block, its dedented code, parsing, the canonical format and
// the job it makes.
#include "dsl/format.hpp"
#include "dsl/lexer.hpp"
#include "dsl/parser.hpp"
#include "dsl/python.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::dsl;

namespace {

// The code of a block that starts with text, up to its closing "}"; or
// "unclosed".
std::string block(const std::string& text) {
    auto end = ScanPython(text);
    if (!end) return "unclosed";
    return text.substr(0, *end);
}

std::string format(const std::string& text) {
    auto r = Format(SourceFile{"rules/gen.rules", text, FileKind::rules});
    if (auto* err = std::get_if<SyntaxError>(&r)) return "error: " + err->String();
    return std::get<std::string>(r);
}

std::string dump(const std::string& text) {
    auto r = Parse(SourceFile{"rules/gen.rules", text, FileKind::rules});
    if (r.error) return "error: " + r.error->String();
    return Dump(*r.file);
}

std::string lines(const std::vector<Value>& vs) {
    std::string s;
    for (const auto& v : vs) s += v.String() + "\n";
    return s;
}

}  // namespace

// ---- the end of the block (rule 2)

TEST(DSL025Scan, EndsAtTheBraceThatClosesTheBlock) {
    EXPECT_EQ(block(" print(1) } more"), " print(1) ");
    EXPECT_EQ(block("} x"), "");
}

TEST(DSL025Scan, DictLiteralsNest) {
    EXPECT_EQ(block(R"( d = {"a": {"b": 1}}; e = {} })"), R"( d = {"a": {"b": 1}}; e = {} )");
}

TEST(DSL025Scan, BracesInStringsDontCount) {
    EXPECT_EQ(block(R"( s = "}"; t = '{'; u = "\"}" })"), R"( s = "}"; t = '{'; u = "\"}" )");
}

TEST(DSL025Scan, TheScenariosCode) {
    // DSL-025-S03 as written.
    EXPECT_EQ(block(R"( d = {"a": "{"}; print(f"{d['a']}}") } more)"), R"( d = {"a": "{"}; print(f"{d['a']}}") )");
}

TEST(DSL025Scan, FStringReplacementFieldsAreCode) {
    // Doubled braces are text; a field is code, with strings of its own.
    EXPECT_EQ(block(R"( f"{{" } )"), R"( f"{{" )");
    EXPECT_EQ(block(R"( f"{x}}}" } )"), R"( f"{x}}}" )");
    EXPECT_EQ(block(R"( f"{d['}']}" } )"), R"( f"{d['}']}" )");
    // PEP 701: the field may use the f-string's own quote.
    EXPECT_EQ(block(R"( f"{d["}"]}" } )"), R"( f"{d["}"]}" )");
    // A format spec, with a field of its own.
    EXPECT_EQ(block(R"( f"{x:>{w}}" } )"), R"( f"{x:>{w}}" )");
    EXPECT_EQ(block(R"( f"{ {'a': 1}['a'] }" } )"), R"( f"{ {'a': 1}['a'] }" )");
    // A t-string (PEP 750) has fields too; prefixes in any case.
    EXPECT_EQ(block(R"( t"{x}" + Rf'{y}' + FR"{{" } )"), R"( t"{x}" + Rf'{y}' + FR"{{" )");
}

TEST(DSL025Scan, TripleQuotedStringsSpanLines) {
    EXPECT_EQ(block("\n s = \"\"\"}\n{\"\"\"\n t = '''\n}'''\n}"), "\n s = \"\"\"}\n{\"\"\"\n t = '''\n}'''\n");
    EXPECT_EQ(block(" s = \"\"\"a \"\" } \"\"\" }"), " s = \"\"\"a \"\" } \"\"\" ");
}

TEST(DSL025Scan, PrefixedStrings) {
    EXPECT_EQ(block(R"( a = rb"}" + Br'{' + u"}" + r"\"}" })"), R"( a = rb"}" + Br'{' + u"}" + r"\"}" )");
    // A name that isn't a prefix before a string is a name.
    EXPECT_EQ(block(R"( x = x if"}" else 1 })"), R"( x = x if"}" else 1 )");
}

TEST(DSL025Scan, BracesInCommentsDontCount) {
    EXPECT_EQ(block("\n  # } not the end\n  x = 1  # {\n}"), "\n  # } not the end\n  x = 1  # {\n");
}

TEST(DSL025Scan, UnclosedBlocks) {
    EXPECT_EQ(block(" x = {1: 2"), "unclosed");
    EXPECT_EQ(block(" x = 1"), "unclosed");
    EXPECT_EQ(block(" s = \"\"\"}"), "unclosed");
    EXPECT_EQ(block(" s = f\"{x"), "unclosed");
    EXPECT_EQ(block(" # }"), "unclosed");
}

TEST(DSL025Scan, AStringEndsAtItsLineUnlessTripleQuoted) {
    // As Python reports an unterminated string, the block goes on after it.
    EXPECT_EQ(block(" s = \"abc\n}"), " s = \"abc\n");
}

// ---- dedenting (rule 2)

TEST(DSL025Dedent, CommonIndentationIsRemoved) {
    EXPECT_EQ(DedentPython("\n    if x:\n        y()\n\n    z()\n  "), (std::vector<std::string>{"if x:", "    y()", "", "z()"}));
}

TEST(DSL025Dedent, OneLineBlocks) {
    EXPECT_EQ(DedentPython(" print(1) "), (std::vector<std::string>{"print(1)"}));
    EXPECT_EQ(DedentPython(""), (std::vector<std::string>{}));
    EXPECT_EQ(DedentPython("   "), (std::vector<std::string>{}));
}

TEST(DSL025Dedent, CodeOnTheOpeningLine) {
    EXPECT_EQ(DedentPython(" a = 1\n      b = 2\n      c = 3\n    "), (std::vector<std::string>{"a = 1", "b = 2", "c = 3"}));
}

TEST(DSL025Dedent, TabsAndCarriageReturns) {
    EXPECT_EQ(DedentPython("\r\n\tx = 1\r\n\t\ty = 2\r\n"), (std::vector<std::string>{"x = 1", "\ty = 2"}));
    // Different white space has no common indentation beyond what it shares.
    EXPECT_EQ(DedentPython("\n\tx\n  y\n"), (std::vector<std::string>{"\tx", "  y"}));
}

// ---- the lexer and parser (rules 1 and 2)

TEST(DSL025Lexer, ThePythonBlockIsOneToken) {
    auto r = Lex("run = python { d = {\"a\": \"{\"}; x = 1 }\nnext = 2");
    ASSERT_FALSE(r.error) << r.error->second;
    ASSERT_EQ(r.tokens.size(), 8u);
    EXPECT_EQ(r.tokens[2].text, "python");
    EXPECT_EQ(r.tokens[3].kind, Tok::python_code);
    EXPECT_EQ(r.tokens[3].text, " d = {\"a\": \"{\"}; x = 1 ");
    EXPECT_EQ(r.tokens[3].pos.col, 14);
    EXPECT_EQ(r.tokens[4].text, "next");
    EXPECT_TRUE(r.tokens[4].newline_before);
    EXPECT_EQ(r.tokens[4].pos.line, 2);
}

TEST(DSL025Lexer, OnlyAfterRunEqualsPython) {
    // Elsewhere python is a name, and { ... } the language's.
    auto r = Lex("x = python { a = 1 }");
    ASSERT_FALSE(r.error);
    EXPECT_EQ(r.tokens[3].kind, Tok::lbrace);
}

TEST(DSL025Lexer, AnUnclosedBlockNamesTheLineItStartsOn) {
    // Its own braces balance, but nothing closes the block.
    auto r = Lex("rule gen {\n  job {\n    run = python {\n      x = {1: 2}\n      s = \"}\"  # }\n");
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->first.line, 3);
    EXPECT_EQ(r.error->first.col, 18);
    EXPECT_NE(r.error->second.find("isn't closed"), std::string::npos) << r.error->second;
}

TEST(DSL025Parser, RunAsPython) {
    EXPECT_EQ(dump("rule gen {\n  job {\n    run = python [\"gen.py\", \"--upper\"]\n  }\n}\n"),
              "(rule gen (job (= run (python (list \"gen.py\" \"--upper\")))))");
    EXPECT_EQ(dump("rule gen {\n  job {\n    run = python {\n      d = {}\n      print(d)\n    }\n  }\n}\n"),
              "(rule gen (job (= run (python-code \"d = {}\\nprint(d)\"))))");
}

TEST(DSL025Parser, TheRestOfTheRuleIsReadAsTheLanguage) {
    // DSL-025-S03: the block ends at its own brace.
    EXPECT_EQ(dump("rule gen {\n  job {\n    run = python { d = {\"a\": \"{\"}; print(f\"{d['a']}}\") }\n    outputs = [\"x\"]\n  }\n}\n"),
              R"x((rule gen (job (= run (python-code "d = {"a": "{"}; print(f"{d['a']}}")")) (= outputs (list "x")))))x");
}

TEST(DSL025Parser, ScriptNeedsAList) {
    EXPECT_NE(dump("rule gen {\n  job {\n    run = python []\n  }\n}\n").find("rules/gen.rules:3:18: python [...] lists the script"), std::string::npos)
        << dump("rule gen {\n  job {\n    run = python []\n  }\n}\n");
}

TEST(DSL025Parser, AnUnclosedBlockIsAnErrorNamingTheFileAndLine) {
    std::string d = dump("rule gen {\n  param version: string\n  job {\n    outputs = [\"v.h\"]\n\n\n    run = python {\n      x = 1\n");
    EXPECT_NE(d.find("rules/gen.rules:7:"), std::string::npos) << d;
}

// ---- the canonical format (rule 2, DSL-017)

TEST(DSL025Format, TheCodeStaysAsWritten) {
    const std::string canonical = R"(rule gen {
  param version: string

  job {
    outputs = ["gen/version.h"]
    run     = python {
        # A comment, a dict and braces in strings.
        d = {"a": "{",   "b":"}"}
        if d:
            (out / "gen/version.h").write_text(f'#define VERSION "{version}"\n')
    }
  }
}
)";
    EXPECT_EQ(format(canonical), canonical);
    // The language around it is formatted; the code isn't.
    const std::string messy = "rule gen {\n param version: string\n\n  job {\n      outputs=[\"gen/version.h\"]\n   run = python {\n        # A comment, a dict and braces in strings.\n        d = {\"a\": \"{\",   \"b\":\"}\"}\n        if d:\n            (out / \"gen/version.h\").write_text(f'#define VERSION \"{version}\"\\n')\n    }\n  }\n}\n";
    EXPECT_EQ(format(messy), canonical);
    EXPECT_EQ(format(format(messy)), canonical);
}

TEST(DSL025Format, OneLineBlocksAndScripts) {
    const std::string canonical = "rule gen {\n  job {\n    outputs = [\"a\"]\n    run     = python { print( 1 ) }\n  }\n  job {\n    run = python [\"gen.py\", \"--upper\"]\n  }\n}\n";
    EXPECT_EQ(format(canonical), canonical);
    EXPECT_EQ(format("rule gen {\n  job {\n    outputs = [\"a\"]\n    run = python { print( 1 ) }\n  }\n  job {\n    run = python   [ \"gen.py\",\"--upper\" ]\n  }\n}\n"),
              canonical);
}

// ---- the job it makes (rules 3 to 6)

TEST(DSL025Job, InlineCode) {
    DeclaredJob j;
    j.inputs = {Value::Path("rules/tpl.py")};
    j.outputs = {"gen/version.h"};
    PythonRun p;
    p.code = {"print(version)"};
    p.label = "<python block of rule.gen>";
    p.params = {{"version", Value::String("1.2")}, {"debug", Value::Bool(true)}, {"timeout", Value::Duration(90)}};
    p.task = "app@linux";
    MakePythonJob(j, p);
    std::string run;
    for (const auto& a : j.run) run += a.String() + " ";
    EXPECT_EQ(run,
              "\"${host.python3}\" \"-I\" \"-S\" \"-B\" \"${tmp}/jolt-python.py\" \"${tmp}/jolt-python-values\" \"${cpus}\" \"code\" "
              "\"${tmp}/jolt-python-code.py\" \"<python block of rule.gen>\" ");
    EXPECT_EQ(j.hosts, (std::vector<std::string>{"python3"}));
    EXPECT_TRUE(RunsPython(j));
    ASSERT_EQ(j.files.size(), 3u);
    EXPECT_EQ(j.files[0].first, PythonBootstrapFile);
    EXPECT_EQ(j.files[1].first, PythonValuesFile);
    EXPECT_EQ(lines(j.files[1].second), R"("Gtask"
"S1"
"tapp@linux"
"Gparams"
"N3"
"Kversion"
"S1"
"t1.2"
"Kdebug"
"B1"
"Ktimeout"
"D90"
"Ginputs"
"L1"
"P1"
"r${path:rules/tpl.py}"
"Goutputs"
"L1"
"P2"
"r${out}"
"t/gen/version.h"
"Gout"
"P1"
"r${out}"
"Gdeps"
"N0"
)");
    EXPECT_EQ(j.files[2].first, PythonCodeFile);
    EXPECT_EQ(lines(j.files[2].second), "\"print(version)\"\n");
    // The configuration attributes the task reads come last.
    AddPythonConfig(j, {{"os", Value::String("linux")}});
    EXPECT_TRUE(lines(j.files[1].second).ends_with("\"Gconfig\"\n\"N1\"\n\"Kos\"\n\"S1\"\n\"tlinux\"\n")) << lines(j.files[1].second);
}

TEST(DSL025Job, AScriptIsAnInputAndGetsItsArguments) {
    DeclaredJob j;
    PythonRun p;
    p.script = Value::Path("rules/gen_version.py");
    p.args = {Value::String("--upper")};
    MakePythonJob(j, p);
    std::string run;
    for (std::size_t k = 7; k < j.run.size(); ++k) run += j.run[k].String() + " ";
    EXPECT_EQ(run, "\"script\" \"${path:rules/gen_version.py}\" \"--upper\" ");
    EXPECT_EQ(j.inputs, (std::vector<Value>{Value::Path("rules/gen_version.py")}));
    EXPECT_EQ(j.files.size(), 2u);
}

TEST(DSL025Job, ValuesAreEscapedAndNested) {
    DeclaredJob j;
    PythonRun p;
    Value s = Value::String("a\\b\nc");
    Value mixed = Value::String("-I");
    mixed.segments.push_back(Segment{Segment::Kind::path, "out/x", "lib/job#0"});
    p.params = {{"s", s}, {"m", Value::Map({{"k", Value::List({mixed, Value::Size(1024)})}})}};
    p.deps = Value::Map({{"headers", Value::Map({{"incpaths", Value::List({Value::Path("lib/include")})}})}});
    MakePythonJob(j, p);
    std::string v = lines(j.files[1].second);
    EXPECT_NE(v.find(R"("Ks"
"S1"
"ta\\b\nc"
"Km"
"M1"
"Kk"
"L2"
"S2"
"t-I"
"r${path:out/x}"
"I1024"
)"),
              std::string::npos)
        << v;
    EXPECT_NE(v.find(R"("Gdeps"
"N1"
"Kheaders"
"N1"
"Kincpaths"
"L1"
"P1"
"r${path:lib/include}"
)"),
              std::string::npos)
        << v;
}

TEST(DSL025Job, Python3WithoutADefinition) {
    auto h = DefaultHost("python3");
    ASSERT_TRUE(h);
    EXPECT_EQ(h->evaluated_dirs, (std::vector<std::string>{"../lib/python3*"}));
    EXPECT_FALSE(DefaultHost("python"));
}

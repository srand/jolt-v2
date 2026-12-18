// Unit tests of the primitives of rule.mkdocs (DOCS-001) and rule.doxygen
// (DOCS-002): their commands, inputs and outputs, the configuration Jolt
// writes for doxygen, the timestamp tag of a doxygen version, the keys
// overrides can't set, and why a failed job failed.
#include "docs/docs.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::docs;
using jolt::cxx::Command;
using jolt::cxx::Context;
using jolt::cxx::FieldValues;
using jolt::dsl::Value;

namespace {

// An argument or line as text: its text, ${placeholder} and path segments.
std::string plain(const Value& v) {
    if (v.segments.empty()) return v.text;
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

std::vector<std::string> lines(const Command& c, const std::string& file) {
    std::vector<std::string> out;
    for (const auto& [name, ls] : c.files) {
        if (name != file) continue;
        for (const auto& l : ls) out.push_back(plain(l));
    }
    return out;
}

std::vector<std::string> inputs(const Command& c) {
    std::vector<std::string> out;
    for (const auto& v : c.inputs) out.push_back(v.text);
    return out;
}

Value paths(std::vector<std::string> ps) {
    std::vector<Value> items;
    for (auto& p : ps) items.push_back(Value::Path(std::move(p)));
    return Value::List(std::move(items));
}

FieldValues doxygenFields() {
    return {{"doxyfile", Value::Path("lib/Doxyfile")},
            {"inputs", paths({"lib/include/acme/parse.hpp"})},
            {"data", paths({})},
            {"overrides", Value::Map({})},
            {"warnings_as_errors", Value::Bool(false)},
            {"xml", Value::Bool(false)}};
}

Command translated(const std::string& kind, const FieldValues& f, const Context& ctx) {
    auto c = jolt::docs::Translate(kind, f, ctx);
    EXPECT_TRUE(std::holds_alternative<Command>(c)) << (std::holds_alternative<std::string>(c) ? std::get<std::string>(c) : std::string());
    return std::holds_alternative<Command>(c) ? std::get<Command>(c) : Command{};
}

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

}  // namespace

TEST(Docs, DOCS001_MkdocsBuildReadsConfigEveryFileBelowDocsAndDataAndRunsMkdocsStrictly) {
    Context ctx;
    ctx.task_name = "site";
    ctx.task_dir = "site";
    ctx.files_below = [](const std::string& dir) {
        EXPECT_EQ(dir, "site/docs");
        return std::vector<std::string>{"site/docs/guide.md", "site/docs/index.md"};
    };
    FieldValues f = {{"config", Value::Path("site/mkdocs.yml")}, {"docs", Value::Path("site/docs")}, {"data", paths({"site/overrides/main.html"})}};
    Command c = translated("mkdocs.build", f, ctx);
    EXPECT_EQ(inputs(c), (std::vector<std::string>{"site/mkdocs.yml", "site/docs/guide.md", "site/docs/index.md", "site/overrides/main.html"}));
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"html/"}));
    std::vector<std::string> run;
    for (const auto& a : c.run) run.push_back(plain(a));
    EXPECT_EQ(run, (std::vector<std::string>{"${toolchain.python}", "-s", "-B", "${tmp}/jolt-mkdocs.py", "site/docs", "build", "--strict", "--config-file",
                                             "site/mkdocs.yml", "--site-dir", "${out}/html"}));
    // -I would ignore PYTHONHASHSEED (rule 5).
    EXPECT_FALSE(has(run, "-I"));
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "jolt-mkdocs.py");
}

TEST(Docs, DOCS001_DocsThatAJobProducesIsReadWhole) {
    Context ctx;
    ctx.task_name = "site.full";
    ctx.files_below = [](const std::string&) { return std::vector<std::string>{"never"}; };
    Value docs = Value::Path("tree/");
    docs.producer = "site.full#tree#0";
    FieldValues f = {{"config", Value::Path("site/mkdocs.yml")}, {"docs", docs}, {"data", paths({})}};
    Command c = translated("mkdocs.build", f, ctx);
    ASSERT_EQ(c.inputs.size(), 2u);
    EXPECT_EQ(c.inputs[1].producer, "site.full#tree#0");
    EXPECT_EQ(c.inputs[1].text, "tree/");
}

TEST(Docs, DOCS001_TheRunnerSetsDocsDirAndRunsInTheConfigsDirectory) {
    const std::string script(MkdocsRunner());
    EXPECT_NE(script.find("kw[\"docs_dir\"] = docs"), std::string::npos) << script;
    EXPECT_NE(script.find("os.chdir(os.path.dirname("), std::string::npos) << script;
    EXPECT_NE(script.find("from mkdocs.__main__ import cli"), std::string::npos) << script;
}

TEST(Docs, DOCS001_AFailedBuildNamesMkdocsWarningsAsPrinted) {
    jolt::dsl::DeclaredJob j;
    j.kind = "mkdocs.build";
    const std::string out = "INFO    -  Cleaning site directory\nWARNING -  Doc file 'guide.md' contains a link 'missing.md', but the target is not found "
                            "among documentation files.\n\nAborted with 1 warnings in strict mode!\n";
    const std::string e = Failure(j, 1, out);
    EXPECT_NE(e.find("WARNING -  Doc file 'guide.md' contains a link 'missing.md'"), std::string::npos) << e;
    EXPECT_NE(e.find("Aborted with 1 warnings in strict mode!"), std::string::npos) << e;
    EXPECT_EQ(e.find("Cleaning site directory"), std::string::npos) << e;
    // Without warnings or errors, the output as it is.
    EXPECT_NE(Failure(j, 2, "Traceback: boom\n").find("Traceback: boom"), std::string::npos);
}

TEST(Docs, DOCS002_S01_TheConfigurationIncludesTheDoxyfileThenSetsJoltsTags) {
    Context ctx;
    ctx.task_name = "lib.docs";
    Command c = translated("doxygen", doxygenFields(), ctx);
    EXPECT_EQ(inputs(c), (std::vector<std::string>{"lib/Doxyfile", "lib/include/acme/parse.hpp"}));
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"html/"}));
    EXPECT_EQ(c.hosts, (std::vector<std::string>{"doxygen"}));
    std::vector<std::string> run;
    for (const auto& a : c.run) run.push_back(plain(a));
    EXPECT_EQ(run, (std::vector<std::string>{"${host.doxygen}", "${tmp}/jolt.Doxyfile"}));
    auto l = lines(c, DoxyfileName);
    ASSERT_GE(l.size(), 3u);
    EXPECT_EQ(l[1], "@INCLUDE = \"lib/Doxyfile\"");
    for (const char* want : {"INPUT = \"lib/include/acme/parse.hpp\"", "RECURSIVE = NO", "OUTPUT_DIRECTORY = \"${out}\"", "GENERATE_HTML = YES",
                             "HTML_OUTPUT = html", "GENERATE_XML = NO", "XML_OUTPUT = xml", "GENERATE_LATEX = NO", "GENERATE_RTF = NO", "GENERATE_MAN = NO",
                             "GENERATE_DOCBOOK = NO", "WARN_LOGFILE =", "WARN_AS_ERROR = NO", "FULL_PATH_NAMES = YES", "STRIP_FROM_PATH = \"${ws}\"",
                             "NUM_PROC_THREADS = 1", "${doxygen.timestamp} = NO", "HAVE_DOT = NO"}) {
        EXPECT_TRUE(has(l, want)) << want;
    }
    // The Doxyfile comes first: what follows it takes precedence.
    EXPECT_EQ(std::find(l.begin(), l.end(), "@INCLUDE = \"lib/Doxyfile\"") - l.begin(), 1);
}

TEST(Docs, DOCS002_OverridesComeBeforeJoltsTagsAndEveryInputIsListed) {
    Context ctx;
    ctx.task_name = "lib.docs";
    ctx.workspace_dir = "third_party/acme";
    FieldValues f = doxygenFields();
    f["inputs"] = paths({"a.hpp", "b c.hpp"});
    f["overrides"] = Value::Map({{"PROJECT_NUMBER", Value::String("1.2")}});
    f["warnings_as_errors"] = Value::Bool(true);
    f["xml"] = Value::Bool(true);
    f[DotField] = Value::Bool(true);
    Command c = translated("doxygen", f, ctx);
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"html/", "xml/"}));
    auto l = lines(c, DoxyfileName);
    auto at = [&](const std::string& s) { return std::find(l.begin(), l.end(), s) - l.begin(); };
    EXPECT_LT(at("PROJECT_NUMBER = 1.2"), at("INPUT = \"a.hpp\""));
    EXPECT_LT(at("INPUT = \"a.hpp\""), at("INPUT += \"b c.hpp\""));
    EXPECT_TRUE(has(l, "INPUT += \"b c.hpp\""));
    EXPECT_TRUE(has(l, "WARN_AS_ERROR = FAIL_ON_WARNINGS"));
    EXPECT_TRUE(has(l, "GENERATE_XML = YES"));
    EXPECT_TRUE(has(l, "STRIP_FROM_PATH = \"${ws}/third_party/acme\""));
    // With dot granted, DOT_PATH names it and the Doxyfile's HAVE_DOT applies.
    EXPECT_TRUE(has(l, "DOT_PATH = \"${host.dot}\""));
    // which doxygen runs through /bin/sh.
    EXPECT_EQ(c.system_programs, (std::vector<std::string>{"/bin/sh"}));
    EXPECT_FALSE(std::any_of(l.begin(), l.end(), [](const std::string& s) { return s.starts_with("HAVE_DOT"); }));
}

TEST(Docs, DOCS002_NoInputsIsAnError) {
    Context ctx;
    ctx.task_name = "lib.docs";
    FieldValues f = doxygenFields();
    f["inputs"] = paths({});
    auto c = jolt::docs::Translate("doxygen", f, ctx);
    ASSERT_TRUE(std::holds_alternative<std::string>(c));
    EXPECT_NE(std::get<std::string>(c).find("\"lib.docs\""), std::string::npos);
}

TEST(Docs, DOCS002_TheTimestampTagDependsOnDoxygensVersion) {
    EXPECT_EQ(TimestampTag("1.9.8 (c2fe5c3c0ee3d9bf5f0a72b8fa63fcd5e5bf5c0d)\n"), "TIMESTAMP");
    EXPECT_EQ(TimestampTag("1.13.2\n"), "TIMESTAMP");
    EXPECT_EQ(TimestampTag("1.10.0"), "TIMESTAMP");
    EXPECT_EQ(TimestampTag("2.0.0"), "TIMESTAMP");
    EXPECT_EQ(TimestampTag("1.9.7"), "HTML_TIMESTAMP");
    EXPECT_EQ(TimestampTag("1.9.1"), "HTML_TIMESTAMP");
    EXPECT_EQ(TimestampTag("1.8.17\n"), "HTML_TIMESTAMP");
}

TEST(Docs, DOCS002_S07_OverridesCantSetJoltsTagsOrNonTags) {
    FieldValues f = doxygenFields();
    for (const char* tag : {"OUTPUT_DIRECTORY", "INPUT", "RECURSIVE", "GENERATE_HTML", "HTML_OUTPUT", "GENERATE_XML", "XML_OUTPUT", "GENERATE_LATEX",
                            "GENERATE_RTF", "GENERATE_MAN", "GENERATE_DOCBOOK", "WARN_LOGFILE", "WARN_AS_ERROR", "FULL_PATH_NAMES", "STRIP_FROM_PATH",
                            "NUM_PROC_THREADS", "TIMESTAMP", "HTML_TIMESTAMP", "DOT_PATH", "HAVE_DOT"}) {
        f["overrides"] = Value::Map({{tag, Value::String("x")}});
        auto e = CheckDoxygen(f, "lib.docs", [](const std::string& n) { return "doxygen." + n; });
        ASSERT_TRUE(e.has_value()) << tag;
        EXPECT_EQ(e->field, "overrides");
        EXPECT_EQ(e->key, tag);
        for (const std::string& s : {std::string("\"lib.docs\""), std::string(tag), std::string("doxygen.overrides"), std::string("rule.doxygen sets it")}) {
            EXPECT_NE(e->message.find(s), std::string::npos) << s << "\n" << e->message;
        }
    }
    for (const char* key : {"project_number", "PROJECT-NUMBER", "", "PROJECT NUMBER"}) {
        f["overrides"] = Value::Map({{key, Value::String("x")}});
        auto e = CheckDoxygen(f, "lib.docs");
        ASSERT_TRUE(e.has_value()) << key;
        EXPECT_NE(e->message.find("isn't a Doxyfile tag"), std::string::npos) << e->message;
    }
    f["overrides"] = Value::Map({{"PROJECT_NUMBER", Value::String("1.2")}, {"EXTRACT_ALL", Value::String("YES")}});
    EXPECT_FALSE(CheckDoxygen(f, "lib.docs").has_value());
    // With dot granted, the Doxyfile's HAVE_DOT applies, and overrides may set it.
    f["overrides"] = Value::Map({{"HAVE_DOT", Value::String("YES")}});
    f[DotField] = Value::Bool(true);
    EXPECT_FALSE(CheckDoxygen(f, "lib.docs").has_value());
}

TEST(Docs, DOCS002_S03_WarningsAsErrorsNamesTheNumberOfWarnings) {
    const std::string out = "/ws/lib/include/acme/parse.hpp:5: warning: argument 'len' of command @param is not found in the argument list\n"
                            "Generating docs...\n";
    EXPECT_EQ(DoxygenWarnings(out), 1u);
    EXPECT_EQ(DoxygenWarnings(out + out), 2u);
    EXPECT_EQ(DoxygenWarnings("Generating docs...\n"), 0u);
    // With WARN_AS_ERROR, doxygen reports them as errors.
    EXPECT_EQ(DoxygenWarnings("/ws/lib/include/acme/parse.hpp:8: error: argument 'len' of command @param is not found\n"), 1u);
    jolt::dsl::DeclaredJob j;
    j.kind = "doxygen";
    j.fields["warnings_as_errors"] = Value::Bool(true);
    EXPECT_NE(Failure(j, 1, out).find("1 warning,"), std::string::npos) << Failure(j, 1, out);
    EXPECT_NE(Failure(j, 1, out + out).find("2 warnings"), std::string::npos);
    // Any other failure: doxygen's output.
    j.fields["warnings_as_errors"] = Value::Bool(false);
    EXPECT_NE(Failure(j, 2, "error: config file not found\n").find("error: config file not found"), std::string::npos);
}

TEST(Docs, DOCS002_DoxygenAndDotAreBuiltinHostPrograms) {
    for (const char* name : {"doxygen", "dot"}) {
        auto h = FallbackHost(name);
        ASSERT_TRUE(h.has_value()) << name;
        EXPECT_EQ(h->name, name);
        ASSERT_TRUE(h->evaluated_dirs.has_value());
    }
    // dot with its plugins.
    EXPECT_TRUE(FallbackHost("doxygen")->evaluated_dirs->empty());
    EXPECT_EQ(*FallbackHost("dot")->evaluated_dirs, std::vector<std::string>{"../lib"});
    EXPECT_FALSE(FallbackHost("mkdocs").has_value());
}

TEST(Docs, DOCS001_DOCS002_TheHtmlAndXmlArtifactsArePlacedWithoutTheJobsDirectory) {
    EXPECT_TRUE(RootedArtifact("mkdocs.build", "html"));
    EXPECT_TRUE(RootedArtifact("doxygen", "html"));
    EXPECT_TRUE(RootedArtifact("doxygen", "xml"));
    EXPECT_FALSE(RootedArtifact("mkdocs.build", "xml"));
    EXPECT_FALSE(RootedArtifact("tree", "tree"));
    EXPECT_EQ(RootedPath("html", "html/"), "");
    EXPECT_EQ(RootedPath("html", "html/index.html"), "index.html");
    EXPECT_EQ(RootedPath("html", "html/html/index.html"), "html/index.html");
    EXPECT_EQ(RootedPath("xml", "xml/index.xml"), "index.xml");
    EXPECT_EQ(RootedPath("html", "other/x"), "other/x");
}

TEST(Docs, DOCS002_DoxygensXmlNamesTheWorkspaceByItsFixedPath) {
    const std::string root = "/home/u/ws";
    EXPECT_EQ(WithFixedWorkspace("<value><![CDATA[/home/u/ws]]></value>\n<value><![CDATA[/home/u/ws/lib/a.hpp]]></value>", root),
              "<value><![CDATA[/jolt/ws]]></value>\n<value><![CDATA[/jolt/ws/lib/a.hpp]]></value>");
    // Not another directory that starts with the same characters.
    EXPECT_EQ(WithFixedWorkspace("/home/u/ws2/a", root), "/home/u/ws2/a");
}

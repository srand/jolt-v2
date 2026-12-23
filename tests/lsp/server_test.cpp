// Tests of jolt lsp (IDE-001, ADR-0012): Server::Handle and the
// Content-Length framing of Serve.
#include "engine/session.hpp"
#include "files/paths.hpp"
#include "lsp/server.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <algorithm>

namespace {

namespace json = gopp::json;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using json::Value;

bool exists(std::string_view p) { return !os::Stat(p).second; }
void mkdirAll(std::string_view p) { os::MkdirAll(p, 0777); }
void writeFile(std::string_view p, std::string_view text) { os::WriteFile(p, text, 0666); }
void appendFile(std::string_view p, std::string_view text) {
    auto [f, err] = os::OpenFile(p, os::O_WRONLY_ | os::O_CREATE_ | os::O_APPEND_, 0666);
    if (err) return;
    f->WriteString(text);
    f->Close();
}

Value parse(std::string_view text) {
    Value v;
    EXPECT_FALSE(json::Unmarshal(text, &v)) << text;
    return v;
}

struct Workspace {
    std::string root;
    Workspace() {
        root = filepath::Join(os::TempDir(), "jolt-lsp-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name()).str();
        os::RemoveAll(root);
        mkdirAll(filepath::Join(root, "lib").str());
        mkdirAll(filepath::Join(root, "rules").str());
        writeFile(filepath::Join(root, "jolt.workspace").str(), "workspace {\n  rules          = \"rules\"\n  default_config = linux-amd64-gcc\n}\n\n"
                                                                "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    }
    ~Workspace() { os::RemoveAll(root); }
    // file:///C:/... on Windows: a path with a drive gets the third slash.
    std::string uri(const std::string& rel) const {
        std::string p = filepath::Join(root, rel).str();
        return p.starts_with('/') ? "file://" + p : "file:///" + p;
    }
};

Value open(const std::string& uri, const std::string& text) {
    return Value(Value::object{
        {"jsonrpc", "2.0"},
        {"method", "textDocument/didOpen"},
        {"params", Value(Value::object{{"textDocument", Value(Value::object{{"uri", gopp::string(uri)}, {"languageId", "jolt"}, {"version", 1}, {"text", gopp::string(text)}})}})},
    });
}

}  // namespace

TEST(IDE001, InitializeAnnouncesFormatting) {
    jolt::lsp::Server s;
    auto out = s.Handle(parse(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0]["id"].AsNumber(), 1);
    EXPECT_TRUE(out[0]["result"]["capabilities"]["documentFormattingProvider"].AsBool());
}

TEST(IDE001, S02_SyntaxErrorIsShownAtItsLine) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    auto out = s.Handle(open(uri, "# The network library.\ntask lib {\n  sources = [\"a.cpp\"\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(std::string(out[0]["method"].AsString()), "textDocument/publishDiagnostics");
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    ASSERT_EQ(diags.size(), 1u);
    EXPECT_EQ(diags[0]["severity"].AsNumber(), 1);
    // LSP lines count from 0: line 3 or 4 of the file, where the list is left open.
    int line = static_cast<int>(diags[0]["range"]["start"]["line"].AsNumber());
    EXPECT_GE(line, 2) << std::string(diags[0]["message"].AsString());
    EXPECT_LE(line, 3) << std::string(diags[0]["message"].AsString());
}

TEST(IDE001, S04_FormattingIsJoltFmt) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    std::string text = "# The network library.\ntask lib {\n  cxx.sources=[\"a.cpp\"]\n  use rule.cxx.library\n}\n";
    auto opened = s.Handle(open(uri, text));
    ASSERT_EQ(opened.size(), 1u);
    // Not canonical: a warning.
    const auto& diags = opened[0]["params"]["diagnostics"].AsArray();
    ASSERT_EQ(diags.size(), 1u);
    EXPECT_EQ(diags[0]["severity"].AsNumber(), 2);

    auto out = s.Handle(parse(std::format(R"({{"jsonrpc":"2.0","id":2,"method":"textDocument/formatting","params":{{"textDocument":{{"uri":"{}"}},"options":{{"tabSize":2,"insertSpaces":true}}}}}})", uri)));
    ASSERT_EQ(out.size(), 1u);
    const auto& edits = out[0]["result"].AsArray();
    ASSERT_EQ(edits.size(), 1u);
    std::string formatted(edits[0]["newText"].AsString());
    EXPECT_NE(formatted.find("  cxx.sources = [\"a.cpp\"]\n"), std::string::npos) << formatted;
}

TEST(IDE001, FormattingASyntaxErrorFails) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, "task lib {\n  sources = [\n"));
    auto out = s.Handle(parse(std::format(R"({{"jsonrpc":"2.0","id":3,"method":"textDocument/formatting","params":{{"textDocument":{{"uri":"{}"}}}}}})", uri)));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0]["error"].IsObject());
}

TEST(IDE001, ServeFramesMessagesWithContentLength) {
    std::string in;
    for (std::string body : {std::string(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})"),
                             std::string(R"({"jsonrpc":"2.0","id":2,"method":"shutdown"})"), std::string(R"({"jsonrpc":"2.0","method":"exit"})")}) {
        in += std::format("Content-Length: {}\r\n\r\n{}", body.size(), body);
    }
    gopp::bytes::Buffer input, output;
    input.WriteString(in);
    EXPECT_EQ(jolt::lsp::Serve(input, output), 0);
    std::string out = output.String().str();
    EXPECT_TRUE(out.starts_with("Content-Length: ")) << out;
    EXPECT_NE(out.find("\"documentFormattingProvider\":true"), std::string::npos) << out;
    EXPECT_NE(out.find("\"id\":2"), std::string::npos) << out;
}

TEST(IDE001, S03_EvaluationErrorIsShownAtItsLine) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    // Only in the editor: the file on disk doesn't exist yet.
    auto out = s.Handle(open(uri, "# The network library.\ntask lib {\n  use rule.cxx.library\n  sorces = [\"a.cpp\"]\n  cxx.sources = [\"a.cpp\"]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    // Not canonical either ("sorces  ="): a warning, and the error.
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    auto error = std::find_if(diags.begin(), diags.end(), [](const Value& d) { return d["severity"].AsNumber() == 1; });
    ASSERT_NE(error, diags.end());
    std::string message((*error)["message"].AsString());
    EXPECT_NE(message.find("sorces"), std::string::npos) << message;
    EXPECT_EQ((*error)["range"]["start"]["line"].AsNumber(), 3) << message;
}

// DSL-004 rule 7: a value outside the allowed values that a requires entry
// gives is shown at that value, not at the parameter's declaration.
TEST(DSL004, S25_AValueOutsideTheAllowedValuesInARequiresEntryIsShownAtThatValue) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), "task lib {\n  param debug: bool = false\n  param backend: string in [\"epoll\", \"iocp\"]\n}\n");
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("app/jolt.build"), "# The application.\ntask app {\n  # its library\n  requires = [lib { backend = \"kqueue\" }]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    auto error = std::find_if(diags.begin(), diags.end(), [](const Value& d) { return d["severity"].AsNumber() == 1; });
    ASSERT_NE(error, diags.end());
    std::string message((*error)["message"].AsString());
    EXPECT_NE(message.find("\"backend\" can't be \"kqueue\"; its allowed values are \"epoll\", \"iocp\""), std::string::npos) << message;
    EXPECT_EQ((*error)["range"]["start"]["line"].AsNumber(), 3) << message;
    EXPECT_EQ((*error)["range"]["start"]["character"].AsNumber(), 30) << message;
}

TEST(IDE001, S03_ACorrectRecipeHasNoDiagnostics) {
    Workspace ws;
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("lib/jolt.build"), "# The network library.\ntask lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    EXPECT_TRUE(diags.empty()) << (diags.empty() ? "" : std::string(diags[0]["message"].AsString()));
}

TEST(IDE001, DSL025_APythonBlockIsPythonNotTheLanguage) {
    // Its code isn't read as the language, nor formatted (DSL-025).
    Workspace ws;
    jolt::lsp::Server s;
    const std::string text = "rule gen.version {\n  param version: string\n\n  job {\n    outputs = [\"gen/version.h\"]\n    run     = python {\n"
                             "        d = {'a': \"{\"};  x  = f\"{d['a']}}}\"  # }\n        (out / \"gen/version.h\").write_text(version)\n    }\n  }\n}\n";
    std::string uri = ws.uri("rules/gen.rules");
    auto out = s.Handle(open(uri, text));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    EXPECT_TRUE(diags.empty()) << (diags.empty() ? "" : std::string(diags[0]["message"].AsString()));
    auto f = s.Handle(parse(std::format(R"({{"jsonrpc":"2.0","id":2,"method":"textDocument/formatting","params":{{"textDocument":{{"uri":"{}"}}}}}})", uri)));
    ASSERT_EQ(f.size(), 1u);
    EXPECT_TRUE(f[0]["result"].IsArray());
    EXPECT_TRUE(f[0]["result"].AsArray().empty());
    // An unclosed block is a syntax error at the line where it starts.
    auto bad = s.Handle(open(uri, "rule gen {\n  job {\n    run = python {\n      x = {}\n"));
    ASSERT_EQ(bad.size(), 1u);
    const auto& errs = bad[0]["params"]["diagnostics"].AsArray();
    ASSERT_EQ(errs.size(), 1u);
    EXPECT_EQ(errs[0]["range"]["start"]["line"].AsNumber(), 2);
}

TEST(IDE001, ErrorInAnotherFileIsShownAtTheFirstLine) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "broken.rules").str(), "rule broken {\n  param x: strng\n}\n");
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("lib/jolt.build"), "task lib {\n  use rule.broken\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    ASSERT_GE(diags.size(), 1u);
    std::string message(diags[0]["message"].AsString());
    EXPECT_EQ(diags[0]["range"]["start"]["line"].AsNumber(), 0) << message;
    EXPECT_NE(message.find("rules/broken.rules:2:"), std::string::npos) << message;
}

TEST(IDE001, S08_DiagnosticsNeverBuild) {
    Workspace ws;
    std::string cache = filepath::Join(ws.root, "cache").str();
    jolt::engine::SessionOptions opts;
    opts.cwd = filepath::Join(ws.root, "lib").str();
    opts.cache_dir = cache;
    opts.sources["lib/jolt.build"] = "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n";
    auto r = jolt::engine::CheckRecipe(opts, "lib/jolt.build");
    EXPECT_TRUE(r.errors.empty()) << r.errors.front();
    EXPECT_FALSE(exists(filepath::Join(ws.root, ".jolt").str()));
    EXPECT_FALSE(exists(cache));
}

// The language server knows the rules and toolchains of each rules
// directory, also those of a file only the editor has (DSL-011 rule 3).
TEST(IDE001, TheRulesOfEachRulesDirectoryAreKnownAlsoUnsaved) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "tools", "rules").str());
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(), "workspace {\n  rules          = [\"rules\", \"tools/rules\"]\n  default_config = c\n}\n\n"
                                                            "config c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc99\"\n}\n");
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), "rule gen {\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"gen\"]\n  }\n}\n");
    jolt::engine::SessionOptions opts;
    opts.cwd = filepath::Join(ws.root, "lib").str();
    opts.cache_dir = filepath::Join(ws.root, "cache").str();
    opts.sources["tools/rules/stylecheck.rules"] = "toolchain gcc99 : gcc { version = \"99\" }\n\nrule stylecheck {\n  job {\n    outputs = [\"stylecheck.txt\"]\n    run     = [\"stylecheck\"]\n  }\n}\n";
    opts.sources["lib/jolt.build"] = "task lib {\n  use rule.gen\n  use rule.stylecheck\n}\n";
    auto r = jolt::engine::CheckRecipe(opts, "lib/jolt.build");
    EXPECT_TRUE(r.errors.empty()) << r.errors.front();
    auto has = [&](const std::string& name) {
        return std::any_of(r.symbols.rules.begin(), r.symbols.rules.end(), [&](const auto& y) { return y.name == name; });
    };
    EXPECT_TRUE(has("gen"));
    EXPECT_TRUE(has("stylecheck"));
}

namespace {

Value at(const char* method, int id, const std::string& uri, int line, int character) {
    return Value(Value::object{
        {"jsonrpc", "2.0"},
        {"id", id},
        {"method", method},
        {"params", Value(Value::object{{"textDocument", Value(Value::object{{"uri", gopp::string(uri)}})},
                                       {"position", Value(Value::object{{"line", line}, {"character", character}})}})},
    });
}

Value change(const std::string& uri, const std::string& text) {
    return Value(Value::object{
        {"jsonrpc", "2.0"},
        {"method", "textDocument/didChange"},
        {"params", Value(Value::object{{"textDocument", Value(Value::object{{"uri", gopp::string(uri)}, {"version", 2}})},
                                       {"contentChanges", Value(Value::array{Value(Value::object{{"text", gopp::string(text)}})})}})},
    });
}

std::vector<std::string> labels(const Value& result) {
    std::vector<std::string> out;
    for (const auto& i : result["items"].AsArray()) out.emplace_back(i["label"].AsString());
    return out;
}

const char* libText = "# The network library.\ntask lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n";
const char* appText = "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n";

}  // namespace

TEST(IDE001, S05_RuleNamesAreCompleted) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, libText));
    std::string typing = "# The network library.\ntask lib {\n  use rule.\n  cxx.sources = [\"a.cpp\"]\n}\n";
    s.Handle(change(uri, typing));
    auto out = s.Handle(at("textDocument/completion", 4, uri, 2, 11));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.library"), ls.end());
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.executable"), ls.end());
}

TEST(IDE001, S10_ConfigurationNamesAreCompletedAfterUseConfig) {
    Workspace ws;
    appendFile(filepath::Join(ws.root, "jolt.workspace").str(), "\nconfig cortex-m4-gcc {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = \"gcc\"\n}\n");
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, libText));
    std::string typing = "# The network library.\ntask lib {\n  use config.\n  cxx.sources = [\"a.cpp\"]\n}\n";
    s.Handle(change(uri, typing));
    auto out = s.Handle(at("textDocument/completion", 4, uri, 2, 13));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    std::sort(ls.begin(), ls.end());
    EXPECT_EQ(ls, (std::vector<std::string>{"cortex-m4-gcc", "linux-amd64-gcc"}));
}

TEST(IDE001, TaskNamesAreCompletedInRequires) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, appText));
    auto out = s.Handle(at("textDocument/completion", 5, uri, 2, 17));
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "lib"), ls.end());
    EXPECT_NE(std::find(ls.begin(), ls.end(), "app"), ls.end());
}

TEST(IDE001, RuleParamsAreCompletedInATask) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, libText));
    auto out = s.Handle(at("textDocument/completion", 6, uri, 3, 2));
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.defines"), ls.end());
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.shared"), ls.end());
}

TEST(IDE001, S06_HoverShowsTheTasksDocumentation) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, appText));
    auto out = s.Handle(at("textDocument/hover", 7, uri, 2, 18));
    ASSERT_EQ(out.size(), 1u);
    std::string md(out[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("The network library."), std::string::npos) << md;
    EXPECT_NE(md.find("lib/jolt.build line 2"), std::string::npos) << md;
}

TEST(IDE001, HoverShowsAParam) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, libText));
    auto out = s.Handle(at("textDocument/hover", 8, uri, 3, 4));
    std::string md(out[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("param sources: list<path>"), std::string::npos) << md;
}

TEST(IDE001, S07_GoToTheDefinitionOfATask) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, appText));
    auto out = s.Handle(at("textDocument/definition", 9, uri, 2, 18));
    ASSERT_EQ(out.size(), 1u);
    const auto& loc = out[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    EXPECT_EQ(std::string(loc["uri"].AsString()), ws.uri("lib/jolt.build"));
    EXPECT_EQ(loc["range"]["start"]["line"].AsNumber(), 1);
}

TEST(IDE001, GoToTheDefinitionOfAPath) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "a.cpp").str(), "int a;\n");
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, libText));
    auto out = s.Handle(at("textDocument/definition", 10, uri, 3, 19));
    const auto& loc = out[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    EXPECT_EQ(std::string(loc["uri"].AsString()), ws.uri("lib/a.cpp"));
}

// A path in a class is relative to each component that applies it
// (DSL-010), not to the class's file, so it goes to no file.
TEST(IDE001, APathInAClassGoesToNoFile) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "a.cpp").str(), "int a;\n");
    jolt::lsp::Server s;
    std::string uri = ws.uri("rules/c.classes");
    s.Handle(open(uri, "class c {\n  task ${name}.x {\n    cxx.sources = [\"a.cpp\"]\n  }\n}\n"));
    auto out = s.Handle(at("textDocument/definition", 10, uri, 2, 21));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_FALSE(out[0]["result"].IsObject());
}

// Results, inherit and family addresses (DSL-008, IDE-001 S11-S14).
namespace {

const char* genRules = R"(rule gen.pp {
  param srcs: list<path> = []
  job {
    outputs = ["a.cc", "a.h"]
    run     = ["pp"]
  }
  provide sources += outputs(".cc")
  provide headers += outputs(".h")
}
)";

// Line 3 (0-based) is the statement of the cxx.library use block.
std::string resultText(const std::string& statement) {
    return "task lib {\n  pp = use rule.gen.pp\n  use rule.cxx.library {\n" + statement + "\n  }\n}\n";
}

// A server whose symbols come from the recipe with sources = pp.sources,
// and whose document then has the statement being typed.
std::vector<std::string> completeAt(const Workspace& ws, const std::string& statement, int character) {
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), genRules);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    auto opened = s.Handle(open(uri, resultText("    sources = pp.sources")));
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << std::string(opened[0]["params"]["diagnostics"].AsArray()[0]["message"].AsString());
    s.Handle(change(uri, resultText(statement)));
    auto out = s.Handle(at("textDocument/completion", 20, uri, 3, character));
    auto ls = labels(out[0]["result"]);
    std::sort(ls.begin(), ls.end());
    return ls;
}

bool has(const std::vector<std::string>& ls, const std::string& l) { return std::find(ls.begin(), ls.end(), l) != ls.end(); }

std::string hoverAt(const Workspace& ws, int line, int character) {
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), genRules);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, resultText("    sources = pp.sources\n    defines = [\"X\"]")));
    auto out = s.Handle(at("textDocument/hover", 21, uri, line, character));
    if (!out[0]["result"].IsObject()) return "";
    return std::string(out[0]["result"]["contents"]["value"].AsString());
}

}  // namespace

TEST(IDE001, S11_TheFieldsOfAResultAreCompleted) {
    Workspace ws;
    EXPECT_EQ(completeAt(ws, "    sources = pp.", 17), (std::vector<std::string>{"headers", "sources"}));
}

TEST(IDE001, CompletesInheritNames) {
    Workspace ws;
    auto ls = completeAt(ws, "    inherit [std, ", 18);
    EXPECT_TRUE(has(ls, "std"));
    EXPECT_TRUE(has(ls, "warnings"));
    EXPECT_FALSE(has(ls, "cxx.std"));
    EXPECT_EQ(completeAt(ws, "    inherit ", 12), (std::vector<std::string>{"none"}));
}

namespace {

// The task "net" uses rule.cxx.library and rule.tidy.run; line 3 (0-based)
// is the statement of the tidy.run use block (S12, S13).
std::string tidyText(const std::string& statement) {
    return "task net {\n  use rule.cxx.library\n  use rule.tidy.run {\n" + statement + "\n  }\n  cxx.sources = [\"a.cpp\"]\n}\n";
}

std::vector<std::string> completeInTidyAt(const Workspace& ws, const std::string& statement, int character) {
    writeFile(filepath::Join(ws.root, "rules", "tidy.rules").str(), "rule tidy.run {\n  param sources: list<path> = []\n  param defines: list<string> = []\n}\n");
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    auto opened = s.Handle(open(uri, tidyText("    sources = cxx.sources")));
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << std::string(opened[0]["params"]["diagnostics"].AsArray()[0]["message"].AsString());
    s.Handle(change(uri, tidyText(statement)));
    auto out = s.Handle(at("textDocument/completion", 22, uri, 3, character));
    auto ls = labels(out[0]["result"]);
    std::sort(ls.begin(), ls.end());
    return ls;
}

}  // namespace

TEST(IDE001, S12_ShortParamNamesAndInheritAreCompletedInAUseBlock) {
    Workspace ws;
    auto ls = completeInTidyAt(ws, "    ", 4);
    EXPECT_TRUE(has(ls, "sources"));
    EXPECT_TRUE(has(ls, "defines"));
    EXPECT_TRUE(has(ls, "inherit"));
    EXPECT_FALSE(has(ls, "cxx.defines"));  // task-scope addresses aren't the block's params
    EXPECT_FALSE(has(ls, "std"));          // cxx.library's, not the block's rule's
}

// The items are the task-scope addresses (IDE-001 rule 5): after "cxx."
// they complete to cxx.sources and cxx.defines.
TEST(IDE001, S13_FamilyAddressesAreCompletedOnTheRightSideOfAUseBlock) {
    Workspace ws;
    auto ls = completeInTidyAt(ws, "    defines = cxx.", 18);
    EXPECT_TRUE(has(ls, "cxx.sources"));
    EXPECT_TRUE(has(ls, "cxx.defines"));
    EXPECT_FALSE(has(ls, "defines"));
}

TEST(IDE001, S14_HoverOnAResultShowsItsRuleAndFields) {
    Workspace ws;
    for (auto [line, character] : {std::pair{3, 15}, std::pair{1, 3}}) {  // pp in pp.sources, and in its use line
        std::string md = hoverAt(ws, line, character);
        EXPECT_NE(md.find("rule.gen.pp"), std::string::npos) << md;
        EXPECT_NE(md.find("**result pp** = use rule.gen.pp"), std::string::npos) << md;
        EXPECT_NE(md.find("fields: sources, headers"), std::string::npos) << md;
    }
}

TEST(IDE001, HoverShowsAShortParamInAUseBlock) {
    Workspace ws;
    std::string md = hoverAt(ws, 4, 6);
    EXPECT_NE(md.find("param defines: list<string> = [] per_file"), std::string::npos) << md;
}

// An override block amends a task of an included workspace (DSL-028): its
// task name goes to the task's definition, its statements complete the
// task-scope addresses of the task's rules, and its errors are shown.
namespace {

// The workspace root includes pkgs, which defines zlib; the root's
// app/jolt.build, whose text this returns, overrides it.
std::string overrideWorkspace(const Workspace& ws) {
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(),
              "workspace {\n  rules          = \"rules\"\n  default_config = linux-amd64-gcc\n  include        = [\"pkgs\"]\n}\n\n"
              "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    mkdirAll(filepath::Join(ws.root, "pkgs").str());
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "pkgs", "jolt.workspace").str(), "workspace { default_config = linux-amd64-gcc }\n");
    writeFile(filepath::Join(ws.root, "pkgs", "jolt.build").str(), "task zlib {\n  use rule.cxx.library\n  cxx.sources = [\"a.c\"]\n}\n");
    return "task app {\n  requires = [zlib]\n}\n\noverride task zlib {\n  \n}\n";
}

}  // namespace

TEST(IDE001, DSL028_GoToTheDefinitionOfAnOverriddenTask) {
    Workspace ws;
    std::string text = overrideWorkspace(ws);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, text));
    auto out = s.Handle(at("textDocument/definition", 9, uri, 4, 16));
    ASSERT_EQ(out.size(), 1u);
    const auto& loc = out[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    EXPECT_EQ(std::string(loc["uri"].AsString()), ws.uri("pkgs/jolt.build"));
    EXPECT_EQ(loc["range"]["start"]["line"].AsNumber(), 0);
}

TEST(IDE001, DSL028_TheTasksRuleParamsAreCompletedInAnOverride) {
    Workspace ws;
    std::string text = overrideWorkspace(ws);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, text));
    auto out = s.Handle(at("textDocument/completion", 10, uri, 5, 2));
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.defines"), ls.end());
    EXPECT_NE(std::find(ls.begin(), ls.end(), "cxx.sources"), ls.end());
}

TEST(IDE001, DSL028_AnOverridesErrorsAreShown) {
    Workspace ws;
    overrideWorkspace(ws);
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    auto out = s.Handle(open(uri, "task app {\n  requires = [zlib]\n}\n\noverride task zlib {\n  cxx.defnes += [\"X\"]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    std::string diags;
    for (const auto& d : out[0]["params"]["diagnostics"].AsArray()) diags += std::string(d["message"].AsString()) + "\n";
    EXPECT_NE(diags.find("cxx.defnes"), std::string::npos) << diags;
}

// A configuration's use preset line naming a preset that doesn't exist is
// an error of jolt.workspace at that line (DSL-027 rule 9), also when the
// default configuration isn't the one that has it.
TEST(IDE001, DSL027_S09_AConfigurationsUnknownPresetIsShownAtItsUseLine) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), "preset rel {\n  cxx.optimize = \"speed\"\n}\n");
    const std::string text = "workspace {\n  rules          = \"rules\"\n  default_config = linux-amd64-gcc\n}\n\n"
                             "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n\n"
                             "config linux-amd64-gcc-release {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n"
                             "  use preset.rle\n}\n";
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("jolt.workspace"), text));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    ASSERT_EQ(diags.size(), 1u);
    std::string message(diags[0]["message"].AsString());
    EXPECT_EQ(diags[0]["severity"].AsNumber(), 1) << message;
    EXPECT_EQ(diags[0]["range"]["start"]["line"].AsNumber(), 15) << message;  // line 16
    EXPECT_NE(message.find("\"rle\""), std::string::npos) << message;
    EXPECT_NE(message.find("\"linux-amd64-gcc-release\""), std::string::npos) << message;
    // Fixed in the editor: none.
    std::string fixed = text;
    fixed.replace(fixed.find("rle"), 3, "rel");
    auto ok = s.Handle(open(ws.uri("jolt.workspace"), fixed));
    ASSERT_EQ(ok.size(), 1u);
    const auto& none = ok[0]["params"]["diagnostics"].AsArray();
    EXPECT_TRUE(none.empty()) << (none.empty() ? "" : std::string(none[0]["message"].AsString()));
}

namespace {

// The task lib with two locals (IDE-001-S15 to S17): let gen is line 4,
// and line 6 reads ${gen.name}.
const char* localsText =
    "task lib {\n  use rule.cxx.library\n  let version = \"1.2.3\"\n  let gen: path = \"gen\"\n  cxx.sources = [\"a.cpp\"]\n"
    "  cxx.defines = [\"GEN=${gen.name}\"]\n}\n";

}  // namespace

TEST(IDE001, S15_LocalsAreCompletedWhereAnExpressionMayStand) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), localsText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, localsText));
    std::string typing = std::string(localsText);
    typing.replace(typing.find("  cxx.defines = [\"GEN=${gen.name}\"]"), 35, "  cxx.defines = [\"V=${v");
    s.Handle(change(uri, typing));
    auto out = s.Handle(at("textDocument/completion", 20, uri, 5, 23));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "version"), ls.end()) << ::testing::PrintToString(ls);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "gen"), ls.end()) << ::testing::PrintToString(ls);
    // Not at a statement's start, where a local can't be assigned, nor
    // above its let.
    auto first = s.Handle(at("textDocument/completion", 21, uri, 2, 2));
    auto fs = labels(first[0]["result"]);
    EXPECT_EQ(std::find(fs.begin(), fs.end(), "version"), fs.end()) << ::testing::PrintToString(fs);
}

TEST(IDE001, S15_ALocalOfAClosedBlockIsntCompleted) {
    Workspace ws;
    const std::string text =
        "task lib {\n  use rule.cxx.library\n  switch config.os {\n    case \"linux\" {\n      let v = \"1\"\n    }\n    default { }\n  }\n"
        "  cxx.defines = [\"V=${v\n}\n";
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, localsText));
    s.Handle(change(uri, text));
    auto out = s.Handle(at("textDocument/completion", 22, uri, 8, 23));
    auto ls = labels(out[0]["result"]);
    EXPECT_EQ(std::find(ls.begin(), ls.end(), "v"), ls.end()) << ::testing::PrintToString(ls);
}

TEST(IDE001, S16_HoverOnALocalShowsItsTypeAndItsLet) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), localsText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, localsText));
    auto out = s.Handle(at("textDocument/hover", 23, uri, 5, 25));
    ASSERT_EQ(out.size(), 1u);
    ASSERT_TRUE(out[0]["result"].IsObject());
    std::string md(out[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("gen"), std::string::npos) << md;
    EXPECT_NE(md.find("path"), std::string::npos) << md;
    EXPECT_NE(md.find("lib/jolt.build line 4"), std::string::npos) << md;
    // A local without a declared type: the type of its literal.
    auto v = s.Handle(at("textDocument/hover", 24, uri, 2, 7));
    std::string vmd(v[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(vmd.find("string"), std::string::npos) << vmd;
}

TEST(IDE001, S17_GoToTheDefinitionOfALocal) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), localsText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, localsText));
    auto out = s.Handle(at("textDocument/definition", 25, uri, 5, 25));
    ASSERT_EQ(out.size(), 1u);
    const auto& loc = out[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    EXPECT_EQ(std::string(loc["uri"].AsString()), uri);
    EXPECT_EQ(loc["range"]["start"]["line"].AsNumber(), 3);
}

TEST(IDE001, S18_AbstractTasksAreCompletedAsBasesNotInRequires) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "fw").str());
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "fw", "jolt.build").str(), "abstract task fw.base {\n  param board: string\n}\n\ntask fw : fw.base {\n}\n");
    const std::string app = "task app {\n  requires = [f]\n}\n";
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, app));
    auto out = s.Handle(at("textDocument/completion", 26, uri, 1, 15));
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "fw"), ls.end()) << ::testing::PrintToString(ls);
    EXPECT_EQ(std::find(ls.begin(), ls.end(), "fw.base"), ls.end()) << ::testing::PrintToString(ls);
    // After task <name> :, abstract tasks are completed.
    s.Handle(change(uri, "task app : f\n"));
    auto base = s.Handle(at("textDocument/completion", 27, uri, 0, 12));
    auto bs = labels(base[0]["result"]);
    EXPECT_NE(std::find(bs.begin(), bs.end(), "fw.base"), bs.end()) << ::testing::PrintToString(bs);
}

// ---- export blocks and provide (IDE-001 rules 4 and 12, DSL-009, DSL-008)

namespace {

// The task "net" uses rule.cxx.library; line 3 (0-based) is a statement of
// its export headers block (S19).
std::string exportText(const std::string& statement) {
    return "task net {\n  use rule.cxx.library\n  export headers {\n" + statement + "\n  }\n  cxx.sources = [\"a.cpp\"]\n}\n";
}

}  // namespace

TEST(IDE001, S19_FamilyAddressesAreCompletedInAnExportBlock) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    auto opened = s.Handle(open(uri, exportText("    defines += cxx.defines")));
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << std::string(opened[0]["params"]["diagnostics"].AsArray()[0]["message"].AsString());
    s.Handle(change(uri, exportText("    defines += cxx.")));
    auto out = s.Handle(at("textDocument/completion", 23, uri, 3, 19));
    auto ls = labels(out[0]["result"]);
    EXPECT_TRUE(has(ls, "cxx.sources"));
    EXPECT_TRUE(has(ls, "cxx.defines"));
}

// The server formats as jolt fmt does: provides becomes provide (IDE-001
// rule 12, DSL-017).
TEST(IDE001, FormattingRewritesProvidesToProvide) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("rules/gen.rules");
    s.Handle(open(uri, "rule gen.pp {\n  provides sources += [\"a.cc\"]\n}\n"));
    auto out = s.Handle(parse(std::format(R"({{"jsonrpc":"2.0","id":24,"method":"textDocument/formatting","params":{{"textDocument":{{"uri":"{}"}}}}}})", uri)));
    ASSERT_EQ(out.size(), 1u);
    const auto& edits = out[0]["result"].AsArray();
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(std::string(edits[0]["newText"].AsString()), "rule gen.pp {\n  provide sources += [\"a.cc\"]\n}\n");
}

// ---- namespaces and tasks lists of include entries (IDE-001 rules 3-7, DSL-030)

namespace {

// The workspace root includes third_party/protobuf, whose tasks protoc and
// protobuf (with their documentation) are third_party.protobuf.protoc and
// third_party.protobuf.protobuf; with a list, the root sees only protoc.
// app/jolt.build is the root's recipe the tests open.
void namespacedWorkspace(const Workspace& ws, const std::string& tasks) {
    const std::string pb = filepath::Join(ws.root, "third_party", "protobuf").str();
    mkdirAll(filepath::Join(pb, "protoc").str());
    mkdirAll(filepath::Join(pb, "protobuf").str());
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(pb, "jolt.workspace").str(), "workspace {\n}\n");
    writeFile(filepath::Join(pb, "protoc", "jolt.build").str(), "# The protobuf compiler.\ntask protoc {\n  requires = [protobuf]\n}\n");
    writeFile(filepath::Join(pb, "protobuf", "jolt.build").str(), "# The protobuf library.\ntask protobuf {\n}\n");
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(),
              "workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ dir = \"third_party/protobuf\", namespace = \"third_party.protobuf\"" +
                  tasks + " }]\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
}

std::string diagnosticsText(const Value& published) {
    std::string s;
    for (const auto& d : published["params"]["diagnostics"].AsArray()) {
        s += std::format("{}:{}: {}\n", d["range"]["start"]["line"].AsNumber(), d["range"]["start"]["character"].AsNumber(), std::string(d["message"].AsString()));
    }
    return s;
}

}  // namespace

TEST(IDE001, DSL030_CompletionOffersNamespacedTasks) {
    Workspace ws;
    namespacedWorkspace(ws, ", tasks = [\"protoc\"]");
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    auto opened = s.Handle(open(uri, "task app {\n  requires = [third_party.protobuf.protoc]\n}\n"));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(opened[0]);
    // Their full names, and not the task the list hides.
    s.Handle(change(uri, "task app {\n  requires = [third_party.pro]\n}\n"));
    auto out = s.Handle(at("textDocument/completion", 30, uri, 1, 28));
    auto ls = labels(out[0]["result"]);
    EXPECT_TRUE(has(ls, "third_party.protobuf.protoc")) << ::testing::PrintToString(ls);
    EXPECT_TRUE(has(ls, "app")) << ::testing::PrintToString(ls);
    EXPECT_FALSE(has(ls, "third_party.protobuf.protobuf")) << ::testing::PrintToString(ls);
    EXPECT_FALSE(has(ls, "protoc")) << ::testing::PrintToString(ls);
    EXPECT_FALSE(has(ls, "protobuf")) << ::testing::PrintToString(ls);
    // Each replaces the whole dotted name typed so far.
    for (const auto& item : out[0]["result"]["items"].AsArray()) {
        EXPECT_EQ(item["textEdit"]["range"]["start"]["character"].AsNumber(), 14);
    }
}

TEST(IDE001, DSL030_HoverAndDefinitionOfANamespacedTask) {
    Workspace ws;
    namespacedWorkspace(ws, "");
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    s.Handle(open(uri, "task app {\n  requires = [third_party.protobuf.protoc]\n}\n"));
    auto hover = s.Handle(at("textDocument/hover", 31, uri, 1, 30));
    ASSERT_EQ(hover.size(), 1u);
    ASSERT_TRUE(hover[0]["result"].IsObject());
    std::string md(hover[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("task third_party.protobuf.protoc"), std::string::npos) << md;
    EXPECT_NE(md.find("The protobuf compiler."), std::string::npos) << md;
    EXPECT_NE(md.find("third_party/protobuf/protoc/jolt.build line 2"), std::string::npos) << md;
    auto def = s.Handle(at("textDocument/definition", 32, uri, 1, 30));
    ASSERT_EQ(def.size(), 1u);
    ASSERT_TRUE(def[0]["result"].IsObject());
    EXPECT_EQ(std::string(def[0]["result"]["uri"].AsString()), ws.uri("third_party/protobuf/protoc/jolt.build"));
    EXPECT_EQ(def[0]["result"]["range"]["start"]["line"].AsNumber(), 1);
}

// Diagnostics resolve names as jolt build does: the full name, and a task
// the include entry's tasks doesn't list is DSL-030 rule 7's error.
TEST(IDE001, DSL030_DiagnosticsResolveNamesAsJoltBuild) {
    Workspace ws;
    namespacedWorkspace(ws, ", tasks = [\"protoc\"]");
    jolt::lsp::Server s;
    std::string uri = ws.uri("app/jolt.build");
    auto unlisted = s.Handle(open(uri, "task app {\n  requires = [third_party.protobuf.protobuf]\n}\n"));
    ASSERT_EQ(unlisted.size(), 1u);
    const auto& diags = unlisted[0]["params"]["diagnostics"].AsArray();
    ASSERT_EQ(diags.size(), 1u) << diagnosticsText(unlisted[0]);
    std::string message(diags[0]["message"].AsString());
    EXPECT_NE(message.find("\"third_party.protobuf.protobuf\""), std::string::npos) << message;
    EXPECT_NE(message.find("the include entry at jolt.workspace:3 doesn't list it"), std::string::npos) << message;
    EXPECT_EQ(diags[0]["range"]["start"]["line"].AsNumber(), 1) << message;
    // Its name in its own workspace isn't the root's name for it.
    auto own = s.Handle(change(uri, "task app {\n  requires = [protoc]\n}\n"));
    std::string text = diagnosticsText(own[0]);
    EXPECT_NE(text.find("there is no task named \"protoc\""), std::string::npos) << text;
    auto good = s.Handle(change(uri, "task app {\n  requires = [third_party.protobuf.protoc]\n}\n"));
    EXPECT_TRUE(good[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(good[0]);
}

// Diagnostics use the open editors' contents (IDE-001 rule 3), also those
// of an included workspace's recipes: a task only the editor defines there
// is known by its full name.
TEST(IDE001, DSL030_AnIncludedRecipeOnlyTheEditorHasIsUsed) {
    Workspace ws;
    namespacedWorkspace(ws, "");
    jolt::lsp::Server s;
    s.Handle(open(ws.uri("third_party/protobuf/protoc/jolt.build"), "# The protobuf compiler.\ntask protoc {\n  requires = [protobuf]\n}\n\ntask protoc_plugin {\n}\n"));
    auto out = s.Handle(open(ws.uri("app/jolt.build"), "task app {\n  requires = [third_party.protobuf.protoc_plugin]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(out[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(out[0]);
}

// ---- a recipe of an included workspace is checked as part of the
// outermost workspace that includes it (IDE-001 rule 1)

namespace {

const char* s20Config = "\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";

}  // namespace

TEST(IDE001, S20_ARecipeOfAnIncludedWorkspaceIsCheckedAsPartOfTheWorkspaceThatIncludesIt) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(),
              std::string("workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ dir = \"third_party/protobuf\", namespace = \"pb\" }]\n}") + s20Config);
    mkdirAll(filepath::Join(ws.root, "zlib").str());
    writeFile(filepath::Join(ws.root, "zlib", "jolt.build").str(), "# The root's zlib.\ntask zlib {\n}\n");
    mkdirAll(filepath::Join(ws.root, "third_party", "protobuf").str());
    writeFile(filepath::Join(ws.root, "third_party", "protobuf", "jolt.workspace").str(), "workspace {\n}\n");
    const std::string text = "task protobuf {\n  requires = [zlib]\n}\n";
    writeFile(filepath::Join(ws.root, "third_party", "protobuf", "jolt.build").str(), text);
    jolt::lsp::Server s;
    std::string uri = ws.uri("third_party/protobuf/jolt.build");
    auto opened = s.Handle(open(uri, text));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(opened[0]);
    // Go to definition on zlib leads to the root's task.
    auto def = s.Handle(at("textDocument/definition", 40, uri, 1, 15));
    ASSERT_EQ(def.size(), 1u);
    ASSERT_TRUE(def[0]["result"].IsObject());
    EXPECT_EQ(std::string(def[0]["result"]["uri"].AsString()), ws.uri("zlib/jolt.build"));
    EXPECT_EQ(def[0]["result"]["range"]["start"]["line"].AsNumber(), 1);
    auto hover = s.Handle(at("textDocument/hover", 41, uri, 1, 15));
    ASSERT_TRUE(hover[0]["result"].IsObject());
    std::string md(hover[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("The root's zlib."), std::string::npos) << md;
    EXPECT_NE(md.find("zlib/jolt.build line 2"), std::string::npos) << md;
    // Completion offers the names the recipe can write: its own task by its
    // own name, and the root's.
    s.Handle(change(uri, "task protobuf {\n  requires = [z]\n}\n"));
    auto out = s.Handle(at("textDocument/completion", 42, uri, 1, 15));
    auto ls = labels(out[0]["result"]);
    EXPECT_TRUE(has(ls, "zlib")) << ::testing::PrintToString(ls);
    EXPECT_TRUE(has(ls, "protobuf")) << ::testing::PrintToString(ls);
    // A name neither workspace defines is DSL-007's error, as in a build.
    auto bad = s.Handle(change(uri, "task protobuf {\n  requires = [zstd]\n}\n"));
    EXPECT_NE(diagnosticsText(bad[0]).find("there is no task named \"zstd\""), std::string::npos) << diagnosticsText(bad[0]);
}

// The outermost workspace: the root includes mid, which includes inner;
// inner's recipe requires the root's zlib.
TEST(IDE001, S20_TheOutermostWorkspaceThatIncludesItThroughAnother) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(),
              std::string("workspace {\n  default_config = linux-amd64-gcc\n  include        = [\"mid\"]\n}") + s20Config);
    mkdirAll(filepath::Join(ws.root, "zlib").str());
    writeFile(filepath::Join(ws.root, "zlib", "jolt.build").str(), "task zlib {\n}\n");
    mkdirAll(filepath::Join(ws.root, "mid", "inner").str());
    writeFile(filepath::Join(ws.root, "mid", "jolt.workspace").str(), "workspace {\n  include = [{ dir = \"inner\", namespace = \"in\" }]\n}\n");
    writeFile(filepath::Join(ws.root, "mid", "inner", "jolt.workspace").str(), "workspace {\n}\n");
    const std::string text = "task inner {\n  requires = [zlib]\n}\n";
    jolt::lsp::Server s;
    std::string uri = ws.uri("mid/inner/jolt.build");
    auto opened = s.Handle(open(uri, text));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(opened[0]);
    auto def = s.Handle(at("textDocument/definition", 43, uri, 1, 15));
    ASSERT_TRUE(def[0]["result"].IsObject());
    EXPECT_EQ(std::string(def[0]["result"]["uri"].AsString()), ws.uri("zlib/jolt.build"));
}

// A workspace that no jolt.workspace above it includes is checked on its
// own: the enclosing directory's tasks aren't known there.
TEST(IDE001, S20_AWorkspaceNoneIncludesIsCheckedOnItsOwn) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "zlib").str());
    writeFile(filepath::Join(ws.root, "zlib", "jolt.build").str(), "task zlib {\n}\n");
    mkdirAll(filepath::Join(ws.root, "other").str());
    writeFile(filepath::Join(ws.root, "other", "jolt.workspace").str(), std::string("workspace {\n  default_config = linux-amd64-gcc\n}") + s20Config);
    jolt::lsp::Server s;
    auto opened = s.Handle(open(ws.uri("other/jolt.build"), "task other {\n  requires = [zlib]\n}\n"));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_NE(diagnosticsText(opened[0]).find("there is no task named \"zlib\""), std::string::npos) << diagnosticsText(opened[0]);
}

// A file of an unpacked remote include (DSL-024) is checked as part of the
// workspace whose build unpacked it, and isn't held to the canonical
// format (DSL-017 rule 14).
TEST(IDE001, S20_ARemoteIncludesFileIsCheckedInTheWorkspaceThatIncludesIt) {
    Workspace ws;
    const std::string sha(64, 'a');
    writeFile(filepath::Join(ws.root, "jolt.workspace").str(),
              std::string("workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ url = \"https://example.com/pkgs.tar.gz\", sha256 = \"") + sha +
                  "\", tasks = [\"curl\"] }]\n}" + s20Config);
    const std::string remote = filepath::Join(ws.root, ".jolt", "remote", sha).str();
    mkdirAll(filepath::Join(remote, "zlib").str());
    mkdirAll(filepath::Join(remote, "curl").str());
    writeFile(filepath::Join(remote, "jolt.workspace").str(), "workspace {\n}\n");
    writeFile(filepath::Join(remote, "zlib", "jolt.build").str(), "task zlib {\n}\n");
    const std::string text = "task curl {\n    requires=[zlib]\n}\n";  // not in canonical format
    writeFile(filepath::Join(remote, "curl", "jolt.build").str(), text);
    jolt::lsp::Server s;
    std::string uri = ws.uri(".jolt/remote/" + sha + "/curl/jolt.build");
    auto opened = s.Handle(open(uri, text));
    ASSERT_EQ(opened.size(), 1u);
    EXPECT_TRUE(opened[0]["params"]["diagnostics"].AsArray().empty()) << diagnosticsText(opened[0]);
    auto def = s.Handle(at("textDocument/definition", 44, uri, 1, 15));
    ASSERT_TRUE(def[0]["result"].IsObject());
    EXPECT_EQ(std::string(def[0]["result"]["uri"].AsString()), ws.uri(".jolt/remote/" + sha + "/zlib/jolt.build"));
}

namespace {

// A workspace preset and a task that applies a builtin one (DSL-032):
// use preset.release is line 7, use final preset.cxx.strict line 8.
const char* presetsText = "# Our C++ settings.\npreset ours {\n  cxx.std = \"c++26\"\n}\n\ntask lib {\n  use preset.release\n  use final preset.cxx.strict\n"
                          "  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n";

Value request(const char* method, int id, Value params) {
    return Value(Value::object{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}});
}

}  // namespace

// DSL-032 rule 6, IDE-001 rule 11: use preset. and use final preset. complete
// the workspace's presets and the builtin ones.
TEST(IDE001, DSL032_BuiltinPresetsAreCompletedAfterUsePreset) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, presetsText));
    for (const char* line : {"  use preset.\n", "  use final preset.\n"}) {
        std::string typing = presetsText;
        typing.replace(typing.find("  use preset.release\n"), 21, line);
        s.Handle(change(uri, typing));
        auto out = s.Handle(at("textDocument/completion", 4, uri, 6, static_cast<int>(std::string(line).size() - 1)));
        ASSERT_EQ(out.size(), 1u);
        auto ls = labels(out[0]["result"]);
        for (const char* name : {"ours", "release", "release_debug_info", "debug", "min_size", "cxx.strict", "cxx.asan", "rust.release", "zig.min_size"}) {
            EXPECT_NE(std::find(ls.begin(), ls.end(), name), ls.end()) << line << name;
        }
    }
}

TEST(IDE001, DSL032_HoverOverABuiltinPresetShowsItsValues) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, presetsText));
    auto out = s.Handle(at("textDocument/hover", 5, uri, 7, 22));  // preset.cxx.strict
    ASSERT_EQ(out.size(), 1u);
    std::string md(out[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("builtin preset cxx.strict"), std::string::npos) << md;
    EXPECT_NE(md.find("cxx.warnings = \"strict\""), std::string::npos) << md;
    auto rel = s.Handle(at("textDocument/hover", 6, uri, 6, 14));  // preset.release
    std::string r(rel[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(r.find("use preset.cxx.release"), std::string::npos) << r;
    EXPECT_NE(r.find("use preset.zig.release"), std::string::npos) << r;
}

// Go to definition opens a builtin preset read-only: a jolt-builtin: URI,
// whose text jolt/builtinSource gives.
TEST(IDE001, DSL032_GoToTheDefinitionOfABuiltinPresetOpensItReadOnly) {
    Workspace ws;
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, presetsText));
    auto out = s.Handle(at("textDocument/definition", 7, uri, 6, 14));
    ASSERT_EQ(out.size(), 1u);
    const auto& loc = out[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    const std::string target(loc["uri"].AsString());
    EXPECT_EQ(target, "jolt-builtin:///presets.rules");
    const int line = static_cast<int>(loc["range"]["start"]["line"].AsNumber());
    // The client may give the URI back as jolt-builtin:/presets.rules.
    for (const std::string& u : {target, std::string("jolt-builtin:/presets.rules")}) {
        auto src = s.Handle(request("jolt/builtinSource", 8, Value(Value::object{{"uri", gopp::string(u)}})));
        ASSERT_EQ(src.size(), 1u);
        ASSERT_TRUE(src[0]["result"].IsString()) << u;
        const std::string text(src[0]["result"].AsString());
        std::size_t at = 0;
        for (int k = 0; k < line; ++k) at = text.find('\n', at) + 1;
        EXPECT_EQ(text.substr(at, 16), "preset release {") << u;
    }
    auto bad = s.Handle(request("jolt/builtinSource", 9, Value(Value::object{{"uri", "jolt-builtin:///nothing.rules"}})));
    ASSERT_EQ(bad.size(), 1u);
    EXPECT_TRUE(bad[0]["error"].IsObject());
    // A workspace preset's is its file and line.
    std::string own = presetsText;
    own.replace(own.find("preset.release"), 14, "preset.ours");
    s.Handle(change(uri, own));
    auto ours = s.Handle(at("textDocument/definition", 10, uri, 6, 14));
    ASSERT_TRUE(ours[0]["result"].IsObject());
    EXPECT_EQ(std::string(ours[0]["result"]["uri"].AsString()), uri);
    EXPECT_EQ(ours[0]["result"]["range"]["start"]["line"].AsNumber(), 1);
}

// ---- optional values (DSL-033 rule 10)

namespace {

const char* optionalRules = "rule gen {\n  param header: path? = none\n  param name: string = \"x\"\n}\n";
const char* optionalText = "task lib {\n  use rule.gen\n  let s: string? = none\n  gen.header = \"h\"\n}\n";

}  // namespace

TEST(IDE001, DSL033_NoneIsCompletedWhereAnOptionalValueIsExpected) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), optionalRules);
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), optionalText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, optionalText));
    s.Handle(change(uri, "task lib {\n  use rule.gen\n  gen.header = n\n}\n"));
    auto out = s.Handle(at("textDocument/completion", 40, uri, 2, 16));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "none"), ls.end()) << ::testing::PrintToString(ls);
    // Not for a string param.
    s.Handle(change(uri, "task lib {\n  use rule.gen\n  gen.name = n\n}\n"));
    auto str = s.Handle(at("textDocument/completion", 41, uri, 2, 14));
    auto ss = labels(str[0]["result"]);
    EXPECT_EQ(std::find(ss.begin(), ss.end(), "none"), ss.end()) << ::testing::PrintToString(ss);
    // The default of a param of an optional type.
    s.Handle(change(uri, "task lib {\n  param p: int? = n\n}\n"));
    auto def = s.Handle(at("textDocument/completion", 42, uri, 1, 19));
    auto ds = labels(def[0]["result"]);
    EXPECT_NE(std::find(ds.begin(), ds.end(), "none"), ds.end()) << ::testing::PrintToString(ds);
}

TEST(IDE001, DSL033_HoverShowsTheOptionalType) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), optionalRules);
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), optionalText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, optionalText));
    auto rule = s.Handle(at("textDocument/hover", 43, uri, 1, 9));
    ASSERT_TRUE(rule[0]["result"].IsObject());
    std::string md(rule[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("param header: path? = none"), std::string::npos) << md;
    auto local = s.Handle(at("textDocument/hover", 44, uri, 2, 6));
    ASSERT_TRUE(local[0]["result"].IsObject());
    std::string lmd(local[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(lmd.find("string?"), std::string::npos) << lmd;
}

TEST(IDE001, DSL033_TheErrorsOfOptionalValuesAreMarkedAtTheirLocations) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), optionalRules);
    const std::string text = "task lib {\n  use rule.gen\n  let none = 1\n}\n";
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), text);
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("lib/jolt.build"), text));
    ASSERT_EQ(out.size(), 1u);
    auto error = [](const Value::array& diags) -> std::pair<std::string, int> {
        for (const auto& d : diags) {
            if (d["severity"].AsNumber() == 1) return {std::string(d["message"].AsString()), static_cast<int>(d["range"]["start"]["line"].AsNumber())};
        }
        return {"(no error)", -1};
    };
    auto [msg, line] = error(out[0]["params"]["diagnostics"].AsArray());
    EXPECT_NE(msg.find("reserved"), std::string::npos) << msg;
    EXPECT_EQ(line, 2) << msg;
    // none for a type that isn't optional (rule 2).
    const std::string typed = "task lib {\n  use rule.gen\n  gen.name = none\n}\n";
    auto t = s.Handle(change(ws.uri("lib/jolt.build"), typed));
    ASSERT_EQ(t.size(), 1u);
    auto [tmsg, tline] = error(t[0]["params"]["diagnostics"].AsArray());
    EXPECT_NE(tmsg.find("expected string, found none"), std::string::npos) << tmsg;
    EXPECT_EQ(tline, 2) << tmsg;
}

// ---- enum types (DSL-041 rule 12)

namespace {

const char* enumRules = "rule warn {\n  param warnings: enum { default, all, extra } = default\n  param name: string = \"x\"\n}\n";
const char* enumText = "task lib {\n  use rule.warn\n  let level: enum { all, extra } = all\n  warn.warnings = extra\n}\n";

}  // namespace

TEST(IDE001, DSL041_TheNamesOfAnEnumTypeAreCompletedWhereItsValueIsExpected) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "warn.rules").str(), enumRules);
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), enumText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, enumText));
    s.Handle(change(uri, "task lib {\n  use rule.warn\n  warn.warnings = e\n}\n"));
    auto out = s.Handle(at("textDocument/completion", 50, uri, 2, 19));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    for (const char* n : {"default", "all", "extra"}) EXPECT_NE(std::find(ls.begin(), ls.end(), n), ls.end()) << n << ::testing::PrintToString(ls);
    // Not for a string param.
    s.Handle(change(uri, "task lib {\n  use rule.warn\n  warn.name = e\n}\n"));
    auto str = s.Handle(at("textDocument/completion", 51, uri, 2, 15));
    auto ss = labels(str[0]["result"]);
    EXPECT_EQ(std::find(ss.begin(), ss.end(), "extra"), ss.end()) << ::testing::PrintToString(ss);
    // In the rule's use block, and the default of a param of an enum type.
    s.Handle(change(uri, "task lib {\n  use rule.warn {\n    warnings = e\n  }\n}\n"));
    auto use = s.Handle(at("textDocument/completion", 52, uri, 2, 16));
    auto us = labels(use[0]["result"]);
    EXPECT_NE(std::find(us.begin(), us.end(), "extra"), us.end()) << ::testing::PrintToString(us);
    s.Handle(change(uri, "task lib {\n  param p: enum { fast, small }? = f\n}\n"));
    auto def = s.Handle(at("textDocument/completion", 53, uri, 1, 35));
    auto ds = labels(def[0]["result"]);
    EXPECT_NE(std::find(ds.begin(), ds.end(), "fast"), ds.end()) << ::testing::PrintToString(ds);
    EXPECT_NE(std::find(ds.begin(), ds.end(), "small"), ds.end()) << ::testing::PrintToString(ds);
    EXPECT_NE(std::find(ds.begin(), ds.end(), "none"), ds.end()) << ::testing::PrintToString(ds);
}

TEST(IDE001, DSL041_HoverShowsTheEnumType) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "warn.rules").str(), enumRules);
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), enumText);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, enumText));
    auto rule = s.Handle(at("textDocument/hover", 54, uri, 1, 9));
    ASSERT_TRUE(rule[0]["result"].IsObject());
    std::string md(rule[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("param warnings: enum { default, all, extra } = default"), std::string::npos) << md;
    auto local = s.Handle(at("textDocument/hover", 55, uri, 2, 6));
    ASSERT_TRUE(local[0]["result"].IsObject());
    std::string lmd(local[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(lmd.find("enum { all, extra }"), std::string::npos) << lmd;
}

TEST(IDE001, DSL041_TheErrorsOfEnumValuesAreMarkedAtTheirLocations) {
    Workspace ws;
    writeFile(filepath::Join(ws.root, "rules", "warn.rules").str(), enumRules);
    const std::string text = "task lib {\n  use rule.warn\n  warn.warnings = pedantic\n}\n";
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), text);
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("lib/jolt.build"), text));
    ASSERT_EQ(out.size(), 1u);
    auto error = [](const Value::array& diags) -> std::pair<std::string, int> {
        for (const auto& d : diags) {
            if (d["severity"].AsNumber() == 1) return {std::string(d["message"].AsString()), static_cast<int>(d["range"]["start"]["line"].AsNumber())};
        }
        return {"(no error)", -1};
    };
    auto [msg, line] = error(out[0]["params"]["diagnostics"].AsArray());
    EXPECT_NE(msg.find("pedantic"), std::string::npos) << msg;
    EXPECT_NE(msg.find("default, all, extra"), std::string::npos) << msg;
    EXPECT_EQ(line, 2) << msg;
    // A string where the enum type's value is expected (rule 4).
    const std::string quoted = "task lib {\n  use rule.warn\n  warn.warnings = \"all\"\n}\n";
    auto q = s.Handle(change(ws.uri("lib/jolt.build"), quoted));
    ASSERT_EQ(q.size(), 1u);
    auto [qmsg, qline] = error(q[0]["params"]["diagnostics"].AsArray());
    EXPECT_NE(qmsg.find("without the quotes"), std::string::npos) << qmsg;
    EXPECT_EQ(qline, 2) << qmsg;
}

// DSL-038 rule 7: the entries of a class's list<task> param are requires
// entries to the language server: go to definition opens the task, and
// completion offers task names.
TEST(DSL038, TheLanguageServerTreatsListOfTaskEntriesAsRequiresEntries) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "net").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), libText);
    writeFile(filepath::Join(ws.root, "rules", "c.classes").str(),
              "class c {\n  param deps: list<task> = []\n\n  task ${name} {\n    requires = deps\n  }\n}\n");
    const std::string net = "component net {\n  use class.c\n  deps = [lib]\n}\n";
    writeFile(filepath::Join(ws.root, "net", "jolt.build").str(), net);
    jolt::lsp::Server s;
    std::string uri = ws.uri("net/jolt.build");
    s.Handle(open(uri, net));
    auto def = s.Handle(at("textDocument/definition", 11, uri, 2, 11));
    ASSERT_EQ(def.size(), 1u);
    const auto& loc = def[0]["result"];
    ASSERT_TRUE(loc.IsObject());
    EXPECT_EQ(std::string(loc["uri"].AsString()), ws.uri("lib/jolt.build"));
    auto out = s.Handle(at("textDocument/completion", 12, uri, 2, 11));
    ASSERT_EQ(out.size(), 1u);
    auto ls = labels(out[0]["result"]);
    EXPECT_NE(std::find(ls.begin(), ls.end(), "lib"), ls.end());
    EXPECT_NE(std::find(ls.begin(), ls.end(), "net"), ls.end());
}

// DSL-043: a value outside an int param's range that a requires entry
// gives is shown at that value, and the hover of the param shows its range
// where it shows allowed values (rule 10).
TEST(DSL043, S03_AValueOutsideTheRangeInARequiresEntryIsShownAtThatValue) {
    Workspace ws;
    mkdirAll(filepath::Join(ws.root, "app").str());
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), "task lib {\n  param jobs: int in 1..64 = 4\n}\n");
    jolt::lsp::Server s;
    auto out = s.Handle(open(ws.uri("app/jolt.build"), "# The application.\ntask app {\n  # its library\n  requires = [lib { jobs = 65 }]\n}\n"));
    ASSERT_EQ(out.size(), 1u);
    const auto& diags = out[0]["params"]["diagnostics"].AsArray();
    auto error = std::find_if(diags.begin(), diags.end(), [](const Value& d) { return d["severity"].AsNumber() == 1; });
    ASSERT_NE(error, diags.end());
    std::string message((*error)["message"].AsString());
    EXPECT_NE(message.find("the parameter \"jobs\" of \"lib\" can't be 65; it is from 1 to 64"), std::string::npos) << message;
    EXPECT_EQ((*error)["range"]["start"]["line"].AsNumber(), 3) << message;
    EXPECT_EQ((*error)["range"]["start"]["character"].AsNumber(), 27) << message;
}

TEST(DSL043, S14_HoverShowsTheRangeOfAParam) {
    Workspace ws;
    const std::string rules = "rule gen.run {\n  # How often it runs.\n  param repeat: int in 1.. = 1\n\n  job {\n    outputs = [\"x.txt\"]\n    run     = [\"gen\", \"${repeat}\"]\n  }\n}\n";
    const std::string text = "task lib {\n  param jobs: int in 1..64 = 4\n  use rule.gen.run {\n    repeat = jobs\n  }\n}\n";
    writeFile(filepath::Join(ws.root, "rules", "gen.rules").str(), rules);
    writeFile(filepath::Join(ws.root, "lib", "jolt.build").str(), text);
    jolt::lsp::Server s;
    std::string uri = ws.uri("lib/jolt.build");
    s.Handle(open(uri, text));
    // Over jobs, read in the use block.
    auto param = s.Handle(at("textDocument/hover", 51, uri, 3, 14));
    ASSERT_TRUE(param[0]["result"].IsObject());
    std::string md(param[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(md.find("param jobs: int in 1..64 = 4"), std::string::npos) << md;
    // Over the rule's param, by its short name in the use block.
    auto rule = s.Handle(at("textDocument/hover", 52, uri, 3, 6));
    ASSERT_TRUE(rule[0]["result"].IsObject());
    std::string rmd(rule[0]["result"]["contents"]["value"].AsString());
    EXPECT_NE(rmd.find("param repeat: int in 1.. = 1"), std::string::npos) << rmd;
}

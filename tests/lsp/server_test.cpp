// Tests of jolt lsp (IDE-001, ADR-0012): Server::Handle and the
// Content-Length framing of Serve.
#include "lsp/server.hpp"

#include <gopp/bytes.hpp>
#include <gopp/encoding/json.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace {

namespace json = gopp::json;
namespace fs = std::filesystem;
using json::Value;

Value parse(std::string_view text) {
    Value v;
    EXPECT_FALSE(json::Unmarshal(text, &v)) << text;
    return v;
}

struct Workspace {
    fs::path root;
    Workspace() {
        root = fs::temp_directory_path() / ("jolt-lsp-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(root);
        fs::create_directories(root / "lib");
        std::ofstream(root / "jolt.workspace") << "rules = \"rules\"\n";
    }
    ~Workspace() { fs::remove_all(root); }
    std::string uri(const std::string& rel) const { return "file://" + (root / rel).string(); }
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
    std::string text = "# The network library.\ntask lib {\n  sources=[\"a.cpp\"]\n}\n";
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
    EXPECT_NE(formatted.find("  sources = [\"a.cpp\"]\n"), std::string::npos) << formatted;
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

#include "lsp/server.hpp"

#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "engine/discover.hpp"
#include "engine/session.hpp"

#include <array>
#include <format>

namespace jolt::lsp {

namespace json = gopp::json;
namespace fs = std::filesystem;
using json::Value;

namespace {

std::string pathOf(const std::string& uri) {
    std::string p = uri.starts_with("file://") ? uri.substr(7) : uri;
    // Percent-decoding of the characters VS Code encodes in paths.
    std::string out;
    for (std::size_t k = 0; k < p.size(); ++k) {
        if (p[k] == '%' && k + 2 < p.size()) {
            out += static_cast<char>(std::stoi(p.substr(k + 1, 2), nullptr, 16));
            k += 2;
        } else {
            out += p[k];
        }
    }
    return out;
}

// An LSP position is 0-based; recipes count lines and columns from 1.
Value position(int line, int col) { return Value(Value::object{{"line", line - 1}, {"character", col - 1}}); }

Value range(int line, int col, int endLine, int endCol) {
    return Value(Value::object{{"start", position(line, col)}, {"end", position(endLine, endCol)}});
}

Value diagnostic(const dsl::Error& e, int severity) {
    return Value(Value::object{{"range", range(e.pos.line, e.pos.col, e.pos.line, e.pos.col + 1)},
                               {"severity", severity},
                               {"source", "jolt"},
                               {"message", gopp::string(e.message)}});
}

Value response(const Value& id, Value result) { return Value(Value::object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}); }

Value errorResponse(const Value& id, int code, const std::string& message) {
    return Value(Value::object{{"jsonrpc", "2.0"}, {"id", id}, {"error", Value(Value::object{{"code", code}, {"message", gopp::string(message)}})}});
}

Value notification(const char* method, Value params) {
    return Value(Value::object{{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
}

int lineCount(const std::string& s) {
    int n = 1;
    for (char c : s) n += c == '\n';
    return n;
}

// An error of the session, file:line:col: message, at its position if it is
// in file; otherwise at the first line, naming where it is (IDE-001).
Value sessionDiagnostic(const std::string& error, const std::string& file) {
    auto num = [&](std::size_t& at, int& n) {
        std::size_t start = at;
        while (at < error.size() && error[at] >= '0' && error[at] <= '9') ++at;
        if (at == start) return false;
        n = std::stoi(error.substr(start, at - start));
        return true;
    };
    std::string where;
    int line = 0, col = 0;
    std::string message = error;
    if (auto c1 = error.find(':'); c1 != std::string::npos && c1 > 0 && error.find(' ') > c1) {
        std::size_t at = c1 + 1;
        if (num(at, line) && at < error.size() && error[at] == ':' && (++at, num(at, col)) && error.compare(at, 2, ": ") == 0) {
            where = error.substr(0, c1);
            message = error.substr(at + 2);
        }
    }
    if (where == file && line > 0) {
        dsl::Error e{file, {line, col > 0 ? col : 1}, message};
        return diagnostic(e, 1);
    }
    dsl::Error e{file, {1, 1}, error};
    return diagnostic(e, 1);
}

}  // namespace

std::optional<std::filesystem::path> WorkspaceRoot(const std::string& uri) {
    fs::path p = pathOf(uri);
    auto ws = engine::FindWorkspace(p.parent_path(), p.parent_path().string());
    if (auto* root = std::get_if<fs::path>(&ws)) return *root;
    return std::nullopt;
}

std::string WorkspacePath(const std::string& uri) {
    fs::path p = pathOf(uri);
    auto ws = engine::FindWorkspace(p.parent_path(), p.parent_path().string());
    if (auto* root = std::get_if<fs::path>(&ws)) return p.lexically_relative(*root).generic_string();
    return p.string();
}

Value Server::diagnostics(const std::string& uri) const {
    Value::array list;
    const std::string& text = documents_.at(uri);
    std::string path = WorkspacePath(uri);
    dsl::SourceFile src{path, text, dsl::KindOf(path)};
    // Syntax errors (DSL-001), then non-canonical formatting (DSL-017).
    dsl::ParseResult r = dsl::Parse(src);
    if (r.error) {
        list.push_back(diagnostic(*r.error, 1));
    } else if (auto root = WorkspaceRoot(uri)) {
        if (auto e = dsl::CheckFormat(src)) list.push_back(diagnostic(*e, 2));
        // Evaluation errors (IDE-001), from the open documents' contents.
        engine::SessionOptions opts;
        opts.cwd = fs::path(pathOf(uri)).parent_path();
        for (const auto& [u, t] : documents_) {
            if (auto r = WorkspaceRoot(u); r && *r == *root) opts.sources[WorkspacePath(u)] = t;
        }
        for (const auto& err : engine::CheckRecipe(opts, path).errors) list.push_back(sessionDiagnostic(err, path));
    } else if (auto e = dsl::CheckFormat(src)) {
        list.push_back(diagnostic(*e, 2));
    }
    return notification("textDocument/publishDiagnostics", Value(Value::object{{"uri", gopp::string(uri)}, {"diagnostics", Value(std::move(list))}}));
}

Value Server::formatting(const std::string& uri, bool& failed, std::string& error) const {
    const std::string& text = documents_.at(uri);
    std::string path = WorkspacePath(uri);
    auto f = dsl::Format(dsl::SourceFile{path, text, dsl::KindOf(path)});
    if (auto* e = std::get_if<dsl::SyntaxError>(&f)) {
        failed = true;
        error = e->String();
        return Value();
    }
    const std::string& formatted = std::get<std::string>(f);
    if (formatted == text) return Value(Value::array{});
    // One edit replacing the whole document, as jolt fmt writes it.
    Value edit(Value::object{{"range", range(1, 1, lineCount(text) + 1, 1)}, {"newText", gopp::string(formatted)}});
    return Value(Value::array{edit});
}

std::vector<Value> Server::Handle(const Value& m) {
    std::vector<Value> out;
    std::string method = m["method"].IsString() ? std::string(m["method"].AsString()) : std::string();
    const Value& id = m["id"];
    const Value& params = m["params"];
    bool request = !id.IsNull();

    if (method == "initialize") {
        Value caps(Value::object{
            {"textDocumentSync", 1},  // full documents
            {"documentFormattingProvider", true},
        });
        out.push_back(response(id, Value(Value::object{{"capabilities", caps}, {"serverInfo", Value(Value::object{{"name", "jolt"}})}})));
    } else if (method == "shutdown") {
        shutdown_ = true;
        out.push_back(response(id, Value()));
    } else if (method == "exit") {
        exited_ = true;
    } else if (method == "textDocument/didOpen") {
        std::string uri(params["textDocument"]["uri"].AsString());
        documents_[uri] = std::string(params["textDocument"]["text"].AsString());
        out.push_back(diagnostics(uri));
    } else if (method == "textDocument/didChange") {
        std::string uri(params["textDocument"]["uri"].AsString());
        const auto& changes = params["contentChanges"].AsArray();
        if (!changes.empty()) documents_[uri] = std::string(changes.back()["text"].AsString());
        out.push_back(diagnostics(uri));
    } else if (method == "textDocument/didClose") {
        std::string uri(params["textDocument"]["uri"].AsString());
        documents_.erase(uri);
        out.push_back(notification("textDocument/publishDiagnostics", Value(Value::object{{"uri", gopp::string(uri)}, {"diagnostics", Value(Value::array{})}})));
    } else if (method == "textDocument/formatting") {
        std::string uri(params["textDocument"]["uri"].AsString());
        if (!documents_.contains(uri)) {
            out.push_back(errorResponse(id, -32602, "the document isn't open"));
        } else {
            bool failed = false;
            std::string error;
            Value edits = formatting(uri, failed, error);
            // A document with a syntax error isn't formatted (IDE-001).
            if (failed) out.push_back(errorResponse(id, -32803, error));
            else out.push_back(response(id, std::move(edits)));
        }
    } else if (request) {
        out.push_back(errorResponse(id, -32601, "method not found: " + method));
    }
    return out;
}

int Serve(gopp::io::Reader& in, gopp::io::Writer& out) {
    Server server;
    std::string buf;
    bool eof = false;
    // More of the input, until it has at least n bytes or ends.
    auto fill = [&](std::size_t n) {
        std::array<gopp::byte, 65536> chunk;
        while (buf.size() < n && !eof) {
            auto [got, err] = in.Read(std::span<gopp::byte>(chunk.data(), chunk.size()));
            buf.append(reinterpret_cast<const char*>(chunk.data()), static_cast<std::size_t>(got));
            if (err) eof = true;
        }
    };
    while (!server.Exited()) {
        // Headers up to an empty line, then Content-Length bytes of JSON.
        std::size_t end;
        while ((end = buf.find("\r\n\r\n")) == std::string::npos && !eof) fill(buf.size() + 1);
        if (end == std::string::npos) break;
        std::size_t length = 0;
        std::string headers = buf.substr(0, end);
        if (auto at = headers.find("Content-Length:"); at != std::string::npos) length = std::stoul(headers.substr(at + 15));
        buf.erase(0, end + 4);
        fill(length);
        if (buf.size() < length) break;
        std::string body = buf.substr(0, length);
        buf.erase(0, length);
        Value message;
        if (json::Unmarshal(std::string_view(body), &message)) continue;
        for (const auto& reply : server.Handle(message)) {
            auto [data, merr] = json::Marshal(reply);
            if (merr) continue;
            std::string header = std::format("Content-Length: {}\r\n\r\n", data.size());
            out.Write(gopp::as_bytes(std::string_view(header)));
            out.Write(data);
        }
    }
    return server.ShuttingDown() ? 0 : 1;
}

}  // namespace jolt::lsp

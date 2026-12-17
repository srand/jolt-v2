// jolt lsp (IDE-001): a language server for recipes over the Language
// Server Protocol 3.17, with JSON-RPC 2.0 messages framed by Content-Length
// headers on stdin and stdout (ADR-0012).
#pragma once

#include "engine/session.hpp"

#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace jolt::lsp {

// The server's state: the open documents and what it reported for them.
// Handle is a pure step from one message to the messages it answers with,
// so that it can be tested without a client.
class Server {
public:
    // The messages to send for one received message: a response, and
    // notifications such as textDocument/publishDiagnostics.
    std::vector<gopp::json::Value> Handle(const gopp::json::Value& message);

    bool ShuttingDown() const { return shutdown_; }
    bool Exited() const { return exited_; }

private:
    std::map<std::string, std::string> documents_;  // uri -> text
    // The symbols of each workspace, by its root, from the latest
    // diagnostics of one of its files, as its recipes see them, and the
    // root of the workspace it was checked in (IDE-001 rule 1).
    std::map<std::string, engine::Symbols> symbols_;
    std::map<std::string, std::string> checkedIn_;

    // Where a file is checked (IDE-001 rule 1): the root of the outermost
    // workspace that includes the file's own workspace, or of its own;
    // the file's path relative to that root; and its own workspace's root.
    struct Place {
        std::string root;
        std::string path;
        std::string own;
    };
    std::optional<Place> place(const std::string& uri) const;
    bool reaches(const std::string& top, const std::string& target) const;
    std::optional<std::string> openOrRead(const std::string& path) const;
    bool shutdown_ = false;
    bool exited_ = false;

    gopp::json::Value diagnostics(const std::string& uri);
    gopp::json::Value completion(const std::string& uri, int line, int character) const;
    gopp::json::Value hover(const std::string& uri, int line, int character) const;
    gopp::json::Value definition(const std::string& uri, int line, int character) const;
    gopp::json::Value formatting(const std::string& uri, bool& failed, std::string& error) const;
};

// The root of the workspace that contains the file of a file:// URI.
std::optional<std::string> WorkspaceRoot(const std::string& uri);

// The workspace path of a file: uri file:///.../ws/lib/jolt.build -> lib/jolt.build,
// relative to the nearest directory with a jolt.workspace; the file's own
// path if there is none.
std::string WorkspacePath(const std::string& uri);

// Serves the protocol on in and out until the client sends exit. Returns the
// process's exit code: 0 after shutdown, 1 otherwise (LSP 3.17).
int Serve(gopp::io::Reader& in, gopp::io::Writer& out);

}  // namespace jolt::lsp

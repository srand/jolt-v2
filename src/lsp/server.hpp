// jolt lsp (IDE-001): a language server for recipes over the Language
// Server Protocol 3.17, with JSON-RPC 2.0 messages framed by Content-Length
// headers on stdin and stdout (ADR-0012).
#pragma once

#include "engine/session.hpp"

#include <gopp/chan.hpp>
#include <gopp/encoding/json.hpp>
#include <gopp/io.hpp>
#include <gopp/sync.hpp>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace jolt::lsp {

// The server's state: the open documents and what it reported for them.
// Handle is a step from one message to the messages it answers with, so
// that it can be tested without a client. The one thing the server does
// between messages is running the check jobs that its diagnostics read
// (DSL-044 rule 11), in the background, if SetEmit said where their
// diagnostics go.
class Server {
public:
    using Send = std::function<void(const gopp::json::Value&)>;

    Server() = default;
    ~Server() { Close(); }
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // The messages to send for one received message: a response, and
    // notifications such as textDocument/publishDiagnostics.
    std::vector<gopp::json::Value> Handle(const gopp::json::Value& message);
    // The same, each given to send before the server sends anything else.
    void Handle(const gopp::json::Value& message, const Send& send);

    // Where the server sends what it has to say between messages: a
    // document's diagnostics once the check jobs that its evaluation reads
    // have their results. Called for one message at a time, never while
    // Handle sends. Without it the server runs no check job.
    void SetEmit(Send emit);
    // What the server's evaluations and check jobs run with: the local
    // cache's directory and the machine file, for tests. cwd, sources and
    // requests are the server's own.
    void SetOptions(engine::SessionOptions base);
    // Waits until no check job runs in the background any more.
    void Wait();
    // Cancels the check jobs that run in the background, and waits for
    // them; the server emits nothing afterwards.
    void Close();

    bool ShuttingDown() const { return shutdown_; }
    bool Exited() const { return exited_; }

private:
    // What starts a document's diagnostics.
    enum class Trigger { opened, changed, saved, answered };

    gopp::sync::Mutex mu_;  // for everything below
    engine::SessionOptions base_;
    Send emit_;
    // The answers of the checks that the diagnostics read, for each
    // workspace root (DSL-044 rule 11): what the local cache had, or what
    // the check job gave.
    std::map<std::string, std::shared_ptr<const std::map<std::string, engine::CheckAnswer>>> answers_;
    // The check jobs of a document's tasks, looked up or running in the
    // background.
    struct Pass {
        int id = 0;
        bool run = false;            // it runs the check jobs the local cache doesn't have
        bool missing = false;        // the diagnostics that started it lacked an answer
        std::set<std::string> keys;  // the checks those diagnostics read
        gopp::chan<int> interrupts;  // cancels it
        // The document was changed (false), or opened or saved (true),
        // since: what to start when it ends.
        std::optional<bool> again;
    };
    std::map<std::string, Pass> passes_;  // by uri
    int passCount_ = 0;                    // started so far
    std::shared_ptr<gopp::sync::WaitGroup> running_ = std::make_shared<gopp::sync::WaitGroup>();

    void handle(const gopp::json::Value& message, const Send& send);
    bool planChecks(const std::string& uri, const std::string& root, const std::string& path, const engine::SessionOptions& opts,
                    const std::vector<engine::CheckAnswer>& checks, Trigger trigger);
    void checksEnded(const std::string& uri, const std::string& root, int id, std::vector<engine::CheckAnswer> got);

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

    gopp::json::Value diagnostics(const std::string& uri, Trigger trigger);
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

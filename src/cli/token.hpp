// jolt token: manage a server's token store on its host (SEC-001).
#pragma once

#include <gopp/io.hpp>

#include <istream>
#include <optional>
#include <string>
#include <variant>

namespace jolt::cli {

inline constexpr std::string_view DefaultSchedulerConfig = "/etc/jolt/scheduler.conf";

struct TokenOptions {
    // --config: the server configuration file that names the token store.
    // Without it, /etc/jolt/scheduler.conf if that file exists, and
    // /etc/jolt/cache.conf otherwise.
    std::optional<std::string> config;
    std::string role;  // --role, for create and import
    std::string id;    // for revoke
    // Where import reads the token; a terminal doesn't echo it.
    std::istream* in = nullptr;
    bool in_is_terminal = false;
    // import --file: the file that holds the token instead (its content
    // without a trailing newline; its permissions aren't checked).
    std::optional<std::string> file;
    // import --if-absent: a token the store already holds with the role
    // isn't an error (SEC-001 rule 6).
    bool if_absent = false;
};

// The token store that a server configuration file names, or an error
// naming the file: the scheduler's (DIST-004) or the shared cache's
// (CACHE-003).
struct TokenStoreLocation {
    std::string config;
    std::string store;
};
std::variant<TokenStoreLocation, std::string> FindTokenStore(const std::optional<std::string>& config);

// Each returns the exit code: 0, or 1 with an error on err naming the file
// or the token's id, never a token.
// jolt token create --role <role>: prints the new token on out, once.
int TokenCreate(const TokenOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt token import --role <role>: reads a token from o.in.
int TokenImport(const TokenOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt token list: each token's id, role, creation time and last use.
int TokenList(const TokenOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt token revoke <id>
int TokenRevoke(const TokenOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);

// jolt login (SEC-001): reads a token from in, without echoing it on a
// terminal, and writes it to the token file with owner-only permissions.
// A token is never a command-line argument.
struct LoginOptions {
    std::istream* in = nullptr;
    bool in_is_terminal = false;
    std::string file;  // the token file (sec::TokenFilePath)
};
// The exit code: 0, or 1 with an error on err naming the file, never the token.
int Login(const LoginOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);

// One line of in, without echoing it when in is a terminal, without the
// spaces around it: how jolt login reads a token and jolt cluster join a
// join string (SEC-001, DIST-008).
std::string ReadHiddenLine(std::istream* in, bool in_is_terminal);

}  // namespace jolt::cli

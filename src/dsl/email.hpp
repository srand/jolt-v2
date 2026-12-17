// The email block of the email report (ENGINE-015): in the user's
// client.conf, with the mail server, and in the workspace block of
// jolt.workspace, with the recipients and when only (rule 13, DSL-011
// rule 11):
//
//   email {
//     server   = "smtps://mail.example.com"   // client.conf only
//     from     = "ci@example.com"             // client.conf only
//     username = "ci"                         // client.conf only
//     to       = ["team@example.com"]
//     cc       = ["lead@example.com"]
//     bcc      = ["audit@example.com"]
//     when     = "failure"                    // "always" (the default), "failure" or "never"
//   }
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dsl {

// Whether s is a single addr-spec of RFC 5322, name@domain: a dot-atom or
// quoted local part, and a dot-atom domain or a domain literal ([...]).
// No display name, no angle brackets, no list.
bool IsMailAddress(std::string_view s);

// smtps://<host>[:<port>] or smtp://<host>[:<port>] (ENGINE-015 rule 2).
struct MailServer {
    bool implicit_tls = false;  // smtps
    std::string host;           // without the brackets of an IPv6 address
    int port = 0;               // 465 for smtps, 587 for smtp by default
    // The address to dial, host:port, with brackets for IPv6.
    std::string Address() const;
};

// The server of the url, or why it isn't one.
std::variant<MailServer, std::string> ParseMailServer(std::string_view url);

// Whether host is a loopback address: 127.0.0.0/8, ::1 or localhost, where
// plain SMTP is allowed (rule 2).
bool IsLoopbackHost(std::string_view host);

// When a report is sent (ENGINE-015 rule 6): after every build, after a
// failed or interrupted one, or never.
enum class EmailWhen { always, failure, never };
std::string_view EmailWhenName(EmailWhen w);
// always, failure or never; nothing for another value.
std::optional<EmailWhen> ParseEmailWhen(std::string_view s);

// A list setting of the block, with its line.
struct EmailList {
    std::vector<std::string> addresses;
    int line = 0;
};

struct EmailBlock {
    int line = 0;  // the block's
    std::optional<std::string> server;
    int server_line = 0;
    std::optional<std::string> from;
    std::optional<std::string> username;
    std::optional<EmailList> to, cc, bcc;
    std::optional<EmailWhen> when;
    int when_line = 0;
};

// Reads an email block. With client_conf, server and from are required and
// username is allowed (client.conf); without, only to, cc, bcc and when are
// (jolt.workspace). An error names the file, the line and the value or
// setting.
std::variant<EmailBlock, Error> LoadEmailBlock(const std::string& file, const Stmt& block, bool client_conf);

}  // namespace jolt::dsl

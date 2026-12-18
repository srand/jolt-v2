// The credentials of the downloads Jolt performs itself (DOWNLOAD-003):
// the credentials block of client.conf (DSL-026) and worker.conf
// (DIST-002) maps a host, or host:port, to a kind and a secret, whose value
// comes from the machine's secrets (SANDBOX-007):
//
//   credentials {
//     "npm.example.com" {
//       kind   = "bearer"
//       secret = "npm_token"
//     }
//     "git.example.com" {
//       kind     = "ssh"
//       secret   = "deploy_key"
//       host_key = "ssh-ed25519 AAAA..."
//     }
//   }
//
// Every download of DOWNLOAD-003 rule 2 asks Credentials::Resolve for the
// credential of each URL it requests, and sends what it gets; nothing of a
// value reaches a fingerprint, an error, a log or a message to the
// scheduler or the shared cache (rule 6): Redact replaces the values it
// handed out by ****.
#pragma once

#include "dsl/ast.hpp"
#include "dsl/source.hpp"

#include <gopp/sync.hpp>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::download {

enum class CredentialKind { bearer, basic, token, ssh };

// bearer, basic, token or ssh.
std::string KindName(CredentialKind k);

// An entry of a credentials block.
struct Credential {
    std::string host;  // the key: a host name or host:port, in lower case
    CredentialKind kind = CredentialKind::bearer;
    std::string secret;    // the secret's name (SANDBOX-007)
    std::string username;  // basic: required; ssh: the user when the URL names none
    std::string host_key;  // ssh: "<type> <base64>", OpenSSH's known_hosts format without the host
    std::string file;      // where it is declared, for messages
    int line = 0;
};

// The entries of a credentials { ... } block of file. An unknown kind, a
// missing or unknown field, a key that isn't a host name or host:port in
// lower case, a host_key that isn't one OpenSSH public key, and two entries
// for one key are errors naming the file, the line and the entry
// (DOWNLOAD-003 rule 1).
std::variant<std::vector<Credential>, dsl::Error> LoadCredentials(const std::string& file, const dsl::Stmt& block);

// What of a URL an entry matches: its scheme ("https", "http" or "ssh"),
// host in lower case, port ("" when the URL names none), the ssh user it
// names ("" if none) and its path. ssh URLs are ssh://[user@]host[:port]/path
// and scp-like [user@]host:path.
struct Endpoint {
    std::string scheme;
    std::string host;
    std::string port;
    std::string user;
    std::string path;
};
std::optional<Endpoint> EndpointOf(const std::string& url);

// Whether url is an ssh URL that rule.git accepts (DOWNLOAD-003 rule 3).
bool IsSshUrl(const std::string& url);

// The entry of entries for url, null if none: https entries (bearer, basic,
// token) for an https URL and ssh entries for an ssh URL; "host:port" for
// the port the URL names, else "host" for a URL that names no port or the
// scheme's default (443, 22). Never one for an http:// URL.
const Credential* Match(const std::vector<Credential>& entries, const std::string& url);

// The value of the Authorization header an https entry sends with value
// (DOWNLOAD-003 rule 2): "Bearer <value>", "Basic <base64 of
// username:value>", or the value itself for token. A trailing line break of
// the value, as a secret file written by echo ends with, isn't sent.
std::string AuthorizationValue(const Credential& c, const std::string& value);

// The error of a 401 or 403 answer to url (DOWNLOAD-003 rule 5): the host,
// the status and, if sent isn't null, the kind and the secret's name of the
// credential sent; otherwise saying to add an entry for the host to the
// credentials block of client.conf or worker.conf.
std::string RefusedError(const std::string& url, int status, const Credential* sent);

// A secret's value, or an error naming the secret and where it was looked
// for (SANDBOX-007 rule 5, engine::LookUpSecret).
struct SecretLookup {
    std::optional<std::string> value;
    std::string error;
};
using SecretSource = std::function<SecretLookup(const std::string& name)>;

// The credentials of the machine that performs a download: the entries of
// its configuration and its secrets. Safe to use from several fibers.
class Credentials {
public:
    Credentials(std::vector<Credential> entries, SecretSource secrets) : entries_(std::move(entries)), secrets_(std::move(secrets)) {}

    const std::vector<Credential>& Entries() const { return entries_; }

    // The credential of url: none if the machine has no entry for it; the
    // entry and its secret's value; or the entry and an error naming the
    // host, the secret and where it was looked for (DOWNLOAD-003 rule 5).
    struct Resolved {
        const Credential* entry = nullptr;
        std::string value;
        std::optional<std::string> error;
    };
    Resolved Resolve(const std::string& url) const;

    // Every value Resolve handed out, for Redact.
    std::vector<std::string> Values() const;

    // text with every occurrence of a value Resolve handed out replaced by
    // **** (DOWNLOAD-003 rule 6, SANDBOX-007 rule 4), and the forms the
    // value is sent in: base64 of basic's username:value.
    std::string Redact(std::string text) const;

    // The hosts (entry keys) of urls for which there is an entry, sorted
    // and without duplicates: JobDescription.credential_hosts (rule 7).
    std::vector<std::string> HostsOf(const std::vector<std::string>& urls) const;

private:
    std::vector<Credential> entries_;
    SecretSource secrets_;
    mutable gopp::sync::Mutex mu_;
    mutable std::vector<std::string> handed_;  // values, and what they are sent as
};

// ---- ssh (DOWNLOAD-003 rule 3)

// The SHA256 fingerprint of an OpenSSH public key, "<type> <base64>", as
// ssh-keygen -l prints it: "SHA256:<base64 of the blob's SHA-256, unpadded>";
// nothing if it isn't one.
std::optional<std::string> HostKeyFingerprint(const std::string& key);

// Why an OpenSSH private key (the PEM-like "OPENSSH PRIVATE KEY" file)
// can't be used: it has a passphrase, isn't ed25519, ecdsa or rsa of at
// least 3072 bits, or isn't one; nothing if it can be.
std::optional<std::string> PrivateKeyProblem(const std::string& key);

}  // namespace jolt::download

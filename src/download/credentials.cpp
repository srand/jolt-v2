#include "download/credentials.hpp"

#include "dsl/eval.hpp"

#include <gopp/crypto/sha256.hpp>
#include <gopp/encoding/base64.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <format>
#include <map>
#include <mutex>
#include <set>

namespace jolt::download {

namespace {

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool digits(std::string_view s) { return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }); }

// A port: 1 to 65535, without leading zeros.
bool portNumber(std::string_view s) {
    if (!digits(s) || s.size() > 5 || s.front() == '0') return false;
    return std::stoi(std::string(s)) <= 65535;
}

// A host name in lower case (letters, digits and "-" in labels joined by
// "."), an IPv4 address, or an IPv6 address in brackets.
bool hostName(std::string_view h) {
    if (h.empty()) return false;
    if (h.front() == '[') {
        if (h.size() < 3 || h.back() != ']') return false;
        auto in = h.substr(1, h.size() - 2);
        return std::all_of(in.begin(), in.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == ':' || c == '.'; });
    }
    std::size_t k = 0;
    for (;;) {
        std::size_t dot = h.find('.', k);
        std::string_view label = h.substr(k, dot == std::string_view::npos ? std::string_view::npos : dot - k);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        for (char c : label) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
        }
        if (dot == std::string_view::npos) return true;
        k = dot + 1;
    }
}

// A key of the credentials block: a host name or host:port in lower case.
bool hostKey(const std::string& key) {
    if (key.starts_with("[")) {
        auto close = key.find(']');
        if (close == std::string::npos) return false;
        std::string rest = key.substr(close + 1);
        return hostName(std::string_view(key).substr(0, close + 1)) && (rest.empty() || (rest.starts_with(":") && portNumber(std::string_view(rest).substr(1))));
    }
    auto colon = key.find(':');
    if (colon == std::string::npos) return hostName(key);
    return hostName(std::string_view(key).substr(0, colon)) && portNumber(std::string_view(key).substr(colon + 1));
}

// A secret's name: an identifier in lower case (SANDBOX-007).
bool secretName(const std::string& n) {
    if (n.empty() || !(std::islower(static_cast<unsigned char>(n[0])) || n[0] == '_')) return false;
    return std::all_of(n.begin(), n.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_'; });
}

// ---- the SSH wire format (RFC 4251)

struct Reader {
    std::string_view b;
    bool ok = true;
    std::uint32_t u32() {
        if (b.size() < 4) {
            ok = false;
            return 0;
        }
        std::uint32_t v = 0;
        for (int k = 0; k < 4; ++k) v = (v << 8) | static_cast<unsigned char>(b[static_cast<std::size_t>(k)]);
        b.remove_prefix(4);
        return v;
    }
    std::string_view str() {
        std::uint32_t n = u32();
        if (!ok || b.size() < n) {
            ok = false;
            return {};
        }
        auto s = b.substr(0, n);
        b.remove_prefix(n);
        return s;
    }
};

std::optional<std::string> decode64(std::string_view s) {
    std::string clean;
    for (char c : s) {
        if (!std::isspace(static_cast<unsigned char>(c))) clean += c;
    }
    auto [b, err] = gopp::base64::StdEncoding.DecodeString(clean);
    if (err) return std::nullopt;
    return std::string(gopp::asStringView(b));
}

// "<type> <base64>[ <comment>]": the type and the decoded blob, whose own
// type must be the same.
std::optional<std::pair<std::string, std::string>> publicKey(const std::string& key) {
    std::string k = key;
    while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.pop_back();
    auto sp = k.find(' ');
    if (sp == std::string::npos || sp == 0) return std::nullopt;
    std::string type = k.substr(0, sp);
    std::string rest = k.substr(sp + 1);
    while (rest.starts_with(" ")) rest.erase(0, 1);
    rest = rest.substr(0, rest.find(' '));
    auto blob = decode64(rest);
    if (!blob || rest.empty()) return std::nullopt;
    Reader r{*blob};
    if (r.str() != type || !r.ok) return std::nullopt;
    return std::pair{type, *blob};
}

}  // namespace

std::string KindName(CredentialKind k) {
    switch (k) {
    case CredentialKind::bearer: return "bearer";
    case CredentialKind::basic: return "basic";
    case CredentialKind::token: return "token";
    case CredentialKind::ssh: return "ssh";
    }
    return "?";
}

std::variant<std::vector<Credential>, dsl::Error> LoadCredentials(const std::string& file, const dsl::Stmt& block) {
    std::vector<Credential> out;
    const dsl::EvalContext ctx{file, {}, nullptr};
    auto fail = [&](dsl::Pos pos, std::string msg) { return dsl::Error{file, pos, std::move(msg)}; };
    if (block.label) return fail(block.pos, "the credentials block has no name: credentials { \"<host>\" { kind = ... secret = ... } }");
    std::map<std::string, int> seen;  // key: line
    for (const auto& s : block.body->stmts) {
        if (s.kind != dsl::Stmt::Kind::block || !s.keyword.empty() || !s.label || s.label->kind != dsl::Expr::Kind::string) {
            return fail(s.pos, "the credentials block holds one entry per host: \"<host>\" { kind = \"bearer\" secret = \"<secret>\" }");
        }
        auto key = dsl::Evaluate(*s.label, dsl::Scope(), ctx, dsl::ValueType::Of(dsl::ValueType::Kind::string));
        if (auto* e = std::get_if<dsl::EvalError>(&key)) return *e;
        Credential c;
        c.host = std::get<dsl::Value>(key).Plain();
        c.file = file;
        c.line = s.pos.line;
        const std::string entry = std::format("the entry \"{}\"", c.host);
        if (!hostKey(c.host)) {
            return fail(s.pos, std::format("{} isn't a host name or host:port in lower case, as \"npm.example.com\" or \"git.example.com:8443\"", entry));
        }
        if (auto it = seen.find(c.host); it != seen.end()) {
            return fail(s.pos, std::format("{} is given twice; the first is on line {}", entry, it->second));
        }
        seen[c.host] = s.pos.line;
        std::map<std::string, std::pair<std::string, dsl::Pos>> fields;
        for (const auto& f : s.body->stmts) {
            if (f.kind != dsl::Stmt::Kind::assign || f.target.size() != 1 || f.op != "=") {
                return fail(f.pos, std::format("{} holds only kind, secret, username and host_key", entry));
            }
            const std::string& name = f.target[0];
            if (name != "kind" && name != "secret" && name != "username" && name != "host_key") {
                return fail(f.pos, std::format("{}: unknown field \"{}\"; an entry holds kind, secret, username and host_key", entry, name));
            }
            if (fields.contains(name)) return fail(f.pos, std::format("{}: {} is set twice", entry, name));
            auto v = dsl::Evaluate(*f.value, dsl::Scope(), ctx, dsl::ValueType::Of(dsl::ValueType::Kind::string));
            if (auto* e = std::get_if<dsl::EvalError>(&v)) return *e;
            const dsl::Value& val = std::get<dsl::Value>(v);
            if (!val.IsPlainString()) return fail(f.value->pos, std::format("{}: {} can't contain placeholders", entry, name));
            fields[name] = {val.Plain(), f.value->pos};
        }
        auto kindIt = fields.find("kind");
        if (kindIt == fields.end()) return fail(s.pos, std::format("{} has no kind: bearer, basic, token or ssh", entry));
        const std::string& kind = kindIt->second.first;
        if (kind == "bearer") c.kind = CredentialKind::bearer;
        else if (kind == "basic") c.kind = CredentialKind::basic;
        else if (kind == "token") c.kind = CredentialKind::token;
        else if (kind == "ssh") c.kind = CredentialKind::ssh;
        else return fail(kindIt->second.second, std::format("{}: kind \"{}\" isn't bearer, basic, token or ssh", entry, kind));
        auto secretIt = fields.find("secret");
        if (secretIt == fields.end()) return fail(s.pos, std::format("{} has no secret, the name of the secret that holds its value", entry));
        c.secret = secretIt->second.first;
        if (!secretName(c.secret)) {
            return fail(secretIt->second.second, std::format("{}: secret \"{}\" isn't a secret's name, an identifier in lower case", entry, c.secret));
        }
        if (auto it = fields.find("username"); it != fields.end()) {
            if (c.kind != CredentialKind::basic && c.kind != CredentialKind::ssh) {
                return fail(it->second.second, std::format("{}: unknown field \"username\" for kind {}; only basic and ssh take a username", entry, kind));
            }
            c.username = it->second.first;
            if (c.username.empty() || c.username.find_first_of(":@ \t\r\n") != std::string::npos) {
                return fail(it->second.second, std::format("{}: username \"{}\" can't be empty or hold \":\", \"@\" or a space", entry, c.username));
            }
        } else if (c.kind == CredentialKind::basic) {
            return fail(s.pos, std::format("{} has no username, which kind basic requires", entry));
        }
        if (auto it = fields.find("host_key"); it != fields.end()) {
            if (c.kind != CredentialKind::ssh) {
                return fail(it->second.second, std::format("{}: unknown field \"host_key\" for kind {}; only ssh takes a host_key", entry, kind));
            }
            c.host_key = it->second.first;
            if (!publicKey(c.host_key) || c.host_key.find('\n') != std::string::npos) {
                return fail(it->second.second, std::format("{}: host_key isn't one OpenSSH public key without the host name, as \"ssh-ed25519 AAAA...\"", entry));
            }
        } else if (c.kind == CredentialKind::ssh) {
            return fail(s.pos, std::format("{} has no host_key, the host's public key, which kind ssh requires", entry));
        }
        out.push_back(std::move(c));
    }
    return out;
}

std::optional<Endpoint> EndpointOf(const std::string& url) {
    Endpoint e;
    std::string authority;
    auto scheme = url.find("://");
    if (scheme != std::string::npos) {
        e.scheme = lower(url.substr(0, scheme));
        if (e.scheme != "https" && e.scheme != "http" && e.scheme != "ssh") return std::nullopt;
        std::size_t start = scheme + 3;
        std::size_t end = url.find_first_of("/?#", start);
        authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
        e.path = end == std::string::npos ? std::string() : url.substr(end);
    } else {
        // scp-like [user@]host:path: a ":" before any "/".
        auto colon = url.find(':');
        auto slash = url.find('/');
        if (colon == std::string::npos || colon == 0 || (slash != std::string::npos && slash < colon)) return std::nullopt;
        e.scheme = "ssh";
        authority = url.substr(0, colon);
        e.path = url.substr(colon + 1);
        if (authority.starts_with("[")) return std::nullopt;
        if (auto at = authority.rfind('@'); at != std::string::npos) {
            e.user = authority.substr(0, at);
            authority = authority.substr(at + 1);
        }
        e.host = lower(authority);
        // A single letter is a drive, as git takes C:/path.
        if (e.host.size() < 2 || e.host.find(':') != std::string::npos) return std::nullopt;
        return e;
    }
    if (auto at = authority.rfind('@'); at != std::string::npos) {
        e.user = authority.substr(0, at);
        authority = authority.substr(at + 1);
    }
    if (authority.starts_with("[")) {
        auto close = authority.find(']');
        if (close == std::string::npos) return std::nullopt;
        e.host = lower(authority.substr(0, close + 1));
        std::string rest = authority.substr(close + 1);
        if (rest.starts_with(":")) e.port = rest.substr(1);
        else if (!rest.empty()) return std::nullopt;
    } else {
        auto colon = authority.rfind(':');
        e.host = lower(authority.substr(0, colon));
        if (colon != std::string::npos) e.port = authority.substr(colon + 1);
    }
    if (e.host.empty() || (!e.port.empty() && !digits(e.port))) return std::nullopt;
    return e;
}

bool IsSshUrl(const std::string& url) {
    auto e = EndpointOf(url);
    return e && e->scheme == "ssh" && !e->path.empty();
}

const Credential* Match(const std::vector<Credential>& entries, const std::string& url) {
    auto e = EndpointOf(url);
    if (!e || e->scheme == "http") return nullptr;
    const bool ssh = e->scheme == "ssh";
    const std::string def = ssh ? "22" : "443";
    std::vector<std::string> keys;
    if (e->port.empty() || e->port == def) {
        keys = {e->host, e->host + ":" + def};
    } else {
        keys = {e->host + ":" + e->port};
    }
    for (const auto& k : keys) {
        for (const auto& c : entries) {
            if (c.host == k && (c.kind == CredentialKind::ssh) == ssh) return &c;
        }
    }
    return nullptr;
}

namespace {

std::string trimmedValue(std::string v) {
    while (!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
    return v;
}

}  // namespace

std::string AuthorizationValue(const Credential& c, const std::string& value) {
    const std::string v = trimmedValue(value);
    switch (c.kind) {
    case CredentialKind::basic: {
        const std::string up = c.username + ":" + v;
        return "Basic " + gopp::base64::StdEncoding.EncodeToString(gopp::as_bytes(std::string_view(up))).str();
    }
    case CredentialKind::token: return v;
    default: return "Bearer " + v;
    }
}

std::string RefusedError(const std::string& url, int status, const Credential* sent) {
    auto e = EndpointOf(url);
    std::string host = e ? e->host + (e->port.empty() ? "" : ":" + e->port) : url;
    if (sent) {
        return std::format("the host {} refused the request with status {}: the {} credential of the secret {} was sent; check the secret's value",
                           host, status, KindName(sent->kind), sent->secret);
    }
    return std::format("the host {} refused the request with status {} and no credential was sent: add an entry for the host to the credentials "
                       "block of client.conf or worker.conf, as \"{}\" {{ kind = \"bearer\" secret = \"<secret>\" }}",
                       host, status, host);
}

Credentials::Resolved Credentials::Resolve(const std::string& url) const {
    Resolved r;
    r.entry = Match(entries_, url);
    if (!r.entry) return r;
    SecretLookup s = secrets_ ? secrets_(r.entry->secret) : SecretLookup{std::nullopt, std::format("no secrets are available for the secret {}", r.entry->secret)};
    if (!s.value) {
        r.error = std::format("the credential of {} ({}, line {}) needs the secret {}: {}", r.entry->host, r.entry->file, r.entry->line, r.entry->secret,
                              s.error);
        return r;
    }
    r.value = *s.value;
    std::lock_guard lock(mu_);
    for (const std::string& v : {r.value, trimmedValue(r.value)}) {
        if (!v.empty() && std::find(handed_.begin(), handed_.end(), v) == handed_.end()) handed_.push_back(v);
    }
    // basic sends the value inside base64 of username:value.
    if (r.entry->kind == CredentialKind::basic) {
        std::string b64 = AuthorizationValue(*r.entry, r.value).substr(6);
        if (std::find(handed_.begin(), handed_.end(), b64) == handed_.end()) handed_.push_back(b64);
    }
    return r;
}

std::vector<std::string> Credentials::Values() const {
    std::lock_guard lock(mu_);
    return handed_;
}

std::string Credentials::Redact(std::string text) const {
    std::vector<std::string> values = Values();
    std::sort(values.begin(), values.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& v : values) {
        if (v.empty()) continue;
        for (std::size_t at = 0; (at = text.find(v, at)) != std::string::npos;) {
            text.replace(at, v.size(), "****");
            at += 4;
        }
    }
    return text;
}

std::vector<std::string> Credentials::HostsOf(const std::vector<std::string>& urls) const {
    std::set<std::string> out;
    for (const auto& u : urls) {
        if (const Credential* c = Match(entries_, u)) out.insert(c->host);
    }
    return {out.begin(), out.end()};
}

std::optional<std::string> HostKeyFingerprint(const std::string& key) {
    auto k = publicKey(key);
    if (!k) return std::nullopt;
    auto sum = gopp::sha256::Sum256(k->second);
    auto raw = gopp::base64::StdEncoding.WithPadding(gopp::base64::NoPadding);
    return "SHA256:" + raw.EncodeToString(std::span<const gopp::byte>(sum.data(), sum.size())).str();
}

std::optional<std::string> PrivateKeyProblem(const std::string& key) {
    const std::string begin = "-----BEGIN OPENSSH PRIVATE KEY-----", end = "-----END OPENSSH PRIVATE KEY-----";
    auto b = key.find(begin);
    auto e = key.find(end);
    if (b == std::string::npos || e == std::string::npos || e < b) {
        return std::string("it isn't an OpenSSH private key (-----BEGIN OPENSSH PRIVATE KEY-----)");
    }
    auto blob = decode64(std::string_view(key).substr(b + begin.size(), e - b - begin.size()));
    const std::string magic("openssh-key-v1\0", 15);
    if (!blob || !blob->starts_with(magic)) return std::string("it isn't an OpenSSH private key: its contents can't be read");
    Reader r{std::string_view(*blob).substr(magic.size())};
    std::string cipher(r.str());
    (void)r.str();  // kdfname
    (void)r.str();  // kdfoptions
    std::uint32_t n = r.u32();
    std::string_view pub = r.str();
    if (!r.ok || n != 1) return std::string("it isn't an OpenSSH private key with one key");
    if (cipher != "none") return std::string("it has a passphrase; an ssh credential's key has none");
    Reader p{pub};
    std::string type(p.str());
    if (type == "ssh-ed25519" || type.starts_with("ecdsa-sha2-")) return std::nullopt;
    if (type == "ssh-rsa") {
        (void)p.str();  // e
        std::string_view mod = p.str();
        while (!mod.empty() && mod.front() == '\0') mod.remove_prefix(1);
        std::size_t bits = mod.size() * 8;
        if (!mod.empty()) {
            for (unsigned char top = static_cast<unsigned char>(mod.front()); !(top & 0x80); top = static_cast<unsigned char>(top << 1)) --bits;
        }
        if (!p.ok) return std::string("it isn't an OpenSSH private key: its rsa key can't be read");
        if (bits < 3072) return std::format("it is an rsa key of {} bits; rsa keys need at least 3072", bits);
        return std::nullopt;
    }
    return std::format("it is a {} key; ed25519, ecdsa or rsa keys of at least 3072 bits are accepted", type.empty() ? "unknown" : type);
}

}  // namespace jolt::download

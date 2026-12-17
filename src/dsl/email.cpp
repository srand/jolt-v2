#include "dsl/email.hpp"

#include "dsl/eval.hpp"

#include <charconv>
#include <format>

namespace jolt::dsl {

namespace {

// RFC 5322's atext.
bool isAtext(char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    if (static_cast<unsigned char>(c) >= 0x80) return true;  // RFC 6532's UTF-8
    return std::string_view("!#$%&'*+-/=?^_`{|}~").find(c) != std::string_view::npos;
}

// dot-atom-text: atext runs joined by single dots.
bool isDotAtom(std::string_view s) {
    if (s.empty() || s.front() == '.' || s.back() == '.') return false;
    for (std::size_t i = 0; i < s.size(); i++) {
        if (s[i] == '.') {
            if (s[i + 1] == '.') return false;
        } else if (!isAtext(s[i])) {
            return false;
        }
    }
    return true;
}

// quoted-string without folding white space: printable ASCII but '"' and
// '\', or a quoted pair.
bool isQuoted(std::string_view s) {
    if (s.size() < 2 || s.front() != '"' || s.back() != '"') return false;
    for (std::size_t i = 1; i + 1 < s.size(); i++) {
        char c = s[i];
        if (c == '\\') {
            if (++i + 1 >= s.size()) return false;
            continue;
        }
        if (c == '"' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f) return false;
    }
    return true;
}

bool isDomainLiteral(std::string_view s) {
    if (s.size() < 3 || s.front() != '[' || s.back() != ']') return false;
    for (char c : s.substr(1, s.size() - 2)) {
        if (c == '[' || c == ']' || c == '\\' || static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) return false;
    }
    return true;
}

struct Fail {
    Error err;
};

class Loader {
public:
    Loader(const std::string& file, bool client) : file_(file), client_(client), ctx_{file, {}, nullptr} {}

    EmailBlock Load(const Stmt& block) {
        EmailBlock b;
        b.line = block.pos.line;
        if (block.label) fail(block.label->pos, "the email block has no name: write email { ... }");
        for (const auto& s : block.body->stmts) {
            if (s.kind != Stmt::Kind::assign || s.target.size() != 1 || s.op != "=") fail(s.pos, unknown(s));
            const std::string& key = s.target[0];
            if (client_ && key == "server") {
                b.server = text(*s.value, "server");
                if (auto r = ParseMailServer(*b.server); std::holds_alternative<std::string>(r)) {
                    fail(s.value->pos, std::format("the email server \"{}\" {}", *b.server, std::get<std::string>(r)));
                }
                b.server_line = s.pos.line;
            } else if (client_ && key == "from") {
                b.from = address(*s.value, "from");
            } else if (client_ && key == "username") {
                b.username = text(*s.value, "username");
                if (b.username->empty()) fail(s.value->pos, "the email username is empty");
            } else if (key == "to" || key == "cc" || key == "bcc") {
                EmailList l;
                l.line = s.pos.line;
                Value v = eval(*s.value, ValueType::ListOf(ValueType::Of(ValueType::Kind::string)), key);
                for (std::size_t i = 0; i < v.items.size(); i++) {
                    const Value& item = v.items[i];
                    const Expr& e = s.value->kind == Expr::Kind::list && i < s.value->args.size() ? *s.value->args[i] : *s.value;
                    if (!item.IsPlainString()) fail(e.pos, std::format("the email {} addresses can't contain placeholders", key));
                    if (!IsMailAddress(item.Plain())) fail(e.pos, notAddress(key, item.Plain()));
                    l.addresses.push_back(item.Plain());
                }
                (key == "to" ? b.to : key == "cc" ? b.cc : b.bcc) = std::move(l);
            } else if (key == "when") {
                std::string w = text(*s.value, "when");
                b.when = ParseEmailWhen(w);
                if (!b.when) fail(s.value->pos, std::format("when \"{}\" isn't when a report is sent: it is \"always\", \"failure\" or \"never\"", w));
                b.when_line = s.pos.line;
            } else {
                fail(s.pos, unknown(s));
            }
        }
        if (client_ && !b.server) fail(block.pos, "the email block has no server: server = \"smtps://<host>\" is required");
        if (client_ && !b.from) fail(block.pos, "the email block has no from: from = \"<address>\" is required");
        return b;
    }

private:
    const std::string& file_;
    bool client_;
    EvalContext ctx_;

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{file_, pos, std::move(msg)}}; }

    // The setting's name, never its value.
    std::string unknown(const Stmt& s) const {
        std::string name;
        if (s.kind == Stmt::Kind::assign) {
            for (const auto& p : s.target) name += (name.empty() ? "" : ".") + p;
        } else if (s.kind == Stmt::Kind::block) {
            name = s.keyword + " { ... }";
        } else {
            name = "this statement";
        }
        if (client_) return std::format("\"{}\" isn't a setting of the email block, which holds server, from, to, cc, bcc, username and when", name);
        return std::format("\"{}\" isn't a setting of jolt.workspace's email block, which holds to, cc, bcc and when; server, from and "
                           "username are client.conf's",
                           name);
    }

    static std::string notAddress(const std::string& key, const std::string& v) {
        return std::format("the email {} address \"{}\" isn't an address: write one address, as name@example.com", key, v);
    }

    Value eval(const Expr& e, const ValueType& t, const std::string& what) const {
        auto r = Evaluate(e, Scope(), ctx_, t);
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        (void)what;
        return std::get<Value>(r);
    }

    std::string text(const Expr& e, const std::string& what) const {
        Value v = eval(e, ValueType::Of(ValueType::Kind::string), what);
        if (!v.IsPlainString()) fail(e.pos, std::format("the email {} can't contain placeholders", what));
        return v.Plain();
    }

    std::string address(const Expr& e, const std::string& what) const {
        std::string a = text(e, what);
        if (!IsMailAddress(a)) fail(e.pos, notAddress(what, a));
        return a;
    }
};

}  // namespace

std::string_view EmailWhenName(EmailWhen w) {
    switch (w) {
    case EmailWhen::always: return "always";
    case EmailWhen::failure: return "failure";
    case EmailWhen::never: return "never";
    }
    return "always";
}

std::optional<EmailWhen> ParseEmailWhen(std::string_view s) {
    for (EmailWhen w : {EmailWhen::always, EmailWhen::failure, EmailWhen::never}) {
        if (EmailWhenName(w) == s) return w;
    }
    return std::nullopt;
}

bool IsMailAddress(std::string_view s) {
    auto at = s.rfind('@');
    if (at == std::string_view::npos || at == 0 || at + 1 == s.size()) return false;
    std::string_view local = s.substr(0, at), domain = s.substr(at + 1);
    if (!isDotAtom(local) && !isQuoted(local)) return false;
    return isDotAtom(domain) || isDomainLiteral(domain);
}

std::string MailServer::Address() const {
    if (host.find(':') != std::string::npos) return std::format("[{}]:{}", host, port);
    return std::format("{}:{}", host, port);
}

std::variant<MailServer, std::string> ParseMailServer(std::string_view url) {
    MailServer m;
    std::string_view rest;
    if (url.starts_with("smtps://")) {
        m.implicit_tls = true;
        m.port = 465;
        rest = url.substr(8);
    } else if (url.starts_with("smtp://")) {
        m.port = 587;
        rest = url.substr(7);
    } else {
        return std::string("isn't smtps://<host>[:<port>] or smtp://<host>[:<port>]");
    }
    if (rest.ends_with('/')) rest.remove_suffix(1);
    if (rest.find_first_of("/?#@ ") != std::string_view::npos) return std::string("has more than a host and a port");
    std::string_view port;
    if (rest.starts_with('[')) {
        auto end = rest.find(']');
        if (end == std::string_view::npos) return std::string("has an IPv6 address without its ]");
        m.host = std::string(rest.substr(1, end - 1));
        rest = rest.substr(end + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return std::string("has more than a host and a port");
            port = rest.substr(1);
            if (port.empty()) return std::string("has an empty port");
        }
    } else {
        auto colon = rest.find(':');
        m.host = std::string(rest.substr(0, colon));
        if (colon != std::string_view::npos) {
            port = rest.substr(colon + 1);
            if (port.empty()) return std::string("has an empty port");
        }
    }
    if (m.host.empty()) return std::string("has no host");
    if (!port.empty()) {
        int p = 0;
        auto [ptr, ec] = std::from_chars(port.data(), port.data() + port.size(), p);
        if (ec != std::errc() || ptr != port.data() + port.size() || p < 1 || p > 65535) return std::string("has a port that isn't 1 to 65535");
        m.port = p;
    }
    return m;
}

bool IsLoopbackHost(std::string_view host) {
    if (host == "localhost" || host == "::1") return true;
    // 127.0.0.0/8: four decimal octets, the first 127.
    if (!host.starts_with("127.")) return false;
    int parts = 0;
    std::size_t i = 0;
    while (i <= host.size()) {
        auto dot = host.find('.', i);
        std::string_view part = host.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i);
        int v = 0;
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), v);
        if (part.empty() || ec != std::errc() || ptr != part.data() + part.size() || v > 255) return false;
        parts++;
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return parts == 4;
}

std::variant<EmailBlock, Error> LoadEmailBlock(const std::string& file, const Stmt& block, bool client_conf) {
    try {
        return Loader(file, client_conf).Load(block);
    } catch (const Fail& f) {
        return f.err;
    }
}

}  // namespace jolt::dsl

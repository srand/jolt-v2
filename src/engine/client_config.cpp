#include "engine/client_config.hpp"
#include "files/paths.hpp"

#include "dsl/eval.hpp"
#include "download/credentials.hpp"
#include "dsl/parser.hpp"
#include "sec/client.hpp"

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <cstring>
#include <format>

namespace jolt::engine {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

std::string DefaultClientConfig() { return filepath::Join(filepath::Dir(sec::TokenFilePath()), "client.conf").str(); }

namespace {

// The C library's text for the error's errno, as strerror writes it.
std::string errnoText(const gopp::error& err) {
    if (const auto* e = gopp::errors::As<gopp::syscall::Errno>(err)) return std::strerror(e->Code);
    return err ? std::string(err.Error().view()) : std::string();
}

constexpr std::string_view Settings =
    "ca = \"<path>\", cache { url = \"https://...\" }, scheduler { url = \"https://...\" }, mode = \"<build mode>\", running_interval = <duration>, email { ... }, maven { repository = \"https://...\" }, nuget { source = \"https://...\" } and credentials { ... }";

struct Fail {
    dsl::Error err;
};

// What a statement is, for an error naming it: never its value, which may
// be a token pasted where it doesn't belong (SEC-001).
std::string statementName(const dsl::Stmt& s) {
    auto dotted = [](const std::vector<std::string>& parts) {
        std::string n;
        for (const auto& p : parts) n += (n.empty() ? "" : ".") + p;
        return n;
    };
    switch (s.kind) {
    case dsl::Stmt::Kind::assign: return dotted(s.target) + " " + s.op;
    case dsl::Stmt::Kind::block: return s.keyword + (s.label ? " ... {" : " {");
    case dsl::Stmt::Kind::param: return "param";
    case dsl::Stmt::Kind::use: return "use";
    case dsl::Stmt::Kind::tool: return "tool";
    case dsl::Stmt::Kind::provides: return "provide";
    case dsl::Stmt::Kind::for_each: return "for each";
    case dsl::Stmt::Kind::switch_: return "switch";
    case dsl::Stmt::Kind::host: return "host";
    case dsl::Stmt::Kind::inherit: return "inherit";
    case dsl::Stmt::Kind::let_: return "let";
    }
    return "?";
}

class Loader {
public:
    Loader(const dsl::File& f, std::string dir) : f_(f), dir_(std::move(dir)), ctx_{f.path, {}, nullptr} {}

    ClientConfig Load() {
        ClientConfig c;
        int credentialsLine = 0;
        for (const auto& s : f_.stmts) {
            if (s.kind == dsl::Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "ca" && s.op == "=") {
                c.ca = ca(s);
            } else if (s.kind == dsl::Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "mode" && s.op == "=") {
                // The default build mode (DIST-007).
                std::string m = text(*s.value, "mode");
                c.mode = ParseBuildMode(m);
                if (!c.mode) {
                    fail(s.value->pos, std::format("mode \"{}\" isn't a build mode: the modes are local, local-only, remote and remote-only", m));
                }
                c.mode_line = s.pos.line;
            } else if (s.kind == dsl::Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "running_interval" && s.op == "=") {
                c.running_interval = duration(*s.value);
            } else if (s.kind == dsl::Stmt::Kind::block && !s.label && (s.keyword == "cache" || s.keyword == "scheduler")) {
                (s.keyword == "cache" ? c.cache_url : c.scheduler_url) = url(s);
            } else if (s.kind == dsl::Stmt::Kind::block && !s.label && s.keyword == "nuget") {
                // The source of every dotnet toolchain's packages
                // (DOTNET-001 rule 9): https only (SEC-INV-001).
                const auto& stmts = s.body->stmts;
                if (stmts.size() != 1 || stmts[0].kind != dsl::Stmt::Kind::assign || stmts[0].target.size() != 1 || stmts[0].target[0] != "source" ||
                    stmts[0].op != "=") {
                    fail(s.pos, "nuget holds only source = \"https://...\"");
                }
                std::string u = text(*stmts[0].value, "source");
                if (!u.starts_with("https://")) fail(stmts[0].value->pos, std::format("the nuget source \"{}\" must use https", u));
                c.nuget_source = u;
                c.nuget_source_line = stmts[0].value->pos.line;
            } else if (s.kind == dsl::Stmt::Kind::block && s.keyword == "email") {
                // The email report (ENGINE-015 rules 1 and 2).
                if (c.email) fail(s.pos, std::format("client.conf has more than one email block; the first is on line {}", c.email->line));
                auto e = dsl::LoadEmailBlock(f_.path, s, true);
                if (auto* err = std::get_if<dsl::Error>(&e)) throw Fail{*err};
                c.email = std::get<dsl::EmailBlock>(e);
            } else if (s.kind == dsl::Stmt::Kind::block && s.keyword == "credentials") {
                // The credentials of the downloads Jolt performs (DOWNLOAD-003 rule 1).
                if (credentialsLine) fail(s.pos, std::format("client.conf has more than one credentials block; the first is on line {}", credentialsLine));
                credentialsLine = s.pos.line;
                auto cr = download::LoadCredentials(f_.path, s);
                if (auto* err = std::get_if<dsl::Error>(&cr)) throw Fail{*err};
                c.credentials = std::get<std::vector<download::Credential>>(std::move(cr));
            } else if (s.kind == dsl::Stmt::Kind::block && !s.label && s.keyword == "maven") {
                // The Maven repository of every java toolchain (JAVA-001
                // rule 8): https only (SEC-INV-001).
                if (c.maven_repository) fail(s.pos, std::format("client.conf has more than one maven block; the first is on line {}", c.maven_repository_line));
                const auto& stmts = s.body->stmts;
                if (stmts.size() != 1 || stmts[0].kind != dsl::Stmt::Kind::assign || stmts[0].target.size() != 1 || stmts[0].target[0] != "repository" ||
                    stmts[0].op != "=") {
                    fail(s.pos, "maven holds only repository = \"https://...\"");
                }
                std::string u = text(*stmts[0].value, "repository");
                if (!u.starts_with("https://") || u.size() == std::string_view("https://").size()) {
                    fail(stmts[0].value->pos, std::format("the maven repository \"{}\" must be an https:// URL", u));
                }
                c.maven_repository = u;
                c.maven_repository_line = stmts[0].pos.line;
            } else {
                fail(s.pos, std::format("\"{}\" isn't a setting of client.conf, which holds only {}", statementName(s), Settings));
            }
        }
        return c;
    }

private:
    const dsl::File& f_;
    std::string dir_;
    dsl::EvalContext ctx_;

    [[noreturn]] void fail(dsl::Pos pos, std::string msg) const { throw Fail{dsl::Error{f_.path, pos, std::move(msg)}}; }

    std::string text(const dsl::Expr& e, const std::string& what) const {
        auto r = dsl::Evaluate(e, dsl::Scope(), ctx_, dsl::ValueType::Of(dsl::ValueType::Kind::string));
        if (auto* err = std::get_if<dsl::EvalError>(&r)) throw Fail{*err};
        const dsl::Value& v = std::get<dsl::Value>(r);
        if (!v.IsPlainString()) fail(e.pos, std::format("the {} can't contain placeholders", what));
        return v.Plain();
    }

    // running_interval: a duration literal such as 60 s or 2 min (DSL-014).
    std::chrono::seconds duration(const dsl::Expr& e) const {
        auto r = dsl::Evaluate(e, dsl::Scope(), ctx_, dsl::ValueType::Of(dsl::ValueType::Kind::duration));
        const dsl::Value* v = std::get_if<dsl::Value>(&r);
        if (!v || v->kind != dsl::Value::Kind::duration) {
            std::string written = e.text + (e.unit.empty() ? "" : " " + e.unit);
            fail(e.pos, std::format("running_interval {} isn't a duration: write it as 60 s or 2 min, or 0 s to turn the lines off", written));
        }
        return std::chrono::seconds(v->i);
    }

    // A relative ca is relative to client.conf's directory (DSL-026); the
    // file must exist and hold a PEM certificate (SEC-001).
    std::string ca(const dsl::Stmt& s) const {
        std::string written = text(*s.value, "ca");
        if (written.empty()) fail(s.value->pos, "ca is empty; it names a PEM file, relative to client.conf's directory");
        // The path as written below the directory, uncleaned, for the errors.
        std::string p = written;
        if (!filepath::IsAbs(p)) p = dir_.ends_with('/') ? dir_ + p : dir_ + "/" + p;
        auto [fi, serr] = os::Stat(p);
        if (serr || !fi->Mode().IsRegular()) {
            fail(s.value->pos, std::format("the ca \"{}\" doesn't exist: no file {}", written, p));
        }
        auto [data, rerr] = os::ReadFile(p);
        if (rerr) fail(s.value->pos, std::format("the ca \"{}\" can't be read: {}", written, p));
        std::string pem(gopp::asStringView(data));
        bool certificate = !pem.empty() && std::holds_alternative<gopp::tls::Config>(sec::ClientTLS(pem));
        if (!certificate) fail(s.value->pos, std::format("the ca \"{}\" holds no PEM certificate: {}", written, p));
        return filepath::Clean(p).str();
    }

    // cache { url = "https://..." } or scheduler { url = "https://..." }:
    // https only (SEC-INV-001).
    std::string url(const dsl::Stmt& block) const {
        const auto& stmts = block.body->stmts;
        if (stmts.size() != 1 || stmts[0].kind != dsl::Stmt::Kind::assign || stmts[0].target.size() != 1 || stmts[0].target[0] != "url" ||
            stmts[0].op != "=") {
            fail(block.pos, std::format("{} holds only url = \"https://...\"", block.keyword));
        }
        std::string u = text(*stmts[0].value, "url");
        if (!u.starts_with("https://")) fail(stmts[0].value->pos, std::format("the {} url \"{}\" must use https", block.keyword, u));
        return u;
    }
};

}  // namespace

std::variant<ClientConfig, std::string> LoadClientConfig(const std::string& file) {
    if (auto [fi, serr] = os::Stat(file); serr) return ClientConfig{};
    auto [data, rerr] = os::ReadFile(file);
    if (rerr) return std::format("can't read {}: {}", file, errnoText(rerr));
    dsl::SourceFile src{file, std::string(gopp::asStringView(data)), dsl::FileKind::workspace};
    auto parsed = dsl::Parse(src);
    if (parsed.error) return parsed.error->String();
    auto [abs, aerr] = filepath::Abs(file);
    if (aerr) return std::format("can't read {}: {}", file, errnoText(aerr));
    try {
        return Loader(*parsed.file, filepath::Dir(abs).str()).Load();
    } catch (const Fail& f) {
        return f.err.String();
    }
}

}  // namespace jolt::engine

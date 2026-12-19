#include "cli/token.hpp"

#include "cache/server_config.hpp"
#include "cli/console.hpp"
#include "dist/server_config.hpp"
#include "dsl/parser.hpp"
#include "sec/client.hpp"
#include "sec/token.hpp"

#include <gopp/errors.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/syscall.hpp>

#include <chrono>
#include <cstring>
#include <format>

namespace jolt::cli {

using namespace gopp;

namespace {

// The C library's text of the error's errno, as strerror(3) words it; the
// error's own text if it has none.
std::string errnoText(const gopp::error& e) {
    if (auto* en = errors::As<syscall::Errno>(e)) return std::strerror(en->Code);
    return e.Error().str();
}

std::string utc(sec::Time t) {
    return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::floor<std::chrono::seconds>(t));
}

std::optional<sec::Role> roleOf(const TokenOptions& o, io::Writer& err) {
    auto r = sec::ParseRole(o.role);
    if (!r) {
        if (o.role.empty()) fmt::Println(err, "--role is required: developer, ci or worker");
        else fmt::Println(err, "unknown role \"{}\": the roles are developer, ci and worker", o.role);
    } else if (*r == sec::Role::inspect) {
        // Created only by enrollment (SEC-001 rule 5, DIST-008).
        fmt::Println(err, "--role inspect: an inspect token comes only from the inspect join string of jolt cluster init, with jolt "
                          "cluster join; jolt token creates and imports developer, ci and worker tokens");
        return std::nullopt;
    }
    return r;
}

std::optional<sec::TokenStore> storeOf(const TokenOptions& o, io::Writer& err) {
    auto loc = FindTokenStore(o.config);
    if (auto* e = std::get_if<std::string>(&loc)) {
        fmt::Println(err, "{}", *e);
        return std::nullopt;
    }
    return sec::TokenStore(std::get<TokenStoreLocation>(loc).store);
}


}  // namespace

std::variant<TokenStoreLocation, std::string> FindTokenStore(const std::optional<std::string>& config) {
    std::string file;
    if (config) {
        file = *config;
    } else {
        auto [fi, serr] = os::Stat(DefaultSchedulerConfig);
        file = !serr ? std::string(DefaultSchedulerConfig) : std::string(cache::DefaultCacheConfig);
    }
    auto [data, rerr] = os::ReadFile(file);
    if (rerr) return std::format("can't read the configuration file {}: {}", file, errnoText(rerr));
    auto parsed = dsl::Parse(dsl::SourceFile{file, std::string(asStringView(data)), dsl::FileKind::workspace});
    if (parsed.error) return parsed.error->String();
    for (const auto& s : parsed.file->stmts) {
        if (s.kind != dsl::Stmt::Kind::block) continue;
        if (s.keyword == "cache") {
            auto c = cache::LoadServerConfig(file);
            if (auto* e = std::get_if<std::string>(&c)) return *e;
            return TokenStoreLocation{file, std::get<cache::ServerConfig>(c).TokenStore()};
        }
        if (s.keyword == "scheduler") {
            auto c = dist::LoadSchedulerConfig(file);
            if (auto* e = std::get_if<std::string>(&c)) return *e;
            return TokenStoreLocation{file, std::get<dist::SchedulerFileConfig>(c).token_store};
        }
    }
    return std::format("{} names no token store: it isn't a configuration of the shared cache or the scheduler", file);
}

int TokenCreate(const TokenOptions& o, io::Writer& out, io::Writer& err) {
    auto role = roleOf(o, err);
    if (!role) return 1;
    auto store = storeOf(o, err);
    if (!store) return 1;
    auto r = store->Create(*role);
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "{}", e->message);
        return 1;
    }
    const auto& c = std::get<sec::TokenStore::Created>(r);
    fmt::Println(out, "{}", c.token);
    fmt::Println(err, "created token {} with role {} in {}; the token isn't shown again", c.info.id, sec::RoleName(c.info.role),
                 store->File());
    return 0;
}

int TokenImport(const TokenOptions& o, io::Writer& out, io::Writer& err) {
    auto role = roleOf(o, err);
    if (!role) return 1;
    auto store = storeOf(o, err);
    if (!store) return 1;
    std::string token;
    if (o.file) {
        auto [data, rerr] = os::ReadFile(*o.file);
        if (rerr) {
            fmt::Println(err, "can't read the token file {}: {}", *o.file, errnoText(rerr));
            return 1;
        }
        token = std::string(asStringView(data));
        if (token.ends_with("\n")) token.pop_back();
        if (token.ends_with("\r")) token.pop_back();
        if (token.empty()) {
            fmt::Println(err, "no token in {}", *o.file);
            return 1;
        }
    } else {
        {
            NoEcho quiet(os::Stdin, o.in_is_terminal);
            if (o.in) std::getline(*o.in, token);
        }
        while (!token.empty() && (token.back() == '\r' || token.back() == ' ' || token.back() == '\t')) token.pop_back();
        if (token.empty()) {
            fmt::Println(err, "no token on standard input");
            return 1;
        }
    }
    if (o.if_absent) {
        auto r = store->ImportIfAbsent(*role, token);
        if (auto* e = std::get_if<sec::StoreError>(&r)) {
            fmt::Println(err, "{}", e->message);
            return 1;
        }
        const auto& i = std::get<sec::TokenStore::Imported>(r);
        if (i.revoked) {
            fmt::Println(err, "warning: {} holds that token as {}, which is revoked: it stays revoked", store->File(), i.info.id);
        } else if (!i.added) {
            fmt::Println(out, "{} already holds the token as {} with role {}", store->File(), i.info.id, sec::RoleName(i.info.role));
        } else {
            fmt::Println(out, "imported token {} with role {} into {}", i.info.id, sec::RoleName(i.info.role), store->File());
        }
        return 0;
    }
    auto r = store->Import(*role, token);
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "{}", e->message);
        return 1;
    }
    const auto& info = std::get<sec::TokenInfo>(r);
    fmt::Println(out, "imported token {} with role {} into {}", info.id, sec::RoleName(info.role), store->File());
    return 0;
}

int TokenList(const TokenOptions& o, io::Writer& out, io::Writer& err) {
    auto store = storeOf(o, err);
    if (!store) return 1;
    auto r = store->List();
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "{}", e->message);
        return 1;
    }
    // The machine name of a token of enrollment (DIST-008), - for others.
    fmt::Println(out, "{:<10} {:<10} {:<20} {:<21} {}", "ID", "ROLE", "MACHINE", "CREATED", "LAST USE");
    for (const auto& t : std::get<std::vector<sec::TokenInfo>>(r)) {
        fmt::Println(out, "{:<10} {:<10} {:<20} {:<21} {}", t.id, sec::RoleName(t.role), t.machine.value_or("-"), utc(t.created),
                     t.last_use ? utc(*t.last_use) : "never");
    }
    return 0;
}

int TokenRevoke(const TokenOptions& o, io::Writer& out, io::Writer& err) {
    auto store = storeOf(o, err);
    if (!store) return 1;
    auto r = store->Revoke(o.id);
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "{}", e->message);
        return 1;
    }
    fmt::Println(out, "revoked token {}", o.id);
    return 0;
}

std::string ReadHiddenLine(std::istream* in, bool in_is_terminal) {
    std::string line;
    {
        NoEcho quiet(os::Stdin, in_is_terminal);
        if (in) std::getline(*in, line);
    }
    auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
    while (!line.empty() && space(line.back())) line.pop_back();
    std::size_t i = 0;
    while (i < line.size() && space(line[i])) ++i;
    return line.substr(i);
}

int Login(const LoginOptions& o, io::Writer& out, io::Writer& err) {
    std::string token;
    {
        // Not echoed on a terminal (SEC-001).
        if (o.in_is_terminal) fmt::Print(err, "Token: ");
        NoEcho quiet(os::Stdin, o.in_is_terminal);
        if (o.in) std::getline(*o.in, token);
    }
    if (o.in_is_terminal) fmt::Println(err, "");
    while (!token.empty() && (token.back() == '\r' || token.back() == ' ' || token.back() == '\t')) token.pop_back();
    while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) token.erase(0, 1);
    if (token.empty()) {
        fmt::Println(err, "no token on standard input");
        return 1;
    }
    if (auto e = sec::WriteTokenFile(o.file, token)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    fmt::Println(out, "wrote the token to {}", o.file);
    return 0;
}

}  // namespace jolt::cli

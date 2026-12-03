#include "cli/token.hpp"

#include "cache/server_config.hpp"
#include "dist/server_config.hpp"
#include "dsl/parser.hpp"
#include "sec/client.hpp"
#include "sec/token.hpp"

#include <gopp/fmt.hpp>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include <termios.h>
#include <unistd.h>

namespace jolt::cli {

namespace fs = std::filesystem;
using namespace gopp;

namespace {

std::string utc(sec::Time t) {
    return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::floor<std::chrono::seconds>(t));
}

std::optional<sec::Role> roleOf(const TokenOptions& o, io::Writer& err) {
    auto r = sec::ParseRole(o.role);
    if (!r) {
        if (o.role.empty()) fmt::Println(err, "--role is required: developer, ci or worker");
        else fmt::Println(err, "unknown role \"{}\": the roles are developer, ci and worker", o.role);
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

// Turns off echo on a terminal while a token is typed.
class NoEcho {
public:
    explicit NoEcho(bool on) {
        if (on && ::tcgetattr(0, &saved_) == 0) {
            termios t = saved_;
            t.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            active_ = ::tcsetattr(0, TCSANOW, &t) == 0;
        }
    }
    ~NoEcho() {
        if (active_) ::tcsetattr(0, TCSANOW, &saved_);
    }
    NoEcho(const NoEcho&) = delete;
    NoEcho& operator=(const NoEcho&) = delete;

private:
    termios saved_{};
    bool active_ = false;
};

}  // namespace

std::variant<TokenStoreLocation, std::string> FindTokenStore(const std::optional<fs::path>& config) {
    fs::path file;
    if (config) {
        file = *config;
    } else {
        std::error_code ec;
        file = fs::exists(DefaultSchedulerConfig, ec) ? fs::path(DefaultSchedulerConfig) : fs::path(cache::DefaultCacheConfig);
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::format("can't read the configuration file {}: {}", file.string(), std::strerror(errno));
    std::stringstream ss;
    ss << in.rdbuf();
    auto parsed = dsl::Parse(dsl::SourceFile{file.string(), ss.str(), dsl::FileKind::workspace});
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
    return std::format("{} names no token store: it isn't a configuration of the shared cache or the scheduler", file.string());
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
                 store->File().string());
    return 0;
}

int TokenImport(const TokenOptions& o, io::Writer& out, io::Writer& err) {
    auto role = roleOf(o, err);
    if (!role) return 1;
    auto store = storeOf(o, err);
    if (!store) return 1;
    std::string token;
    {
        NoEcho quiet(o.in_is_terminal);
        if (o.in) std::getline(*o.in, token);
    }
    while (!token.empty() && (token.back() == '\r' || token.back() == ' ' || token.back() == '\t')) token.pop_back();
    if (token.empty()) {
        fmt::Println(err, "no token on standard input");
        return 1;
    }
    auto r = store->Import(*role, token);
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "{}", e->message);
        return 1;
    }
    const auto& info = std::get<sec::TokenInfo>(r);
    fmt::Println(out, "imported token {} with role {} into {}", info.id, sec::RoleName(info.role), store->File().string());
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
    fmt::Println(out, "{:<10} {:<10} {:<21} {}", "ID", "ROLE", "CREATED", "LAST USE");
    for (const auto& t : std::get<std::vector<sec::TokenInfo>>(r)) {
        fmt::Println(out, "{:<10} {:<10} {:<21} {}", t.id, sec::RoleName(t.role), utc(t.created), t.last_use ? utc(*t.last_use) : "never");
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

int Login(const LoginOptions& o, io::Writer& out, io::Writer& err) {
    std::string token;
    {
        // Not echoed on a terminal (SEC-001).
        if (o.in_is_terminal) fmt::Print(err, "Token: ");
        NoEcho quiet(o.in_is_terminal);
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
    fmt::Println(out, "wrote the token to {}", o.file.string());
    return 0;
}

}  // namespace jolt::cli

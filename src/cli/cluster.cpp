#include "cli/cluster.hpp"

#include "cli/scheduler.hpp"
#include "cli/token.hpp"
#include "dist/cluster_serve.hpp"
#include "dist/worker_config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "engine/client_config.hpp"
#include "sandbox/sandbox.hpp"
#include "sec/client.hpp"
#include "sec/join.hpp"
#include "sec/token.hpp"
#include "util/files.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>

#include <chrono>
#include <format>

namespace jolt::cli {

using namespace gopp;

namespace {

std::string thisOS() {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "darwin";
#elif defined(_WIN32)
    return "windows";
#else
    return "other";
#endif
}

// jolt cluster init and serve run only on Linux (rule 1).
bool onLinux(const ClusterOptions& o, std::string_view command, io::Writer& err) {
    if ((o.goos.empty() ? thisOS() : o.goos) == "linux") return true;
    fmt::Println(err, "jolt cluster {}: the cluster's servers run only on Linux", command);
    return false;
}

std::string utc(sec::Time t) { return std::format("{:%Y-%m-%dT%H:%M:%SZ}", std::chrono::floor<std::chrono::seconds>(t)); }

// SIGTERM and SIGINT, or the test's channel, relayed as requests to stop.
int serve(const ClusterOptions& o, io::Writer& err) {
    chan<os::Signal> signals;
    bool own = !o.signals;
    if (own) {
        signals = make_chan<os::Signal>(2);
        os::signal::Notify(signals, os::Interrupt, syscall::SIGTERM_);
    } else {
        signals = *o.signals;
    }
    auto stops = make_chan<bool>(2);
    auto done = make_chan<bool>();
    go([signals, stops, done] {
        for (bool over = false; !over;) {
            select(recv(signals, [&](os::Signal) { stops.send(true); }), recv(done, [&] { over = true; }));
        }
    });
    dist::ClusterServeOptions so;
    so.dir = o.dir;
    so.version = std::string(JoltVersion);
    so.stops = stops;
    so.on_ready = o.on_ready;
    so.now = o.now;
    if (o.renew_check) so.renew_check = *o.renew_check;
    so.cache_settings = o.cache_settings;
    so.scheduler_settings = o.scheduler_settings;
    int code = dist::ServeCluster(so, err);
    done.close();
    if (own) os::signal::Stop(signals);
    return code;
}

std::optional<dist::ClusterInfo> load(const ClusterOptions& o, std::string_view command, io::Writer& err) {
    auto loaded = dist::LoadCluster(o.dir);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "jolt cluster {}: {}", command, *e);
        return std::nullopt;
    }
    return std::get<dist::ClusterInfo>(loaded);
}

}  // namespace

int ClusterInit(const ClusterOptions& o, io::Writer& out, io::Writer& err) {
    if (!onLinux(o, "init", err)) return 2;
    dist::ClusterInitOptions io;
    io.dir = o.dir;
    io.advertise_addr = o.advertise_addr;
    io.scheduler_port = o.scheduler_port;
    io.cache_port = o.cache_port;
    io.addresses = o.addresses;
    io.hostname = o.hostname;
    io.now = o.now;
    auto r = dist::InitCluster(io);
    if (auto* e = std::get_if<dist::ClusterInitError>(&r)) {
        fmt::Println(err, "jolt cluster init: {}", e->message);
        return e->code;
    }
    const auto& res = std::get<dist::ClusterInitResult>(r);
    const auto& c = res.cluster;
    if (!res.changed.empty()) {
        // Rule 5: what changed, and that everything else was kept.
        std::string what;
        for (std::size_t k = 0; k < res.changed.size(); ++k) {
            what += (k == 0 ? "" : k + 1 == res.changed.size() ? " and " : ", ") + res.changed[k];
        }
        fmt::Println(err, "jolt cluster init: the cluster in {} now has {}{}, and keeps its CA, tokens, join secrets and shared cache; machines "
                          "that joined before reach it again once they join again with --force",
                     o.dir, what, res.readdressed ? ", with a new server certificate from its CA" : "");
    } else {
        fmt::Println(err, "jolt cluster init: set up the cluster in {} at {}", o.dir, c.advertise);
    }
    // The join strings (rule 6): each on its own line after its role's name.
    for (sec::Role role : dist::JoinRoles) {
        auto j = dist::JoinStringOf(c, role);
        if (auto* e = std::get_if<dist::ClusterInitError>(&j)) {
            fmt::Println(err, "jolt cluster init: {}", e->message);
            return 1;
        }
        fmt::Println(out, "{}:", sec::RoleName(role));
        fmt::Println(out, "{}", std::get<std::string>(j));
    }
    fmt::Println(out, "A machine joins with jolt cluster join, which reads the join string of its role from standard input.");
    return serve(o, err);
}

int ClusterServe(const ClusterOptions& o, io::Writer& err) {
    if (!onLinux(o, "serve", err)) return 2;
    return serve(o, err);
}

int ClusterJoinString(const ClusterOptions& o, const std::string& roleName, bool rotate, io::Writer& out, io::Writer& err) {
    auto role = sec::ParseRole(roleName);
    if (!role) {
        fmt::Println(err, "jolt cluster join-string: unknown role \"{}\": the roles are developer, ci, worker and inspect", roleName);
        return 2;
    }
    auto c = load(o, "join-string", err);
    if (!c) return 1;
    if (rotate) {
        if (auto e = dist::RotateJoinSecret(*c, *role)) {
            fmt::Println(err, "jolt cluster join-string: {}", *e);
            return 1;
        }
        fmt::Println(err, "jolt cluster join-string: replaced the {} join secret: the old join string is no longer valid; machines that "
                          "joined with it keep their tokens",
                     sec::RoleName(*role));
    }
    auto j = dist::JoinStringOf(*c, *role);
    if (auto* e = std::get_if<dist::ClusterInitError>(&j)) {
        fmt::Println(err, "jolt cluster join-string: {}", e->message);
        return 1;
    }
    fmt::Println(out, "{}", std::get<std::string>(j));
    return 0;
}

int ClusterTokens(const ClusterOptions& o, io::Writer& out, io::Writer& err) {
    auto c = load(o, "tokens", err);
    if (!c) return 1;
    auto list = sec::EnrolledTokens(c->files.SchedulerTokens(), c->files.CacheTokens()).List();
    if (auto* e = std::get_if<sec::StoreError>(&list)) {
        fmt::Println(err, "jolt cluster tokens: {}", e->message);
        return 1;
    }
    fmt::Println(out, "{:<10} {:<10} {:<20} {:<21} {}", "ID", "ROLE", "MACHINE", "CREATED", "LAST USE");
    for (const auto& t : std::get<std::vector<sec::TokenInfo>>(list)) {
        fmt::Println(out, "{:<10} {:<10} {:<20} {:<21} {}", t.id, sec::RoleName(t.role), t.machine.value_or("-"), utc(t.created),
                     t.last_use ? utc(*t.last_use) : "never");
    }
    return 0;
}

int ClusterRevoke(const ClusterOptions& o, const std::string& id, io::Writer& out, io::Writer& err) {
    auto c = load(o, "revoke", err);
    if (!c) return 1;
    auto r = sec::EnrolledTokens(c->files.SchedulerTokens(), c->files.CacheTokens()).Revoke(id);
    if (auto* e = std::get_if<sec::StoreError>(&r)) {
        fmt::Println(err, "jolt cluster revoke: {}", e->message);
        return 1;
    }
    const auto& t = std::get<sec::TokenInfo>(r);
    fmt::Println(out, "revoked token {} of {} on the scheduler and the shared cache", t.id, t.machine.value_or("-"));
    return 0;
}

int ClusterLs(const ClusterLsOptions& o, io::Writer& out, io::Writer& err) {
    // The scheduler, ca and token as jolt build --remote finds them
    // (DSL-026, SEC-001).
    const std::string file = o.client_config.empty() ? engine::DefaultClientConfig() : o.client_config;
    auto loaded = engine::LoadClientConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "jolt cluster ls: {}", *e);
        return 1;
    }
    const auto& conf = std::get<engine::ClientConfig>(loaded);
    if (!conf.scheduler_url) {
        fmt::Println(err, "jolt cluster ls: {} names no scheduler: join the cluster with the inspect join string of jolt cluster init, "
                          "with jolt cluster join",
                     file);
        return 1;
    }
    dist::ListTarget t;
    t.scheduler_url = *conf.scheduler_url;
    t.timeout = o.timeout;
    if (conf.ca) {
        auto [data, rerr] = os::ReadFile(*conf.ca);
        if (rerr) {
            fmt::Println(err, "jolt cluster ls: can't read the ca {} of {}", *conf.ca, file);
            return 1;
        }
        t.ca_pem = std::string(asStringView(data));
    }
    auto token = sec::LoadToken(o.token ? *o.token : sec::TokenSource::FromEnvironment());
    if (auto* e = std::get_if<sec::TokenError>(&token)) {
        fmt::Println(err, "jolt cluster ls: {}", e->message);
        return 1;
    }
    const auto& tok = std::get<std::optional<std::string>>(token);
    if (!tok) {
        fmt::Println(err, "jolt cluster ls: no token is configured: join the cluster with the inspect join string of jolt cluster init, "
                          "with jolt cluster join, or set JOLT_TOKEN");
        return 1;
    }
    t.token = *tok;
    return dist::ListCluster(t, out, err);
}

namespace {

std::string dirOf(const std::string& p) { return filepath::Dir(p).str(); }

// Whether client.conf names a scheduler or a shared cache; an error if it
// can't be parsed.
std::variant<bool, std::string> namesServers(const std::string& file) {
    auto [data, err] = os::ReadFile(file);
    if (err) return false;
    auto parsed = dsl::Parse(dsl::SourceFile{file, std::string(asStringView(data)), dsl::FileKind::workspace});
    if (parsed.error) return parsed.error->String();
    for (const auto& s : parsed.file->stmts) {
        if (s.kind == dsl::Stmt::Kind::block && (s.keyword == "cache" || s.keyword == "scheduler")) return true;
    }
    return false;
}

// client.conf with ca, cache and scheduler set, keeping its other settings
// (rule 14).
// Index 0 the file's text, index 1 an error.
using ConfOr = std::variant<std::string, std::string>;
std::variant<std::string, std::string> clientConf(const std::string& file, const sec::JoinString& j) {
    std::string kept;
    if (auto [data, rerr] = os::ReadFile(file); !rerr) {
        auto parsed = dsl::Parse(dsl::SourceFile{file, std::string(asStringView(data)), dsl::FileKind::workspace});
        if (parsed.error) return ConfOr(std::in_place_index<1>, std::format("can't keep the settings of {}: {}", file, parsed.error->String()));
        dsl::File f = std::move(*parsed.file);
        std::erase_if(f.stmts, [](const dsl::Stmt& s) {
            if (s.kind == dsl::Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "ca") return true;
            return s.kind == dsl::Stmt::Kind::block && (s.keyword == "cache" || s.keyword == "scheduler");
        });
        auto formatted = dsl::Format(f);
        if (auto* e = std::get_if<dsl::SyntaxError>(&formatted)) return ConfOr(std::in_place_index<1>, std::format("can't keep the settings of {}: {}", file, e->String()));
        kept = std::get<std::string>(formatted);
        if (!kept.empty() && !kept.ends_with('\n')) kept += '\n';
    }
    return ConfOr(std::in_place_index<0>, kept + std::format("ca = \"ca.pem\"\ncache {{ url = \"{}\" }}\nscheduler {{ url = \"{}\" }}\n", j.cache_url, j.scheduler_url));
}

std::string workerConf(const sec::JoinString& j) {
    return std::format(
        "# Written by jolt cluster join (DIST-008); DIST-002's defaults for every other setting.\n"
        "worker {{\n"
        "  scheduler  = \"{}\"\n"
        "  cache      = \"{}\"\n"
        "  ca         = \"ca.pem\"\n"
        "  token_file = \"token\"\n"
        "}}\n",
        j.scheduler_url, j.cache_url);
}

std::optional<std::string> ensureDir(const std::string& dir, os::FileMode mode) {
    if (util::Exists(dir)) return std::nullopt;
    if (auto err = os::MkdirAll(dir, mode)) return std::format("can't create {}: {}", dir, err.Error().str());
    (void)os::Chmod(dir, mode);
    return std::nullopt;
}

}  // namespace

int ClusterJoin(const ClusterJoinOptions& o, io::Writer& out, io::Writer& err) {
    // Never repeats the argument, which may be a join string (rule 11).
    if (!o.args.empty()) {
        fmt::Println(err, "jolt cluster join: usage: the join string is read from standard input, never taken as an argument: "
                          "pipe it in, or paste it when asked");
        return 2;
    }
    if (o.in_is_terminal) fmt::Print(err, "Join string: ");
    std::string text = ReadHiddenLine(o.in, o.in_is_terminal);
    if (o.in_is_terminal) fmt::Println(err, "");
    if (text.empty()) {
        fmt::Println(err, "jolt cluster join: no join string on standard input");
        return 2;
    }
    auto parsed = sec::ParseJoinString(text);
    if (auto* e = std::get_if<std::string>(&parsed)) {
        fmt::Println(err, "jolt cluster join: the join string isn't well-formed: {}", *e);
        return 2;
    }
    const sec::JoinString j = std::get<sec::JoinString>(parsed);
    const bool worker = j.role == sec::Role::worker;
    std::string machine = o.name ? *o.name : (o.hostname ? o.hostname() : os::Hostname().first.str());

    // The files it would replace, before it connects (rule 16).
    const std::string configDir = o.config_dir.empty() ? dirOf(sec::TokenFilePath()) : o.config_dir;
    const std::string tokenFile = o.config_dir.empty() ? sec::TokenFilePath() : filepath::Join(configDir, "token").str();
    const std::string clientFile = filepath::Join(configDir, "client.conf").str();
    const std::string workerFile = o.config ? filepath::Abs(*o.config).first.str() : dist::DefaultJoinedWorkerConfig(o.account ? *o.account : dist::ThisAccount());
    auto refuse = [&](const std::string& file, std::string_view what) {
        fmt::Println(err, "jolt cluster join: {} {}: --force replaces it", file, what);
        return 1;
    };
    if (worker) {
        if (!o.force && util::Exists(workerFile)) return refuse(workerFile, "exists");
#if !defined(_WIN32)
        // Before a token is made that could be written nowhere.
        if (!dist::CanWriteDir(dirOf(workerFile))) {
            fmt::Println(err, "jolt cluster join: can't write {}: {} can't be written by this user: choose another file with --config", workerFile,
                         dirOf(workerFile));
            return 1;
        }
#endif
        // DIST-002's startup checks, without enrolling if one fails (rule 15).
        auto why = o.sandbox_unavailable ? o.sandbox_unavailable() : sandbox::Unavailable();
        if (why) {
            fmt::Println(err, "jolt cluster join: the sandbox can't be set up, so this machine isn't enrolled as a worker: {}", *why);
            return 1;
        }
    } else if (!o.force) {
        if (util::Exists(tokenFile)) return refuse(tokenFile, "exists");
        auto names = namesServers(clientFile);
        if (auto* e = std::get_if<std::string>(&names)) {
            fmt::Println(err, "jolt cluster join: {}", *e);
            return 1;
        }
        if (std::get<bool>(names)) return refuse(clientFile, "names a scheduler or shared cache");
    }

    auto enrolled = dist::EnrollWith(j, machine, o.timeout);
    if (auto* e = std::get_if<std::string>(&enrolled)) {
        fmt::Println(err, "jolt cluster join: {}", *e);
        return 1;
    }
    const dist::Enrolled& en = std::get<dist::Enrolled>(enrolled);
    auto failed = [&](const std::string& why) {
        fmt::Println(err, "jolt cluster join: enrolled as token {}, but {}", en.token_id, why);
        return 1;
    };

    if (worker) {
        // worker.conf with ca.pem and token beside it (rule 15).
        const std::string dir = dirOf(workerFile);
        if (auto e = ensureDir(dir, 0755)) return failed(*e);
        const std::string ca = filepath::Join(dir, "ca.pem").str();
        const std::string token = filepath::Join(dir, "token").str();
        if (auto e = dist::WriteClusterFile(ca, en.ca_pem, 0644)) return failed(*e);
        if (auto e = sec::WriteTokenFile(token, en.token)) return failed(*e);
        if (auto e = dist::WriteClusterFile(workerFile, workerConf(j), 0644)) return failed(*e);
        fmt::Println(out, "joined the cluster at {} as the worker {}, token {}", j.scheduler_url, machine, en.token_id);
        fmt::Println(out, "wrote {}, {} and {}; later starts of the worker use jolt worker", workerFile, ca, token);
        WorkerCliOptions w = o.worker;
        w.config = workerFile;
        return Worker(w, err);
    }

    // The user's configuration (rule 14).
    if (auto e = ensureDir(configDir, 0700)) return failed(*e);
    auto conf = clientConf(clientFile, j);
    if (conf.index() == 1) return failed(std::get<1>(conf));
    const std::string ca = filepath::Join(configDir, "ca.pem").str();
    if (auto e = sec::WriteTokenFile(tokenFile, en.token)) return failed(*e);
    if (auto e = dist::WriteClusterFile(ca, en.ca_pem, 0644)) return failed(*e);
    if (auto e = dist::WriteClusterFile(clientFile, std::get<0>(conf), 0644)) return failed(*e);
    fmt::Println(out, "joined the cluster at {} as {} {} machine named {}, token {}", j.scheduler_url, j.role == sec::Role::inspect ? "an" : "a",
                 sec::RoleName(j.role), machine, en.token_id);
    fmt::Println(out, "wrote the token file {}, the cluster's CA certificate {} and {}", tokenFile, ca, clientFile);
    std::optional<std::string> envToken;
    if (o.env_token) envToken = *o.env_token;
    else if (auto [t, set] = os::LookupEnv("JOLT_TOKEN"); set) envToken = t.str();
    if (envToken) fmt::Println(err, "warning: JOLT_TOKEN is set and takes precedence over the token file {} (SEC-001)", tokenFile);
    return 0;
}

}  // namespace jolt::cli

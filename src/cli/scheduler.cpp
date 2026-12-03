#include "cli/scheduler.hpp"

#include "dist/serve.hpp"
#include "dist/server_config.hpp"

#include <gopp/fmt.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>

#include <charconv>
#include <climits>
#include <format>

namespace jolt::cli {

using namespace gopp;

namespace {

// The path made absolute against the working directory.
std::string absolute(const std::string& p) { return filepath::Abs(p).first.str(); }

// The configuration file and the settings it gives, or an error naming the
// file and the setting.
std::variant<dist::SchedulerFileConfig, std::string> load(const std::optional<std::string>& config, std::string& file) {
    file = config ? *config : std::string(dist::DefaultSchedulerConfig);
    return dist::LoadSchedulerConfig(file);
}

}  // namespace

int Scheduler(const SchedulerOptions& o, io::Writer& err) {
#ifndef __linux__
    fmt::Println(err, "jolt scheduler: the scheduler runs only on Linux");
    return 2;
#endif
    std::string file;
    auto loaded = load(o.config, file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    dist::SchedulerFileConfig c = std::get<dist::SchedulerFileConfig>(loaded);
    if (o.listen) c.listen = *o.listen;
    if (o.certificate) c.certificate = absolute(*o.certificate);
    if (o.key) c.key = absolute(*o.key);
    if (o.token_store) c.token_store = absolute(*o.token_store);
    auto duration = [&](const std::optional<std::string>& v, std::string_view flag, dist::Clock::duration& out) {
        if (!v) return true;
        auto d = dist::ParseDuration(*v);
        if (!d) {
            fmt::Println(err, "--{} \"{}\" isn't a duration: write a number with s, min or h, such as 60 s", flag, *v);
            return false;
        }
        out = *d;
        return true;
    };
    if (!duration(o.retention, "retention", c.cluster.retention) || !duration(o.worker_timeout, "worker-timeout", c.cluster.worker_timeout) ||
        !duration(o.no_worker_wait, "no-worker-wait", c.cluster.no_worker_wait) || !duration(o.heartbeat, "heartbeat", c.cluster.heartbeat_interval)) {
        return 1;
    }
    if (o.max_returns) {
        int n = -1;
        const std::string& v = *o.max_returns;
        auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
        if (ec != std::errc() || p != v.data() + v.size() || n < 0) {
            fmt::Println(err, "--max-returns \"{}\" isn't an int of 0 or more", v);
            return 1;
        }
        c.cluster.max_returns = n;
    }
    if (auto e = dist::CheckSchedulerConfig(c, file)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }

    dist::ServeSettings s;
    s.listen = c.listen;
    s.cert = *c.certificate;
    s.key = *c.key;
    s.token_store = c.token_store;
    s.cluster = c.cluster;
    s.verbose = o.verbose;
    s.version = std::string(JoltVersion);

    chan<os::Signal> signals;
    bool own = !o.signals;
    if (own) {
        signals = make_chan<os::Signal>(2);
        os::signal::Notify(signals, os::Interrupt, syscall::SIGTERM_);
    } else {
        signals = *o.signals;
    }
    // SIGTERM or SIGINT stops it (DIST-004).
    auto stop = make_chan<bool>();
    auto done = make_chan<bool>();
    go([signals, stop, done] {
        select(recv(signals, [&](os::Signal) { stop.close(); }), recv(done, [] {}));
    });
    int code = dist::RunScheduler(s, err, stop, o.on_ready);
    done.close();
    if (own) os::signal::Stop(signals);
    return code;
}

int SchedulerCheck(const std::optional<std::string>& config, io::Writer& err) {
    std::string file;
    auto loaded = load(config, file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    const auto& c = std::get<dist::SchedulerFileConfig>(loaded);
    if (!c.certificate) {
        fmt::Println(err, "{}: the certificate is missing: set certificate to the PEM file of the scheduler's certificate chain", file);
        return 1;
    }
    return dist::CheckScheduler(c.listen, *c.certificate, err);
}

}  // namespace jolt::cli

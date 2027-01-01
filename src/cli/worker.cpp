#include "cli/worker.hpp"
#include "files/paths.hpp"

#include "cache/local.hpp"
#include "cache/server_config.hpp"
#include "cli/scheduler.hpp"
#include "dist/default_paths.hpp"
#include "dist/worker_config.hpp"
#include "sec/client.hpp"

#include <gopp/errors.hpp>
#include <gopp/fmt.hpp>
#include <gopp/os.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#if defined(_WIN32)
#include <gopp/sys/windows/svc.hpp>
#else
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>

#include <charconv>
#include <climits>
#include <format>
#include <sstream>

namespace jolt::cli {

using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

#if !defined(_WIN32)
bool onPath(const std::string& path_env, const std::string& name) {
    std::stringstream ss(path_env);
    for (std::string dir; std::getline(ss, dir, ':');) {
        if (dir.empty()) continue;
        std::string p = filepath::Join(dir, name).str();
        auto [fi, serr] = os::Stat(p);
        if (!serr && fi->Mode().IsRegular() && !unix::Access(p, unix::X_OK_)) return true;
    }
    return false;
}
#endif

// The path made absolute against the working directory.
std::string absolute(const std::string& p) { return filepath::Abs(p).first.str(); }

}  // namespace

int Worker(const WorkerCliOptions& o, io::Writer& err) {
    std::string file = o.config ? *o.config : dist::DefaultWorkerConfig();
    auto loaded = dist::LoadWorkerConfig(file);
    if (auto* e = std::get_if<std::string>(&loaded)) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    dist::WorkerFileConfig c = std::get<dist::WorkerFileConfig>(loaded);

    // Command-line options override the file (DIST-002).
    auto size = [&](const std::optional<std::string>& v, std::string_view flag, std::optional<std::uint64_t>& out) {
        if (!v) return true;
        auto n = cache::ParseSize(*v);
        if (!n || *n == 0) {
            fmt::Println(err, "--{} \"{}\" isn't a size: write bytes, or a number with B, KiB, MiB, GiB or TiB", flag, *v);
            return false;
        }
        out = *n;
        return true;
    };
    if (o.scheduler) c.scheduler = *o.scheduler;
    if (o.cache) c.cache = *o.cache;
    if (o.ca) c.ca = absolute(*o.ca);
    if (o.token_file) c.token_file = absolute(*o.token_file);
    if (o.cache_dir) c.cache_dir = absolute(*o.cache_dir);
    if (o.id) c.id = *o.id;
    if (!size(o.cache_size, "cache-size", c.cache_size) || !size(o.memory_threshold, "memory-threshold", c.memory_threshold) ||
        !size(o.nix_store_size, "nix-store-size", c.nix_store_size)) {
        return 1;
    }
    if (o.cpus) {
        int n = 0;
        const std::string& v = *o.cpus;
        auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
        if (ec != std::errc() || p != v.data() + v.size() || n < 1) {
            fmt::Println(err, "--cpus \"{}\" isn't an int of 1 or more", v);
            return 1;
        }
        c.cpus = n;
    }
    std::optional<std::string> envToken;
    if (o.env_token) {
        envToken = *o.env_token;
    } else if (auto [t, set] = os::LookupEnv("JOLT_TOKEN"); set) {
        envToken = t.str();
    }
    if (auto e = dist::CheckWorkerConfig(c, file, envToken.has_value())) {
        fmt::Println(err, "{}", *e);
        return 1;
    }
    // The token: JOLT_TOKEN's, or the token file's (SEC-001).
    sec::TokenSource src;
    src.env = envToken;
    if (c.token_file) src.file = *c.token_file;
    auto token = sec::LoadToken(src);
    if (auto* e = std::get_if<sec::TokenError>(&token)) {
        fmt::Println(err, "{}: token_file: {}", file, e->message);
        return 1;
    }
    if (!std::get<std::optional<std::string>>(token)) {
        fmt::Println(err, "{}: token_file: {} holds no token", file, c.token_file ? *c.token_file : std::string("JOLT_TOKEN"));
        return 1;
    }
    std::string ca;
    if (c.ca) {
        auto [data, rerr] = os::ReadFile(*c.ca);
        if (rerr) {
            fmt::Println(err, "{}: ca: can't read {}", file, *c.ca);
            return 1;
        }
        ca = std::string(asStringView(data));
    }

    dist::WorkerOptions w;
    w.scheduler = c.scheduler;
    w.cache = c.cache;
    w.ca_pem = ca;
    w.token = *std::get<std::optional<std::string>>(token);
    w.cache_dir = c.cache_dir ? *c.cache_dir : cache::DefaultDirectory();
    w.cache_size = c.cache_size;
    w.cpus = c.cpus;
    w.cpu_slots_dir = o.cpu_slots_dir;
    w.memory_threshold = c.memory_threshold;
    if (c.id) {
        w.id = *c.id;
    } else {
        w.id = os::Hostname().first.str();
    }
    w.version = std::string(JoltVersion);
    // Its devices and secrets (SANDBOX-006, SANDBOX-007), /dev/kvm
    // (SANDBOX-005) and binfmt_misc's emulators (SANDBOX-010), for jobs
    // with capabilities.
    w.machine.name = w.id;
    w.machine.devices = c.devices;
    w.machine.secrets_dir = c.secrets_dir;
    w.machine.credentials = c.credentials;  // DOWNLOAD-003
    w.machine.device_locks_dir = o.device_locks_dir;
    if (o.kvm_device) w.machine.kvm = *o.kvm_device;
    if (o.binfmt_dir) w.machine.binfmt_dir = *o.binfmt_dir;
    w.machine.environment = o.environment;
    w.backoff = o.backoff;
    w.sandbox_unavailable = o.sandbox_unavailable;
    w.audit_unavailable = o.audit_unavailable;
    w.identify = o.identify;
    w.http = o.http;

    // Its toolchains: the file's list, or those detected on PATH (DIST-002).
    std::string path = o.path ? *o.path : os::Getenv("PATH").str();
    w.path = path;
    std::vector<dist::ConfiguredToolchain> listed = c.toolchains ? *c.toolchains : dist::DetectToolchains(path);
    for (const auto& t : listed) {
        auto id = dist::IdentifyToolchain(t, w.cache_dir, path);
        if (auto* e = std::get_if<std::string>(&id)) {
            if (c.toolchains) {
                fmt::Println(err, "{}: toolchain {}: {}", file, t.driver, *e);
                return 1;
            }
            fmt::Println(err, "skipping the toolchain {}: {}", t.driver, *e);
            continue;
        }
        w.toolchains.push_back(std::get<dist::WorkerToolchain>(id));
    }
    // Nix (DIST-002, DIST-005): a store at /nix/store and nix-store on PATH.
    auto isDir = [](std::string_view p) {
        auto [fi, serr] = os::Stat(p);
        return !serr && fi->IsDir();
    };
#if defined(_WIN32)
    // No Windows worker has Nix (DIST-005 rule 10).
    (void)isDir;
    w.has_nix = o.has_nix ? *o.has_nix : false;
#else
    w.has_nix = o.has_nix ? *o.has_nix : isDir("/nix/store") && onPath(path, "nix-store");
#endif
    // Its Nix binary caches and Nix store size limit (DIST-002).
    w.nix_caches = c.nix_caches;
    w.nix_store_size = c.nix_store_size;
    w.nix_store = o.nix_store;
    if (o.on_start) o.on_start(w);

    chan<os::Signal> signals;
    bool own = !o.signals;
    if (own) {
        signals = make_chan<os::Signal>(2);
        os::signal::Notify(signals, os::Interrupt, syscall::SIGTERM_);
    } else {
        signals = *o.signals;
    }
#if defined(_WIN32)
    // Started by the service control manager: a service stop (or a
    // shutdown) arrives as SIGTERM, as Ctrl-C and Ctrl-Break arrive as
    // SIGINT (DIST-002 rule 11); the SCM sees the service stopped, with the
    // worker's exit code, when it ends.
    bool service = false;
    if (own) {
        if (auto [is, serr] = svc::IsWindowsService(); is) {
            if (auto e = svc::Start()) {
                fmt::Println(err, "can't connect to the service control manager: {}", e.Error().view());
                os::signal::Stop(signals);
                return 1;
            }
            service = true;
        }
    }
#endif
    // Each SIGTERM or SIGINT is one request to stop (DIST-002).
    auto stops = make_chan<bool>(2);
    auto done = make_chan<bool>();
    go([signals, stops, done] {
        for (bool over = false; !over;) {
            select(recv(signals, [&](os::Signal) { stops.send(true); }), recv(done, [&] { over = true; }));
        }
    });
    int code = dist::RunWorker(w, err, stops);
    done.close();
    if (own) os::signal::Stop(signals);
#if defined(_WIN32)
    if (service) svc::Stopped(static_cast<uint32>(code));
#endif
    return code;
}

}  // namespace jolt::cli

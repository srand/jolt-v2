#include "cli/worker.hpp"

#include "cache/local.hpp"
#include "cache/server_config.hpp"
#include "cli/scheduler.hpp"
#include "dist/worker_config.hpp"
#include "sec/client.hpp"

#include <gopp/fmt.hpp>
#include <gopp/os/signal.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>

#include <charconv>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include <unistd.h>

namespace jolt::cli {

namespace fs = std::filesystem;
using namespace gopp;

namespace {

bool onPath(const std::string& path_env, const std::string& name) {
    std::stringstream ss(path_env);
    for (std::string dir; std::getline(ss, dir, ':');) {
        std::error_code ec;
        if (!dir.empty() && fs::is_regular_file(fs::path(dir) / name, ec) && ::access((fs::path(dir) / name).c_str(), X_OK) == 0) return true;
    }
    return false;
}

}  // namespace

int Worker(const WorkerCliOptions& o, io::Writer& err) {
    fs::path file = o.config ? *o.config : fs::path(dist::DefaultWorkerConfig);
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
    if (o.ca) c.ca = fs::absolute(*o.ca);
    if (o.token_file) c.token_file = fs::absolute(*o.token_file);
    if (o.cache_dir) c.cache_dir = fs::absolute(*o.cache_dir);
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
    } else if (const char* t = std::getenv("JOLT_TOKEN")) {
        envToken = std::string(t);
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
        fmt::Println(err, "{}: token_file: {}", file.string(), e->message);
        return 1;
    }
    if (!std::get<std::optional<std::string>>(token)) {
        fmt::Println(err, "{}: token_file: {} holds no token", file.string(), c.token_file ? c.token_file->string() : std::string("JOLT_TOKEN"));
        return 1;
    }
    std::string ca;
    if (c.ca) {
        std::ifstream in(*c.ca, std::ios::binary);
        if (!in) {
            fmt::Println(err, "{}: ca: can't read {}", file.string(), c.ca->string());
            return 1;
        }
        std::stringstream ss;
        ss << in.rdbuf();
        ca = ss.str();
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
        char host[256] = {};
        ::gethostname(host, sizeof(host) - 1);
        w.id = host;
    }
    w.version = std::string(JoltVersion);
    // Its devices and secrets (SANDBOX-006, SANDBOX-007), and /dev/kvm
    // (SANDBOX-005), for jobs with capabilities.
    w.machine.name = w.id;
    w.machine.devices = c.devices;
    w.machine.secrets_dir = c.secrets_dir;
    w.machine.device_locks_dir = o.device_locks_dir;
    if (o.kvm_device) w.machine.kvm = *o.kvm_device;
    w.machine.environment = o.environment;
    w.backoff = o.backoff;
    w.sandbox_unavailable = o.sandbox_unavailable;
    w.identify = o.identify;
    w.http = o.http;

    // Its toolchains: the file's list, or those detected on PATH (DIST-002).
    std::string path = o.path ? *o.path : std::string(std::getenv("PATH") ? std::getenv("PATH") : "");
    std::vector<dist::ConfiguredToolchain> listed = c.toolchains ? *c.toolchains : dist::DetectToolchains(path);
    for (const auto& t : listed) {
        auto id = dist::IdentifyToolchain(t, w.cache_dir);
        if (auto* e = std::get_if<std::string>(&id)) {
            if (c.toolchains) {
                fmt::Println(err, "{}: toolchain {}: {}", file.string(), t.driver.string(), *e);
                return 1;
            }
            fmt::Println(err, "skipping the toolchain {}: {}", t.driver.string(), *e);
            continue;
        }
        w.toolchains.push_back(std::get<dist::WorkerToolchain>(id));
    }
    // Nix (DIST-002, DIST-005): a store at /nix/store and nix-store on PATH.
    std::error_code ec;
    w.has_nix = o.has_nix ? *o.has_nix : fs::is_directory("/nix/store", ec) && onPath(path, "nix-store");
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
    return code;
}

}  // namespace jolt::cli

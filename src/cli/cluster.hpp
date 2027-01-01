// jolt cluster (DIST-008): init, serve, join, join-string, tokens, revoke
// and ls.
#pragma once

#include "cli/worker.hpp"
#include "dist/cluster_serve.hpp"
#include "dist/default_paths.hpp"
#include "sec/client.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <chrono>
#include <functional>
#include <istream>
#include <optional>
#include <string>
#include <vector>

namespace jolt::cli {

// The settings of jolt cluster init and serve, and of the commands that
// work on the cluster directory.
struct ClusterOptions {
    std::string dir;                             // --dir, or dist::DefaultClusterDir()
    std::optional<std::string> advertise_addr;   // init --advertise-addr
    // init --scheduler-port and --cache-port, if given: 9091 and 9090 for a
    // new cluster, an existing one's ports if not given.
    std::optional<int> scheduler_port;
    std::optional<int> cache_port;

    // For tests: the OS it runs on ("linux", "darwin", "windows"; this
    // one's if empty), the seams of dist::ClusterInitOptions and
    // dist::ClusterServeOptions, and where requests to stop arrive
    // (SIGTERM and SIGINT if unset).
    std::string goos;
    std::function<std::vector<std::string>()> addresses;
    std::function<std::string()> hostname;
    std::function<gopp::time::Time()> now;
    std::optional<gopp::chan<gopp::os::Signal>> signals;
    std::function<void(const dist::ClusterInfo&)> on_ready;
    std::optional<std::chrono::milliseconds> renew_check;
    std::function<void(cache::ServerConfig&)> cache_settings;
    std::function<void(dist::SchedulerConfig&)> scheduler_settings;
};

// jolt cluster init: sets up the cluster, prints the join strings on out
// and serves it, logging to err. 2 on a system other than Linux or for an
// advertise address it can't choose.
int ClusterInit(const ClusterOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt cluster serve: serves the cluster, logging to err.
int ClusterServe(const ClusterOptions& o, gopp::io::Writer& err);
// jolt cluster join-string <role> [--rotate]: prints the role's join string.
int ClusterJoinString(const ClusterOptions& o, const std::string& role, bool rotate, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt cluster tokens: the enrolled tokens, never a token.
int ClusterTokens(const ClusterOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt cluster revoke <id>: on both the scheduler and the shared cache.
int ClusterRevoke(const ClusterOptions& o, const std::string& id, gopp::io::Writer& out, gopp::io::Writer& err);
// jolt cluster ls (DIST-008 rule 19), on a machine joined with the inspect
// join string: asks the scheduler of the user's client.conf, verified
// against its ca, with the user's token (JOLT_TOKEN or the token file), as
// jolt build --remote reaches it.
struct ClusterLsOptions {
    // For tests: client.conf (engine::DefaultClientConfig() if empty), the
    // token's source (sec::TokenSource::FromEnvironment() if unset) and how
    // long the scheduler may take to answer.
    std::string client_config;
    std::optional<sec::TokenSource> token;
    std::chrono::milliseconds timeout = std::chrono::seconds(10);
};
int ClusterLs(const ClusterLsOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);

struct ClusterJoinOptions {
    // The arguments that aren't options: a usage error, never repeated.
    std::vector<std::string> args;
    // Where the join string is read; a terminal doesn't echo it.
    std::istream* in = nullptr;
    bool in_is_terminal = false;
    std::optional<std::string> name;    // --name: the machine's name; its host name if unset
    bool force = false;                 // --force
    std::optional<std::string> config;  // --config: worker.conf's path, for a worker join string

    // For tests: the user's configuration directory (the token file's,
    // SEC-001 and DSL-026, if empty), JOLT_TOKEN (the process's if unset),
    // the host name, the sandbox check (sandbox::Unavailable if unset), and
    // the settings of the worker it then runs (cli::Worker; its config is
    // set to the worker.conf written).
    std::string config_dir;
    std::optional<dist::Account> account;  // that chooses worker.conf's default path; this process's if unset
    std::optional<std::optional<std::string>> env_token;
    std::function<std::string()> hostname;
    std::function<std::optional<std::string>()> sandbox_unavailable;
    WorkerCliOptions worker;
    std::chrono::milliseconds timeout = std::chrono::seconds(30);
};

// jolt cluster join: reads a join string from o.in, enrolls, writes the
// machine's configuration and, for a worker, runs the worker. 2 for an
// argument or a join string that isn't well-formed; 1 for another error,
// which names the server or the file, never a secret.
int ClusterJoin(const ClusterJoinOptions& o, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::cli

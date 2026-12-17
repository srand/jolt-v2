// jolt cluster serve (DIST-008 rules 7 to 10, 17 and 19): the scheduler
// (DIST-004) and the shared cache (CACHE-003) of a cluster directory in one
// process, with the Cluster service of contracts/scheduler.proto on the
// scheduler: enrollment, and what jolt cluster ls shows to an inspect
// token.
#pragma once

#include "cache/server_config.hpp"
#include "dist/cluster.hpp"
#include "dist/scheduler.hpp"

#include <gopp/chan.hpp>
#include <gopp/io.hpp>
#include <gopp/time.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <string>

namespace jolt::dist {

struct ClusterServeOptions {
    std::string dir{DefaultClusterDir};
    std::string version;  // Jolt's, for the scheduler's ready line and workers
    // Each value is one request to stop (SIGTERM or SIGINT): the first
    // stops both servers, letting the shared cache's calls in progress
    // finish for up to 30 s; a second stops at once, with exit code 1.
    gopp::chan<bool> stops;
    // Called once both servers listen and the ready line is logged.
    std::function<void(const ClusterInfo&)> on_ready;
    // The clock of the certificate's renewal, and how often it is checked
    // while serving (first once both servers listen).
    std::function<gopp::time::Time()> now;
    std::chrono::milliseconds renew_check = std::chrono::hours(1);
    // For tests: changes to the shared cache's settings, such as its file
    // system's size, and to the scheduler's.
    std::function<void(cache::ServerConfig&)> cache_settings;
    std::function<void(SchedulerConfig&)> scheduler_settings;
};

// Serves the cluster in o.dir until it is asked to stop, logging both
// servers' lines and its own to log, each prefixed with "scheduler:",
// "cache:" or "cluster:" and then the UTC time. Returns the exit code: 0
// once stopped, 1 after a second request to stop, and 1 for a directory
// that holds no cluster or a server that can't start, with an error naming
// the directory or the server. Linux only (the caller checks).
int ServeCluster(const ClusterServeOptions& o, gopp::io::Writer& log);

// Where jolt cluster ls (DIST-008 rule 19) asks, as a client reaches the
// scheduler: the scheduler url and CA certificates of the user's
// client.conf (empty: the OS's roots only) and the user's token.
struct ListTarget {
    std::string scheduler_url;
    std::string ca_pem;
    std::string token;  // never printed
    std::chrono::milliseconds timeout = std::chrono::seconds(10);
};

// jolt cluster ls: asks the scheduler of t what is connected, over TLS 1.3
// with t's token, and prints one line per part on out. Returns 0, or 1
// with an error on err: one naming the scheduler url and saying the
// cluster isn't running or can't be reached; one saying the scheduler
// wasn't set up with jolt cluster init (UNIMPLEMENTED); or the scheduler's
// refusal of the token, which for a role other than inspect names it.
int ListCluster(const ListTarget& t, gopp::io::Writer& out, gopp::io::Writer& err);

}  // namespace jolt::dist

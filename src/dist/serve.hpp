// Running the scheduler and checking that it answers (DIST-004): what
// jolt scheduler and jolt scheduler check do once their settings are
// known. scheduler.conf is read by server_config.hpp.
#pragma once

#include "dist/server.hpp"
#include "sec/token.hpp"

#include <gopp/chan.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/io.hpp>

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace jolt::dist {

// The scheduler's Authenticate on its token store (SEC-001): a valid
// token's id and role, a revoked token's id for the log, nothing for a
// token the store doesn't know.
Authenticate TokenStoreAuthentication(std::shared_ptr<sec::Verifier> verifier);

struct ServeSettings {
    std::string listen = ":9091";  // the listen address (DIST-004)
    std::string cert;              // the PEM file of the certificate chain (SEC-001)
    std::string key;               // the PEM file of the private key (SEC-001)
    std::string token_store;       // the token store file, if authenticate is unset (SEC-001)
    SchedulerConfig cluster;       // the cluster's settings (DIST-004)
    bool verbose = false;          // -v: a line per job state change
    std::string version;           // Jolt's version, for the ready line
    Authenticate authenticate;     // the token store (SEC-001): token_store's if unset
    std::function<Clock::time_point()> now;  // the steady clock if unset
    // jolt cluster serve's Cluster service (DIST-008), made once the
    // server exists; none for jolt scheduler.
    std::function<gopp::ptr<pb::ClusterServer>(SchedulerServer&)> cluster_service;
};

// Runs the scheduler until stop is closed or receives (the command relays
// SIGTERM and SIGINT to it), logging to log, one line per event, each
// starting with the UTC time. Returns the exit code: 0 once stopped, 2 on
// a system other than Linux, and 1 if it can't start, with an error
// naming what is missing or the address it can't bind and why. ready, if
// set, is called with the address it listens on once it has logged that
// it is ready. Each new connection gets the certificate of the files as
// they are then: changed files are reloaded, and a reload that fails
// keeps the last good certificate and is logged (SEC-001).
int RunScheduler(const ServeSettings& settings, gopp::io::Writer& log, gopp::chan<bool> stop,
                 const std::function<void(const std::string&)>& ready = {});

// jolt scheduler check (DIST-004): connects to address and completes a TLS
// 1.3 handshake that succeeds only if the scheduler presents the leaf
// certificate of the PEM file certificate (no CA, no host name), sending
// no token and no request. Returns 0 if it completes, and otherwise 1 with
// an error on err naming the address and the reason.
int CheckScheduler(std::string_view address, const std::string& certificate, gopp::io::Writer& err);

}  // namespace jolt::dist

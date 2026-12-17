// The scheduler on the network (DIST-001 to DIST-004, SEC-001, ADR-0010):
// the gRPC services of contracts/scheduler.proto, Builds and Workers, over
// HTTP/2 with TLS 1.3 only (SEC-INV-001), wrapping the in-memory core of
// scheduler.hpp. Each call feeds the core what arrives on its stream and
// sends what the core has for it; the core is ticked after each message
// and periodically, on the server's clock.
#pragma once

#include "dist/scheduler.hpp"

#include "scheduler_grpc.pb.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/crypto/tls.hpp>
#include <gopp/errors.hpp>
#include <gopp/net.hpp>
#include <gopp/ptr.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::dist {

// What a token is, as the scheduler's token store says (SEC-001).
struct Authentication {
    // The token's id and role, if it is valid.
    std::optional<Caller> caller;
    // A token the store knows but that isn't valid, such as a revoked one:
    // its id, for the log. Empty if the store doesn't know the token.
    std::string token_id;
};

// The seam to SEC-001's token store: checks the token of a call's
// "authorization: Bearer <token>" metadata. The server reads the metadata
// and refuses a call without a token itself; this is called only with a
// token, and never logs it.
using Authenticate = std::function<Authentication(std::string_view token)>;

struct ServerOptions {
    SchedulerConfig config;   // the cluster's settings (DIST-004)
    Authenticate authenticate;
    // One line of the scheduler's log (DIST-004), without the time.
    Scheduler::Log log;
    bool verbose = false;     // a line per job state change (DIST-004)
    // The scheduler's clock: the steady clock unless a test sets one.
    std::function<Clock::time_point()> now;
    // How often the core is ticked without messages: the rules of time
    // (lost workers, retention, the no-worker wait, held jobs) apply within
    // this much of when they are due.
    Clock::duration tick = std::chrono::milliseconds(100);
    // Trees of jobs' inputs and dependency artifacts, for fetch estimates.
    Scheduler::TreeSource trees;
};

// The largest message the scheduler sends or accepts (DIST-004).
inline constexpr int MaxMessageSize = 16 << 20;

class SchedulerServer {
public:
    explicit SchedulerServer(ServerOptions opts);
    ~SchedulerServer();
    SchedulerServer(const SchedulerServer&) = delete;
    SchedulerServer& operator=(const SchedulerServer&) = delete;

    // Also serves cluster, the Cluster service of jolt cluster serve
    // (DIST-008), on the next Serve. Without it, Cluster's calls end with
    // UNIMPLEMENTED.
    void SetCluster(gopp::ptr<pb::ClusterServer> cluster);

    // For the Cluster service: the caller of a call, from its token, as
    // Builds and Workers check theirs (SEC-001), or the UNAUTHENTICATED
    // error that ends it, logged; and the log line of a call refused as
    // permission denied.
    std::pair<Caller, gopp::error> Authenticate(const gopp::ptr<gopp::context::Context>& ctx, std::string_view method);
    void LogPermissionDenied(std::string_view method, const Caller& who, const std::string& why);

    // Serves Builds and Workers on lis, over TLS 1.3 only (SEC-001), with
    // the certificate of tls. Returns when the server stops: nil after
    // Stop.
    gopp::error Serve(gopp::ptr<gopp::net::Listener> lis, gopp::tls::Config tls);
    // Stops (DIST-004): accepts no more connections and ends every open
    // stream with UNAVAILABLE, without waiting for running jobs.
    void Stop();

    // Applies the rules of time now, as the periodic tick does.
    void Tick();
    // The registered workers and the clients with connected builds, for
    // jolt cluster ls (DIST-008).
    std::pair<std::vector<Scheduler::WorkerSummary>, std::vector<Scheduler::ClientSummary>> Summary();

    // Runs f on the core, under the server's lock: for tests.
    void WithCore(const std::function<void(Scheduler&)>& f);

    struct impl;

private:
    gopp::ptr<impl> impl_;
};

}  // namespace jolt::dist

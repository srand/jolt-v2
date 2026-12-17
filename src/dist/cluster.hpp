// A cluster set up with jolt cluster init (DIST-008): its directory, the
// certificate authority and server certificate in it, its join secrets and
// join strings, the renewal of the server certificate, and the client side
// of enrollment (jolt cluster join). jolt cluster serve is
// cluster_serve.hpp; the commands are cli/cluster.hpp.
//
// The cluster directory, mode 0700:
//
//   ca.pem                 the CA certificate (ECDSA P-256, 10 years)
//   ca.key                 its private key, PKCS #8, mode 0600
//   server.pem             the server certificate (1 year) and the CA's
//   server.key             its private key, mode 0600
//   scheduler.conf         DIST-004's, naming server.pem, server.key and scheduler.tokens
//   cache.conf             CACHE-003's, naming server.pem, server.key, cache.tokens and cache
//   scheduler.tokens       the scheduler's token store (SEC-001), mode 0600
//   cache.tokens           the shared cache's token store, mode 0600
//   cache/                 the shared cache's storage
//   join-secret-developer  the role's join secret, base64url, mode 0600
//   join-secret-ci
//   join-secret-worker
//   join-secret-inspect    (a cluster made before the inspect role gets it
//                          on its next init or serve)
//   advertise-addr         the advertise address, written last: a directory
//                          holds a cluster once it has this file
//
// The configuration files name the other files relative to the directory.
// The CA certificate and the server certificates start 1 hour before they
// are made, so that a client whose clock is a little behind accepts them.
#pragma once

#include "sec/join.hpp"
#include "sec/token.hpp"

#include <gopp/os.hpp>
#include <gopp/time.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dist {

inline constexpr std::string_view DefaultClusterDir = "/var/lib/jolt/cluster";
inline constexpr int DefaultClusterSchedulerPort = 9091;  // DIST-004
inline constexpr int DefaultClusterCachePort = 9090;      // CACHE-003

// The server certificate is renewed when fewer than this remain of it
// (DIST-008 rule 10).
inline constexpr std::chrono::hours RenewWithin{24 * 30};

// The files of a cluster directory.
struct ClusterFiles {
    std::string dir;
    std::string Path(std::string_view name) const;
    std::string CaCert() const { return Path("ca.pem"); }
    std::string CaKey() const { return Path("ca.key"); }
    std::string ServerCert() const { return Path("server.pem"); }
    std::string ServerKey() const { return Path("server.key"); }
    std::string SchedulerConf() const { return Path("scheduler.conf"); }
    std::string CacheConf() const { return Path("cache.conf"); }
    std::string SchedulerTokens() const { return Path("scheduler.tokens"); }
    std::string CacheTokens() const { return Path("cache.tokens"); }
    std::string Storage() const { return Path("cache"); }
    std::string Secret(sec::Role r) const;
    std::string Advertise() const { return Path("advertise-addr"); }
};

// What a cluster directory holds.
struct ClusterInfo {
    ClusterFiles files;
    std::string advertise;  // a host name or IP address
    int scheduler_port = DefaultClusterSchedulerPort;
    int cache_port = DefaultClusterCachePort;
    std::string ca_pem;
    std::array<std::uint8_t, 32> ca_hash{};  // SHA-256 of the CA certificate's DER

    std::string SchedulerUrl() const;  // https://<advertise>:<port>
    std::string CacheUrl() const;
    std::string SchedulerAddress() const;  // <advertise>:<port>
    std::string CacheAddress() const;
};

// Writes data to p at once, with mode: aside, then renamed over it. An
// error names p.
std::optional<std::string> WriteClusterFile(const std::string& p, std::string_view data, gopp::os::FileMode mode);

// Whether dir holds a cluster.
bool HoldsCluster(const std::string& dir);

// The cluster in dir, or an error naming dir: one that holds no cluster
// says to create one with jolt cluster init.
std::variant<ClusterInfo, std::string> LoadCluster(const std::string& dir);

// The roles of the join strings, in the order init prints them.
inline constexpr sec::Role JoinRoles[] = {sec::Role::developer, sec::Role::ci, sec::Role::worker, sec::Role::inspect};

// The machine's IP addresses.
std::vector<std::string> MachineAddresses();
// Those of addresses that may be the advertise address (DIST-008 rule 3):
// neither loopback nor link-local (fe80::/10, 169.254.0.0/16), which other
// machines can't reach without a zone, nor unspecified; in order, once each.
std::vector<std::string> AdvertiseCandidates(const std::vector<std::string>& addresses);

// Writes the join secret of each role the cluster has none of: a cluster
// made before the inspect role has no inspect join secret. An error names
// the file.
std::optional<std::string> EnsureJoinSecrets(const ClusterFiles& f);

struct ClusterInitOptions {
    std::string dir{DefaultClusterDir};
    std::optional<std::string> advertise_addr;  // --advertise-addr
    // --scheduler-port and --cache-port: DefaultClusterSchedulerPort and
    // DefaultClusterCachePort for a new cluster, an existing one's if unset.
    std::optional<int> scheduler_port;
    std::optional<int> cache_port;
    // Seams for tests: the machine's IP addresses (MachineAddresses), its
    // host name (os::Hostname) and the clock.
    std::function<std::vector<std::string>()> addresses;
    std::function<std::string()> hostname;
    std::function<gopp::time::Time()> now;
};

struct ClusterInitError {
    int code = 1;
    std::string message;
};

struct ClusterInitResult {
    ClusterInfo cluster;
    // What changed in an existing cluster (DIST-008 rule 5), each as "the
    // advertise address 10.0.0.6" or "the shared cache's port 9190"; empty
    // for a new cluster.
    std::vector<std::string> changed;
    bool readdressed = false;  // a new advertise address, with a new server certificate
};

// jolt cluster init's setup (DIST-008 rules 1 to 5), before it serves:
// creates the cluster in o.dir, or gives an existing one a new advertise
// address or ports: a new address issues a new server certificate and key
// from the cluster's CA, a new port is written to scheduler.conf or
// cache.conf, and everything else is kept. Exit code 2 for an advertise
// address it can't choose; 1 for a directory that holds a cluster already,
// with nothing to change, or can't be written, which leaves no partial
// cluster behind.
std::variant<ClusterInitResult, ClusterInitError> InitCluster(const ClusterInitOptions& o);

// The role's join string (DIST-008 rule 6), or an error naming the file.
std::variant<std::string, ClusterInitError> JoinStringOf(const ClusterInfo& c, sec::Role role);

// Replaces the role's join secret with a new one (jolt cluster
// join-string --rotate). An error names the file.
std::optional<std::string> RotateJoinSecret(const ClusterInfo& c, sec::Role role);

// The role whose join secret secret is, read from the files now, so that a
// rotation counts from the next enrollment; nothing for a secret the
// cluster doesn't hold. An error if a secret file can't be read.
std::variant<std::optional<sec::Role>, std::string> RoleOfJoinSecret(const ClusterFiles& f, std::string_view secret);

// Renews the server certificate if fewer than RenewWithin of it remain at
// now: a new one from the cluster's CA for the same names, valid 1 year,
// with a new ECDSA P-256 key, both written in place of the old ones, the
// key first, so that the servers' reload loads the new pair together once
// the certificate is there (DIST-008 rule 10).
struct Renewal {
    bool renewed = false;
    gopp::time::Time not_after;  // of the certificate in use now
    std::string error;           // why it couldn't be checked or renewed
};
Renewal RenewServerCertificate(const ClusterFiles& f, gopp::time::Time now);

// ---- jolt cluster join's side (DIST-008 rules 12 and 13)

struct Enrolled {
    std::string token;  // never printed or logged
    std::string token_id;
    sec::Role role = sec::Role::developer;
    std::string ca_pem;
};

// Connects to the join string's scheduler url with TLS 1.3, accepting the
// server only if its certificate chain verifies against the CA certificate
// it presents, whose SHA-256 is the join string's, and its certificate is
// valid for the url's host, without the OS's roots; then enrolls with the
// join secret and machine. Nothing is sent before the check passes. The
// error names the server and the reason, and never contains a secret.
std::variant<Enrolled, std::string> EnrollWith(const sec::JoinString& j, const std::string& machine,
                                               std::chrono::milliseconds timeout = std::chrono::seconds(30));

}  // namespace jolt::dist

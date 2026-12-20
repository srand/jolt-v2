// Tokens and token stores (SEC-001).
//
// A token is "jolt_" and 43 base64url characters: 256 bits from the OS's
// secure random source. The scheduler and the shared cache each keep their
// own token store, a file that holds only a hash of each token (BLAKE3,
// ADR-0009), with its id, role and creation time:
//
//   jolt-token-store 1
//   next 8
//   t-7 ci 1764363600 <64 hex: the token's hash>
//   t-3 developer 1764300000 <hash> revoked 1764360000
//   t-9 worker 1764400000 <hash> machine w1
//   t-10 inspect 1764400100 <hash> machine ops
//
// A token created by enrollment (DIST-008) records the name of the machine
// that enrolled it, after "machine", with any space, control character,
// non-ASCII byte and % as %XX. It is in both stores of a cluster, the
// scheduler's and the shared cache's, under the same id: the next one that
// neither store has used (EnrolledTokens).
//
// Ids are "t-<n>" and never reused. A revoked token stays in the store,
// marked revoked, so that a server can name it in its log when it refuses
// it (CACHE-003). The store is replaced at once on every change (written
// aside and renamed), so a server that rereads it never sees half of it,
// and concurrent jolt token commands are serialized with a lock on
// "<store>.lock". A server records when each token was last used in
// "<store>.last-use", which jolt token list reads.
//
// The server side is Verifier: it checks a token against the store,
// rereading the file whenever it changed, and gives the caller's identity.
// Each server decides what each role may do.
#pragma once

#include <gopp/sync.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace jolt::sec {

// inspect only lists the cluster (DIST-008 rule 19), and is created only by
// enrollment with the inspect join string.
enum class Role { developer, ci, worker, inspect };

// "developer", "ci", "worker" or "inspect".
std::string_view RoleName(Role r);
std::optional<Role> ParseRole(std::string_view s);

inline constexpr std::string_view TokenPrefix = "jolt_";
inline constexpr std::size_t TokenLength = 5 + 43;

// A new token from the OS's secure random source.
std::string NewToken();
// Whether s is a token: "jolt_" and the 43 base64url characters of exactly
// 256 bits (the last character's two low bits are zero).
bool IsToken(std::string_view s);

using Time = std::chrono::system_clock::time_point;

// A token as the store knows it: never the token itself.
struct TokenInfo {
    std::string id;  // "t-<n>"
    Role role = Role::developer;
    Time created{};
    std::optional<Time> last_use;  // as the server recorded it, if ever
    // The machine that enrolled it (DIST-008); none for jolt token's.
    std::optional<std::string> machine;
};

// An error of a token store operation, for the operator.
struct StoreError {
    std::string message;
};

template <class T>
using Result = std::variant<T, StoreError>;

// The operations of jolt token on the store in file. The file and its
// directory are created (mode 0600 and 0700) by the first change.
class TokenStore {
public:
    explicit TokenStore(std::string file) : file_(std::move(file)) {}

    const std::string& File() const { return file_; }

    // Creates an empty store, mode 0600, if the file doesn't exist.
    std::optional<StoreError> Init();

    struct Created {
        std::string token;  // shown once, never stored
        TokenInfo info;
    };
    // jolt token create --role <role>
    Result<Created> Create(Role role, Time now = std::chrono::system_clock::now());
    // jolt token import --role <role>: adds an existing token, so that one
    // token can be valid on both servers. A string that isn't a token, or a
    // token the store already holds, is an error.
    Result<TokenInfo> Import(Role role, std::string_view token, Time now = std::chrono::system_clock::now());
    // jolt token import --if-absent (SEC-001 rule 6), as the servers' pods
    // of Jolt's Helm chart run it at every start (DIST-010): as Import, but
    // a token the store already holds with role isn't an error and changes
    // nothing: held revoked, it stays revoked. Held with another role, it
    // is an error naming its id and both roles.
    struct Imported {
        TokenInfo info;        // as the store holds it now
        bool added = false;    // it wasn't in the store
        bool revoked = false;  // the store holds it revoked
    };
    Result<Imported> ImportIfAbsent(Role role, std::string_view token, Time now = std::chrono::system_clock::now());
    // jolt token list: every token that isn't revoked, by id.
    Result<std::vector<TokenInfo>> List() const;
    // jolt token revoke <id>. An unknown or already revoked id is an error.
    Result<TokenInfo> Revoke(std::string_view id, Time now = std::chrono::system_clock::now());

private:
    std::string file_;
};

// The tokens of a cluster set up with jolt cluster init (DIST-008, SEC-001
// rule 7): each is in both the scheduler's and the shared cache's store,
// under the same id and with the same hash, with the name of the machine
// that enrolled it. Changes lock the scheduler's store, then the cache's.
class EnrolledTokens {
public:
    EnrolledTokens(std::string scheduler_store, std::string cache_store)
        : scheduler_(std::move(scheduler_store)), cache_(std::move(cache_store)) {}

    // A new token of role for machine, in both stores, under the next id
    // that neither has used. If the second store can't be written, the
    // first is restored.
    Result<TokenStore::Created> Enroll(Role role, std::string_view machine, Time now = std::chrono::system_clock::now());
    // The enrolled tokens that aren't revoked, by id, with the later of
    // their last uses on either server. Tokens of jolt token aren't listed.
    Result<std::vector<TokenInfo>> List() const;
    // Revokes an enrolled token in both stores. An id that isn't an
    // enrolled token of both, or is already revoked, is an error.
    Result<TokenInfo> Revoke(std::string_view id, Time now = std::chrono::system_clock::now());

private:
    std::string scheduler_, cache_;
};

// Who made a request: the token's id and role.
struct Identity {
    std::string token_id;
    Role role = Role::developer;
};

// Why a token was refused; each is UNAUTHENTICATED (SEC-001).
enum class Refusal {
    missing,    // no token
    malformed,  // not a token
    unknown,    // not in the store
    revoked,    // in the store, revoked
};

// The message a server answers a refusal with. Never contains the token.
std::string_view RefusalMessage(Refusal r);

struct Refused {
    Refusal reason = Refusal::missing;
    std::optional<std::string> token_id;  // a revoked token's id, for the log
};

using Verified = std::variant<Identity, Refused>;

// A server's check of tokens against its token store. Safe from concurrent
// fibers. The store is reread whenever its file changed, so a token created,
// imported or revoked by jolt token counts from the next request on.
class Verifier {
public:
    struct Options {
        // For each load or reload of the store, and a store that can't be
        // read (then every token is refused until it can be). Never a token.
        std::function<void(const std::string&)> log;
        // The clock, for last use; system_clock::now if empty.
        std::function<Time()> now;
    };

    // A store whose file doesn't exist yet holds no tokens.
    Verifier(std::string store, Options options);
    explicit Verifier(std::string store) : Verifier(std::move(store), Options{}) {}
    ~Verifier();
    Verifier(const Verifier&) = delete;
    Verifier& operator=(const Verifier&) = delete;

    // Checks a token; records its use. The use is written to
    // <store>.last-use afterwards, by another fiber, so that a slow disk
    // doesn't hold up the request or the others.
    Verified Verify(std::string_view token);
    // Checks the values of a request's "authorization" metadata, which must
    // be exactly one "Bearer <token>" (ADR-0010).
    Verified VerifyAuthorization(const std::vector<std::string>& values);
    // Waits until the last uses recorded so far are written.
    void Flush();

private:
    struct UseWriter;
    struct Entry {
        std::string id;
        Role role;
        bool revoked;
    };
    void refresh();                         // under mu_
    void recordUse(const std::string& id);  // under mu_
    static void writeUses(const std::shared_ptr<UseWriter>& w);

    std::string store_;
    Options options_;
    gopp::sync::Mutex mu_;
    bool loaded_ = false;
    std::string failure_;  // why the store couldn't be read, when it was last tried
    std::optional<std::tuple<std::uintmax_t, std::int64_t, std::uint64_t>> stamp_;  // size, mtime ns, inode
    std::map<std::string, Entry> byHash_;  // hex hash -> entry
    std::map<std::string, Time> lastUse_;  // as recorded, and written to <store>.last-use
    std::shared_ptr<UseWriter> uses_;      // shared with the fiber that writes it
};

}  // namespace jolt::sec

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
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace jolt::sec {

enum class Role { developer, ci, worker };

// "developer", "ci" or "worker".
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
    explicit TokenStore(std::filesystem::path file) : file_(std::move(file)) {}

    const std::filesystem::path& File() const { return file_; }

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
    // jolt token list: every token that isn't revoked, by id.
    Result<std::vector<TokenInfo>> List() const;
    // jolt token revoke <id>. An unknown or already revoked id is an error.
    Result<TokenInfo> Revoke(std::string_view id, Time now = std::chrono::system_clock::now());

private:
    std::filesystem::path file_;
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
    Verifier(std::filesystem::path store, Options options);
    explicit Verifier(std::filesystem::path store) : Verifier(std::move(store), Options{}) {}
    ~Verifier();
    Verifier(const Verifier&) = delete;
    Verifier& operator=(const Verifier&) = delete;

    // Checks a token; records its use.
    Verified Verify(std::string_view token);
    // Checks the values of a request's "authorization" metadata, which must
    // be exactly one "Bearer <token>" (ADR-0010).
    Verified VerifyAuthorization(const std::vector<std::string>& values);

private:
    struct Entry {
        std::string id;
        Role role;
        bool revoked;
    };
    void refresh();                         // under mu_
    void recordUse(const std::string& id);  // under mu_

    std::filesystem::path store_;
    Options options_;
    gopp::sync::Mutex mu_;
    bool loaded_ = false;
    std::string failure_;  // why the store couldn't be read, when it was last tried
    std::optional<std::tuple<std::uintmax_t, std::int64_t, std::uint64_t>> stamp_;  // size, mtime ns, inode
    std::map<std::string, Entry> byHash_;  // hex hash -> entry
    std::map<std::string, Time> lastUse_;  // as last written to <store>.last-use
};

}  // namespace jolt::sec

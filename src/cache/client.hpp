// A client of the shared cache's gRPC services, Cache and ObjectStore
// (contracts/cache.proto, ADR-0010): over TLS 1.3 verified against the OS's
// roots and the workspace's ca, with a token sent only once the server's
// certificate has verified (SEC-001, SEC-INV-001), and each call bounded by
// CACHE-002's timeout: no answer, or for a stream no message, within it.
//
// It knows nothing of a build: jolt build (CACHE-002), workers (DIST-002)
// and remote builds (DIST-003) all call it. What an error means for the
// caller (unreachable, a refused token, a failed upload) is FailureOf.
//
//     auto c = cache::Client::Dial({.url = url, .ca_pem = ca, .token = token});   // or an error
//     auto hits = c->Lookup(build, {{fp}});                                         // or a CallError
//     c->UploadArtifact(build, fp, dir, files, output);
//     c->DownloadArtifact(fp, dir);
#pragma once

#include "cache/local.hpp"
#include "cache/shared_store.hpp"
#include "ident/fingerprint.hpp"
#include "ident/hash.hpp"

#include <gopp/context.hpp>
#include <gopp/grpc.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cache {

// A new build id: 16 random bytes from the OS's secure random source.
BuildId NewBuildId();

// A call's outcome: OK, or the status code and message the server or the
// transport gave.
struct CallError {
    gopp::grpc::codes::Code code = gopp::grpc::codes::OK;
    std::string message;
    bool ok() const { return code == gopp::grpc::codes::OK; }
    explicit operator bool() const { return !ok(); }
    // "UNAVAILABLE: <message>"
    std::string String() const;
};

// What an error means for a client (CACHE-002, contracts/cache.proto).
enum class Failure {
    none,
    // No connection, a TLS handshake or certificate that failed, no answer
    // in time, or a server error: UNAVAILABLE, INTERNAL, UNKNOWN, DATA_LOSS
    // or DEADLINE_EXCEEDED.
    unreachable,
    // UNAUTHENTICATED, or PERMISSION_DENIED on a read: unreachable, with a
    // warning that the token was refused.
    token_refused,
    // Anything else, such as NOT_FOUND, RESOURCE_EXHAUSTED or
    // PERMISSION_DENIED on a write: that call fails, and the cache stays
    // reachable.
    failed,
};
Failure FailureOf(const CallError& e, bool write);

struct ClientOptions {
    std::string url;     // https://<host>[:<port>], port 443 if none
    std::string ca_pem;  // certificates trusted besides the OS's roots (SEC-001)
    std::string token;   // jolt_...; never logged or shown
    // A unary call fails as DEADLINE_EXCEEDED without an answer within it,
    // and a streamed upload or download without a message (CACHE-002).
    std::chrono::milliseconds timeout{10000};
};

class Client {
public:
    template <class T>
    using Result = std::variant<T, CallError>;

    // A client of the cache at options.url, which connects on its first
    // call. An error if the url isn't https or the ca holds no certificate.
    static std::variant<std::unique_ptr<Client>, std::string> Dial(const ClientOptions& options);
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    const std::string& Url() const { return url_; }

    // ---- Cache. Each takes as many entries as given, in batches the
    // contract allows.
    // A call given ctx ends as CANCELLED at once when ctx is done, as when
    // the build stops (ENGINE-003 rule 14).
    Result<std::vector<bool>> Lookup(const BuildId& build, const std::vector<LookupEntry>& entries, gopp::ptr<gopp::context::Context> ctx = nullptr);
    CallError RenewHolds(const BuildId& build);
    CallError ReleaseHolds(const BuildId& build, const std::vector<Digest>& fingerprints, bool all);
    Result<SharedArtifact> GetArtifact(const Digest& fingerprint, gopp::ptr<gopp::context::Context> ctx = nullptr);  // NOT_FOUND if not held
    // write. Whether the cache already held it.
    Result<bool> PutArtifact(const Digest& fingerprint, const std::vector<FileEntry>& files, std::optional<OutputRef> output);
    Result<std::vector<SharedIncludeRecord>> GetIncludeRecords(const Digest& base);
    // write.
    CallError AddIncludeRecords(const std::vector<NewIncludeRecord>& records);
    // The records of those of the named Nix store paths the cache holds,
    // sorted by name (DIST-005).
    Result<std::vector<NixPathRecord>> GetNixPaths(const std::vector<std::string>& names);
    // write. Adds Nix store paths whose NARs are already objects of the
    // store (DIST-005).
    CallError PutNixPaths(const std::vector<NixPathRecord>& paths);
    // write. Adds the part of a session artifact that the job produced,
    // whose files' objects are already in the store (ENGINE-016).
    CallError PutSessionArtifact(const SessionKey& key, const std::string& job, const std::vector<FileEntry>& files);
    // Every part of a session artifact so far, sorted by path; NOT_FOUND if
    // none was uploaded or it was dropped (ENGINE-016).
    Result<std::vector<FileEntry>> GetSessionArtifact(const SessionKey& key, gopp::ptr<gopp::context::Context> ctx = nullptr);

    // ---- ObjectStore
    Result<std::vector<Digest>> FindMissing(const BuildId& build, const std::vector<Digest>& digests);
    CallError PutObjects(const BuildId& build, const std::vector<Object>& objects);
    // Streams a large file object: read gives its next chunk of at most
    // 1 MiB, empty at the end, or an error (which ends the upload as
    // CANCELLED). Whether the store already held it.
    Result<bool> WriteObject(const BuildId& build, const Digest& digest, std::uint64_t size,
                             const std::function<std::variant<std::string, std::string>()>& read);
    struct GotObjects {
        std::vector<Object> objects;
        std::vector<Digest> missing;
    };
    Result<GotObjects> GetObjects(const std::vector<Digest>& digests, gopp::ptr<gopp::context::Context> ctx = nullptr);
    // Streams one object to sink, chunk by chunk; NOT_FOUND if not held.
    CallError ReadObject(const Digest& digest, const std::function<void(std::string_view)>& sink, gopp::ptr<gopp::context::Context> ctx = nullptr);

    // ---- Artifacts as a whole

    // Uploads an artifact (CACHE-002): puts the files in dir (each at its
    // path) and the output that the store lacks, then publishes the
    // manifest. Files of at most 1 MiB go in batches, larger ones are
    // streamed. A manifest refused because an object went missing meanwhile
    // (FAILED_PRECONDITION) is published again once, after pushing what is
    // missing then.
    CallError UploadArtifact(const BuildId& build, const Digest& fingerprint, const std::string& dir,
                             const std::vector<FileEntry>& files, const std::string& output);

    // Downloads an artifact into dir, each file at its path with its
    // executable flag and checked against its hash. NOT_FOUND if the cache
    // doesn't hold it, or no longer holds one of its objects; DATA_LOSS if
    // an object doesn't match its hash.
    struct Downloaded {
        SharedArtifact manifest;
        std::string output;
    };
    // Each of its calls ends at once when ctx is done.
    Result<Downloaded> DownloadArtifact(const Digest& fingerprint, const std::string& dir, gopp::ptr<gopp::context::Context> ctx = nullptr);

    // Uploads the part of a session artifact a job produced (ENGINE-016
    // rule 5): puts the files in dir (each at its path) that the store
    // lacks, then adds them with PutSessionArtifact; with none, adds an
    // empty part. Retried once as UploadArtifact is.
    CallError UploadSessionArtifact(const BuildId& build, const SessionKey& key, const std::string& job, const std::string& dir,
                                    const std::vector<FileEntry>& files);
    // Downloads files, entries of a session artifact (GetSessionArtifact),
    // into dir as DownloadArtifact does (ENGINE-016 rule 5).
    CallError DownloadFiles(const std::vector<FileEntry>& files, const std::string& dir, gopp::ptr<gopp::context::Context> ctx = nullptr);

    struct Impl;

private:
    Client() = default;
    // Puts the objects of files in dir, and output, that the store lacks
    // (UploadArtifact).
    CallError pushObjects(const BuildId& build, const std::string& dir, const std::vector<FileEntry>& files, const std::string& output);
    // Writes the files of manifest into dir, and reads its output
    // (DownloadArtifact).
    Result<Downloaded> downloadInto(Downloaded d, const std::string& dir, gopp::ptr<gopp::context::Context> ctx);
    std::string url_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jolt::cache

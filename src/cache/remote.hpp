// How a client or worker uses the shared cache during a build (CACHE-002,
// ENGINE-004): lookups that download hits into the local cache, holds
// renewed every 30 s and released, uploads in the background with write
// access, and what happens when the cache is unreachable: lookups miss,
// nothing is uploaded or held, one warning per build, a new try after
// 30 s, and never a failed job or build.
//
// It knows nothing of the build engine beyond the local cache: jolt build
// uses it, and a worker (DIST-002) can.
//
//     auto shared = cache::SharedCache::Open(options);  // never fails: problems are warnings
//     if (shared->Fetch(fp, "lib/compile")) ...         // a hit, now in the local cache
//     shared->Upload("lib/compile", fp);                // in the background
//     shared->Finish();                                 // waits for uploads, releases holds
#pragma once

#include "cache/client.hpp"
#include "cache/local.hpp"
#include "util/clock.hpp"

#include <gopp/chan.hpp>
#include <gopp/context.hpp>
#include <gopp/sync.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace jolt::cache {

struct SharedCacheOptions {
    std::string url;  // https://..., from jolt.workspace (DSL-011)
    std::string ca_pem;  // the workspace's ca, if any (SEC-001)
    // The token; none if none is configured (SEC-001: no JOLT_TOKEN and no
    // token file). Never printed.
    std::optional<std::string> token;
    // Why the cache can't be used at all in this build, such as a token
    // file others can read or a ca that can't be read; printed as the
    // build's warning when the cache is first needed.
    std::optional<std::string> problem;
    LocalCache* local = nullptr;
    // One line for the user, ending with "\n": warnings, and that the cache
    // is reachable again (ENGINE-006). Called from any fiber.
    std::function<void(const std::string&)> print;
    // Starts the download of an artifact a lookup hit, or an upload, which
    // the client reports as its own work (ENGINE-006 rule 23): its kind,
    // "download" or "upload", and the job whose artifact it is. The returned
    // function ends it once, with whether it moved the artifact and, if it
    // failed, its error, or that it was cancelled, as a download when the
    // build stops (ENGINE-003 rule 14). Nothing is reported if unset.
    std::function<std::function<void(bool moved, const std::string* error, bool cancelled)>(std::string kind, std::string job)> work;
    // CACHE-002's timeout and retry delay, and domain/README.md's renewal
    // interval of holds; shorter in tests.
    std::chrono::milliseconds timeout{10000};
    std::chrono::milliseconds retry{30000};
    std::chrono::milliseconds renew{30000};
};

class SharedCache {
public:
    static std::unique_ptr<SharedCache> Open(SharedCacheOptions options);
    ~SharedCache();
    SharedCache(const SharedCache&) = delete;
    SharedCache& operator=(const SharedCache&) = delete;

    const std::string& Url() const { return options_.url; }
    const BuildId& Build() const { return build_; }

    // The lookup of a job's artifact that the local cache missed
    // (ENGINE-004): whether the shared cache holds it, in which case it is
    // downloaded into the local cache, under its hold, which is then
    // released. A miss if the cache is unreachable, doesn't hold it, or the
    // download fails; a download that fails for another reason than
    // unreachability is logged through debug. job names the download
    // (SharedCacheOptions::work).
    //
    // When ctx is done, as when the build stops (ENGINE-003 rule 14), the
    // lookup or download ends at once as a miss, its download reported as
    // cancelled, and nothing of the artifact is kept.
    bool Fetch(const Digest& fingerprint, const std::string& job, gopp::ptr<gopp::context::Context> ctx = nullptr);

    // With --remote (DIST-001): looks up the artifact under the build id,
    // which holds it in the shared cache until the build ends, and
    // downloads it into the local cache if it isn't there yet. The digest
    // of its tree in the shared cache (DIST-003) if the shared cache holds
    // it and the download succeeded; nothing for a miss, an unreachable
    // cache or a failed download. An artifact only the local cache holds is
    // a miss. job names the download, as for Fetch.
    std::optional<Digest> Hold(const Digest& fingerprint, const std::string& job);

    // Keeps renewing the build's holds until Finish, even before a lookup
    // has hit: with --remote, they also protect the workspace objects the
    // build pushed (DIST-001, contracts/cache.proto ObjectStore).
    void KeepHolds();

    // The client of the shared cache, or nothing if it can't be used (no
    // token, or a problem): for the push of a remote build (DIST-003).
    Client* client() { return client_.get(); }

    // Whether the token may write (CACHE-002), asked once: a ci or worker
    // token, as the Nix store paths of a remote build need (DIST-005).
    bool MayWrite();

    // Uploads the artifact of a job that ran and succeeded, from the local
    // cache, in the background (CACHE-002), if the token may write and the
    // cache is reachable. A failed upload prints a warning naming the job
    // and the reason.
    void Upload(const std::string& job, const Digest& fingerprint);

    // Waits for the upload of the artifact of fingerprint that Upload
    // started, if it did (DIST-006): nothing if it succeeded or none was
    // started, else why it failed, including an upload Upload didn't try
    // (no token that may write, or the build has ended).
    std::optional<std::string> WaitUploaded(const Digest& fingerprint);

    // The include records of a compile's base fingerprint (IDENT-002), the
    // most recently added or matched first; none while unreachable.
    std::vector<SharedIncludeRecord> IncludeRecords(const Digest& base);
    // That a compile's fingerprint came from this include record, which
    // its lookup then names so that it counts as matched (IDENT-002).
    void Matched(const Digest& fingerprint, const Digest& base, const Digest& record_id);
    // Uploads the include record of a compile that ran and succeeded, in
    // the background, as Upload does an artifact.
    void UploadIncludeRecord(const std::string& job, const Digest& base, std::vector<ident::ReadHeader> headers);

    // Waits for the uploads, releases every hold of the build and stops
    // renewing them. Called once, when the build ends.
    void Finish();

    // An interrupt (ENGINE-003): Finish stops waiting for the uploads, and
    // those that haven't finished are dropped (CACHE-002); no upload starts
    // from now on.
    void Drop();

    // Lines for the build's debug level: each lookup's result.
    std::function<void(const std::string&)> debug;

private:
    explicit SharedCache(SharedCacheOptions options) : options_(std::move(options)) {}

    // Whether a call may be tried now: the cache isn't marked unreachable,
    // or was marked more than retry ago. Prints the build's warning for a
    // problem or a missing token the first time.
    bool available();
    // After a call: marks the cache unreachable (with the build's one
    // warning) or reachable again (with its line). Whether the call failed
    // because the cache is unreachable or refused the token.
    bool record(const CallError& e, bool write);
    // Uploads an artifact; why it failed, if it did.
    std::optional<std::string> upload(const std::string& job, const Digest& fingerprint);
    void warn(const std::string& text);
    std::string scratch();
    // Starts reporting a download or upload; the result ends it, if not empty.
    std::function<void(bool, const std::string*, bool)> work(std::string kind, const std::string& job) {
        return options_.work ? options_.work(std::move(kind), job) : nullptr;
    }
    // Downloads a hit's artifact into the local cache, reported as download
    // <job>: its manifest's root, or nothing if that failed.
    std::optional<Digest> download(const Digest& fingerprint, const std::string& job, const char* hit,
                                   gopp::ptr<gopp::context::Context> ctx = nullptr);

    SharedCacheOptions options_;
    BuildId build_{};
    std::unique_ptr<Client> client_;

    gopp::sync::Mutex mu_;
    std::optional<util::SteadyClock::time_point> unreachable_since_;
    bool warned_ = false;
    std::optional<bool> may_write_;
    gopp::sync::Mutex probe_mu_;
    bool held_ = false;  // a lookup has hit: holds to release at the end
    std::map<Digest, std::shared_ptr<gopp::sync::Mutex>> fetching_;
    std::map<Digest, IncludeMatch> matched_;  // by the fingerprint it gave

    // Shared with the fiber that waits for them in Finish, which an
    // interrupt may leave behind (Drop).
    std::shared_ptr<gopp::sync::WaitGroup> uploads_ = std::make_shared<gopp::sync::WaitGroup>();
    gopp::chan<bool> dropped_ = gopp::make_chan<bool>();  // closed by Drop
    bool drop_ = false;
    // Each artifact Upload was asked for, by fingerprint: done once its
    // upload has finished, with why it failed (DIST-006).
    struct UploadState {
        gopp::sync::WaitGroup done;
        std::optional<std::string> error;
    };
    std::map<Digest, std::shared_ptr<UploadState>> uploaded_;
    std::shared_ptr<std::atomic<bool>> stop_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<gopp::sync::WaitGroup> renewer_ = std::make_shared<gopp::sync::WaitGroup>();
    bool finished_ = false;
};

}  // namespace jolt::cache

// The shared cache's storage (CACHE-002, CACHE-003): the server side of the
// Cache and ObjectStore services of contracts/cache.proto, without the
// network. One SharedStore owns one storage directory:
//
//   objects/<2 hex>/<hex>      a file object, named by its BLAKE3 digest
//   objects/<2 hex>/<hex>.t    a tree object (DIST-003)
//   artifacts/<2 hex>/<hex>    an artifact's manifest, by fingerprint
//   includes/<2 hex>/<hex>     the include records of a base fingerprint
//   nix/<2 hex>/<hex>          a Nix store path's record, by the BLAKE3 of its
//                              name (DIST-005); its NAR is a file object
//   holds/<hex>                a build's holds and object protection, a log
//   tmp/                       uploads in progress, removed at startup
//
// Each file's modification time is when it was last used, for eviction.
// Every call is safe from concurrent fibers; each method maps onto one RPC
// of the contract, and its errors onto the contract's status codes.
#pragma once

#include "cache/local.hpp"
#include "dist/tree.hpp"
#include "ident/fingerprint.hpp"
#include "ident/hash.hpp"

#include <gopp/sync.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::cache {

using ident::Digest;
// A build's id: 16 random bytes chosen by the client (contracts/cache.proto).
using BuildId = std::array<std::uint8_t, 16>;

// The contract's status codes that the storage answers with; OK is no error.
enum class ErrorCode {
    invalid_argument,     // INVALID_ARGUMENT
    failed_precondition,  // FAILED_PRECONDITION
    not_found,            // NOT_FOUND
    resource_exhausted,   // RESOURCE_EXHAUSTED
    internal,             // INTERNAL
};

struct StoreError {
    ErrorCode code;
    std::string message;
};

using Status = std::optional<StoreError>;  // nothing on success
template <class T>
using Result = std::variant<T, StoreError>;

// The contract's limits on requests (contracts/cache.proto); a request over
// one is INVALID_ARGUMENT.
inline constexpr std::size_t MaxLookupEntries = 1024;
inline constexpr std::size_t MaxFindMissingDigests = 4096;
inline constexpr std::size_t MaxAddIncludeRecords = 1024;
inline constexpr std::uint64_t MaxBatchContent = 3u << 20;  // PutObjects, GetObjects
inline constexpr std::size_t MaxChunk = 1u << 20;           // WriteObject, ReadObject
inline constexpr std::size_t MaxSharedIncludeRecords = 16;   // per base fingerprint (IDENT-002)
// "No message is larger than 4 MiB, gRPC's default limit"; clients batch
// below it, with this much left for a request's other fields.
inline constexpr std::size_t MaxMessage = 4u << 20;
inline constexpr std::size_t MessageReserve = 1024;
// What an object adds to a PutObjects or GetObjects message besides its
// content, at most: its digest, kind and the framing of both.
inline constexpr std::size_t ObjectFraming = 48;
// Whether objects of content bytes in total fit in one PutObjects or
// GetObjects: at most MaxBatchContent of content, and the message below
// MaxMessage.
inline bool BatchFits(std::uint64_t content, std::size_t objects) {
    return content <= MaxBatchContent && content + objects * ObjectFraming <= MaxMessage - MessageReserve;
}

// The raw bytes of a digest or fingerprint (32) or build id (16), as the
// contract carries them; nothing if the length is wrong (INVALID_ARGUMENT).
std::optional<Digest> DigestFromBytes(std::string_view bytes);
std::optional<BuildId> BuildIdFromBytes(std::string_view bytes);

// The default size limit: 80% of the file system that holds dir (CACHE-002).
std::uint64_t DefaultSharedLimit(const std::string& dir);
// The same rule for a file system of total bytes.
std::uint64_t SharedLimitFor(std::uint64_t total);
// The default minimum of free space for a file system of total bytes: 10%
// of it (CACHE-002 rule 15).
std::uint64_t SharedMinFreeFor(std::uint64_t total);
// The size in bytes of the file system that holds dir, or of the nearest
// directory of dir's that exists; nothing if it can't be queried.
std::optional<std::uint64_t> FileSystemSize(const std::string& dir);

enum class ObjectKind { file = 1, tree = 2 };

struct Object {
    Digest digest{};
    ObjectKind kind = ObjectKind::file;
    std::string content;
};

// An artifact's output object (ENGINE-006); none when output_size is 0.
struct OutputRef {
    Digest digest{};
    std::uint64_t size = 0;
};

struct SharedArtifact {
    Digest fingerprint{};
    std::vector<FileEntry> files;  // sorted by path
    Digest root{};                 // its tree object, which the store built
    std::optional<OutputRef> output;
};

struct IncludeMatch {
    Digest base{};
    Digest record_id{};
};

struct LookupEntry {
    Digest fingerprint{};
    std::optional<IncludeMatch> include_match;
};

struct SharedIncludeRecord {
    Digest id{};
    std::vector<ident::ReadHeader> headers;  // sorted by path
};

struct NewIncludeRecord {
    Digest base{};
    std::vector<ident::ReadHeader> headers;
};

// An include record's id: the BLAKE3 of its headers, sorted by path, in the
// encoding of IDENT-001 (a list of path and hash pairs).
Digest IncludeRecordId(const std::vector<ident::ReadHeader>& sorted_headers);

// At most this many store paths in GetNixPaths and PutNixPaths
// (contracts/cache.proto).
inline constexpr std::size_t MaxNixPaths = 1024;

// A Nix store path in the shared cache (contracts/cache.proto NixPath,
// DIST-005): its NAR is a file object of the object store.
struct NixPathRecord {
    std::string name;      // such as 9w3fk2-cmake-3.30.5
    Digest nar_object{};   // BLAKE3 digest of the NAR
    std::string nar_hash;  // as Nix writes it: sha256:<nix base32>
    std::uint64_t nar_size = 0;
    std::vector<std::string> references;  // names of the store paths it references, sorted
    bool operator==(const NixPathRecord&) const = default;
};

// Whether name is a store path's name: 32 characters of Nix's base-32, a
// dash, and a name of letters, digits and +-._?=.
bool ValidStorePathName(std::string_view name);

// A session artifact's key (contracts/cache.proto SessionArtifactKey,
// ENGINE-016): the build, the task instance and the artifact's name.
struct SessionKey {
    BuildId build{};
    std::string task_instance;
    std::string artifact;
    auto operator<=>(const SessionKey&) const = default;
};

// How long the shared cache keeps a build's session artifacts at most,
// from their first upload (ENGINE-016 rule 6).
inline constexpr std::chrono::hours SessionArtifactLifetime{24};

struct EvictionReport {
    std::size_t artifacts = 0;
    std::size_t include_records = 0;  // base fingerprints whose records were evicted
    std::size_t nix_paths = 0;        // Nix store paths (DIST-005)
    std::size_t objects = 0;
    std::uint64_t bytes = 0;
};

struct SharedStoreOptions {
    // The size limit in bytes; DefaultSharedLimit of the directory if none.
    std::optional<std::uint64_t> limit;
    // How long a hold or an object's protection lasts unrenewed (CACHE-003,
    // domain/README.md).
    std::chrono::seconds hold_expiry = HoldExpiry;
    // The clock; std::chrono::system_clock::now if empty.
    std::function<std::chrono::system_clock::time_point()> now;
    // The minimum of free space to keep on the storage's file system, in
    // bytes; SharedMinFreeFor its size if none (CACHE-002 rule 15). 0 keeps
    // none.
    std::optional<std::uint64_t> min_free;
    // Free bytes on the storage's file system; statvfs if empty.
    std::function<std::optional<std::uint64_t>()> free_space;
    // The size in bytes of the storage's file system, for the default size
    // limit and minimum free space; FileSystemSize if empty.
    std::function<std::optional<std::uint64_t>()> fs_size;
    // Called after each eviction run that evicted something, for the log.
    std::function<void(const EvictionReport&)> on_evict;
};

class SharedStore;

// A streamed write of one large file object (WriteObject). The object is
// written aside and stored only by Finish, once its size and digest match;
// a writer destroyed before then stores nothing.
class ObjectWriter {
public:
    ~ObjectWriter();
    ObjectWriter(const ObjectWriter&) = delete;
    ObjectWriter& operator=(const ObjectWriter&) = delete;

    // The store already holds the object: the caller may answer at once,
    // and Write and Finish do nothing.
    bool AlreadyPresent() const { return present_; }
    // The next chunk, at most MaxChunk bytes. INVALID_ARGUMENT past the
    // declared size.
    Status Write(std::string_view chunk);
    // Checks the size and digest and stores the object. Whether it was
    // already present.
    Result<bool> Finish();

private:
    friend class SharedStore;
    ObjectWriter(SharedStore& store, BuildId build, Digest digest, std::uint64_t size, bool present, int fd,
                 std::string tmp);
    void abort();

    SharedStore& store_;
    BuildId build_;
    Digest digest_;
    std::uint64_t size_;
    bool present_;
    int fd_;
    std::string tmp_;
    std::uint64_t written_ = 0;
    std::unique_ptr<ident::Hasher> hasher_;
    bool done_ = false;
};

// A streamed read of one object (ReadObject), whose content was checked
// against its digest before the first chunk.
class ObjectReader {
public:
    ~ObjectReader();
    ObjectReader(const ObjectReader&) = delete;
    ObjectReader& operator=(const ObjectReader&) = delete;

    std::uint64_t Size() const { return size_; }
    // The next chunk of at most max bytes; empty at the end.
    Result<std::string> Next(std::size_t max = MaxChunk);

private:
    friend class SharedStore;
    ObjectReader(int fd, std::uint64_t size) : fd_(fd), size_(size) {}
    int fd_;
    std::uint64_t size_;
    std::uint64_t offset_ = 0;
};

class SharedStore {
public:
    // Opens the storage in dir, creating it (mode 0700) if needed; removes
    // partial uploads left by an earlier run, expired holds, and anything
    // an interrupted run left incomplete (CACHE-003). One process at a time.
    static Result<std::unique_ptr<SharedStore>> Open(const std::string& dir, SharedStoreOptions options = {});
    ~SharedStore();
    SharedStore(const SharedStore&) = delete;
    SharedStore& operator=(const SharedStore&) = delete;

    const std::string& Dir() const { return dir_; }
    std::uint64_t Limit() const { return limit_; }
    std::uint64_t MinFree() const { return minFree_; }
    std::uint64_t Size() const;  // bytes of objects, manifests and include records

    // ------------------------------------------------------------- Cache

    // Whether it holds each fingerprint's artifact, in order. A hit takes a
    // hold for build and is a use; a matched include record is a use and
    // moves first among its base's records (IDENT-002).
    Result<std::vector<bool>> Lookup(const BuildId& build, const std::vector<LookupEntry>& entries);
    // Renews every hold and object protection of build.
    Status RenewHolds(const BuildId& build);
    // Releases these holds of build, or all of its holds and object
    // protection.
    Status ReleaseHolds(const BuildId& build, const std::vector<Digest>& fingerprints, bool all);
    // The artifact's manifest; a use. NOT_FOUND if it isn't held.
    Result<SharedArtifact> GetArtifact(const Digest& fingerprint);
    // Publishes an artifact whose files and output are in the store, with
    // the tree objects it builds from files, visible in one step. Whether
    // the fingerprint was already held, which changes nothing
    // (CACHE-INV-003).
    Result<bool> PutArtifact(const Digest& fingerprint, std::vector<FileEntry> files, std::optional<OutputRef> output);
    // The include records of a base fingerprint, the most recently added
    // or matched first. A use.
    Result<std::vector<SharedIncludeRecord>> GetIncludeRecords(const Digest& base);
    // Adds records, each first under its base; an equal one moves first,
    // and more than MaxSharedIncludeRecords drops the last.
    Status AddIncludeRecords(const std::vector<NewIncludeRecord>& records);
    // The records of those of the named Nix store paths it holds, sorted by
    // name; each is a use (DIST-005).
    Result<std::vector<NixPathRecord>> GetNixPaths(const std::vector<std::string>& names);
    // Adds Nix store paths whose NARs are file objects of the store, all or
    // none: INVALID_ARGUMENT if a record is malformed, or a NAR object is
    // missing or its digest, size or NAR hash differs from the record.
    // One it already holds is a use and is kept as it is (DIST-005).
    Status PutNixPaths(std::vector<NixPathRecord> paths);
    // Adds the part of a session artifact that one job produced, whose
    // files' objects are in the store, to the session artifact of key
    // (ENGINE-016): INVALID_ARGUMENT for an empty task instance or name, a
    // path that isn't valid or that the artifact has already, from this or
    // an earlier part; FAILED_PRECONDITION for a file whose object isn't
    // stored. Never under a fingerprint, never looked up. Kept until the
    // build's holds are all released, and at most SessionArtifactLifetime
    // after its first part; its files count against the size as an
    // artifact's do.
    Status PutSessionArtifact(const SessionKey& key, std::vector<FileEntry> files);
    // Every part of the session artifact of key so far, sorted by path.
    // NOT_FOUND if none was uploaded, or it was dropped.
    Result<std::vector<FileEntry>> GetSessionArtifact(const SessionKey& key);

    // ------------------------------------------------------- ObjectStore

    // The digests it doesn't hold, in order. Found objects are protected
    // for build and count as used.
    Result<std::vector<Digest>> FindMissing(const BuildId& build, const std::vector<Digest>& digests);
    // Stores small objects, all or none: INVALID_ARGUMENT for one whose
    // content doesn't match its digest or a tree object that isn't valid,
    // FAILED_PRECONDITION for a tree object with an entry neither stored nor
    // in the batch. Protected for build.
    Status PutObjects(const BuildId& build, const std::vector<Object>& objects);
    // Starts a streamed write of a file object of size bytes.
    Result<std::unique_ptr<ObjectWriter>> WriteObject(const BuildId& build, const Digest& digest, std::uint64_t size);

    struct GetObjectsResult {
        std::vector<Object> objects;
        std::vector<Digest> missing;
    };
    // The contents of small objects; the ones it doesn't hold, or whose
    // content no longer matches its digest, are missing.
    Result<GetObjectsResult> GetObjects(const std::vector<Digest>& digests);
    // Starts a streamed read of one object. NOT_FOUND if it isn't held, or
    // its content no longer matches its digest.
    Result<std::unique_ptr<ObjectReader>> ReadObject(const Digest& digest);

    // ------------------------------------------------------- Maintenance

    // Evicts the least recently used unheld artifacts, include records and
    // unreferenced, unprotected objects until it is within its limit and
    // its file system has at least the minimum of free space again, or
    // nothing unheld is left (CACHE-002 rules 10 and 15). The server runs
    // it at least once a minute.
    EvictionReport EvictToLimit();

private:
    friend class ObjectWriter;
    using Time = std::chrono::system_clock::time_point;

    struct ObjectInfo {
        ObjectKind kind = ObjectKind::file;
        std::uint64_t size = 0;
        Time used{};
        std::vector<Digest> children;   // a tree object's entries, without duplicates
        std::vector<Digest> parents;    // tree objects that list it
        std::vector<Digest> artifacts;  // artifacts whose root or output it is
        std::vector<Digest> nix_paths;  // Nix store paths whose NAR it is, by nixKey
        std::size_t sessions = 0;       // files of session artifacts that it is (ENGINE-016)
        std::map<BuildId, Time> protected_by;
        std::size_t refs() const { return parents.size() + artifacts.size() + nix_paths.size() + sessions; }
    };
    struct NixInfo {
        std::string name;
        Digest nar{};
        std::uint64_t bytes = 0;  // of the record
        Time used{};
    };
    struct ArtifactInfo {
        Digest root{};
        std::optional<Digest> output;
        std::uint64_t bytes = 0;  // of the manifest
        Time used{};
        std::map<BuildId, Time> held_by;
    };
    struct IncludeInfo {
        std::uint64_t bytes = 0;
        Time used{};
    };
    // A session artifact (ENGINE-016), kept in memory: a restart drops it.
    struct SessionInfo {
        std::map<std::string, FileEntry> files;  // by path
        Time uploaded{};                         // its first part
        std::uint64_t bytes = 0;                 // of its record, counted in size_
    };
    struct BuildHolds {
        std::set<Digest> artifacts;
        std::set<Digest> objects;
    };

    SharedStore(std::string dir, SharedStoreOptions options, int lock_fd);

    Status load();
    Time now() const { return now_(); }
    bool live(Time t) const { return now() - t < options_.hold_expiry; }

    std::string objectPath(const Digest& d, ObjectKind kind) const;
    std::string artifactPath(const Digest& fp) const;
    std::string includePath(const Digest& base) const;
    static Digest nixKey(std::string_view name);
    std::string nixPath(const Digest& key) const;
    void removeNixPath(const Digest& key, std::vector<Digest>* orphaned);
    std::string holdsPath(const BuildId& b) const;
    std::string tmpPath() const;

    // Under mu_.
    bool held(const ArtifactInfo& a) const;
    bool protectedObject(const ObjectInfo& o) const;
    void touch(const std::string& p, Time t);
    void useObject(const Digest& d, ObjectInfo& o);
    void protect(const BuildId& b, const Digest& d, ObjectInfo& o);
    void appendHolds(const BuildId& b, const std::string& lines);
    using Children = std::vector<std::pair<Digest, ObjectKind>>;  // ObjectKind::tree: must be a tree object
    void addObject(const Digest& d, ObjectKind kind, std::uint64_t size, Time used, const Children& children);
    void removeObject(const Digest& d, std::vector<Digest>* orphaned);
    void removeArtifact(const Digest& fp, std::vector<Digest>* orphaned);
    void removeIncludes(const Digest& base);
    // Drops a session artifact, or every one of build, or those older than
    // SessionArtifactLifetime (ENGINE-016 rule 6).
    void removeSession(std::map<SessionKey, SessionInfo>::iterator it);
    void dropSessions(const BuildId& build);
    void pruneSessions();
    void dropCorrupt(const Digest& d);
    void pruneExpired();
    bool holdsChild(const Digest& d, ObjectKind kind) const;
    Status ensureRoom(std::uint64_t bytes, const std::set<Digest>& keep);
    // Evicts until the free space is at least want, or nothing unheld is
    // left; the free space then, nothing if it can't be queried.
    std::optional<std::uint64_t> evictForFree(std::uint64_t want, const std::set<Digest>& keep, EvictionReport* total);
    EvictionReport evict(std::uint64_t need, const std::set<Digest>& keep);
    static Children childrenOf(const dist::Tree& t);
    // Moves a written object into place, protected for b if given; whether
    // it was already there.
    Result<bool> commitObject(const BuildId* b, const Digest& d, ObjectKind kind, const std::string& tmp,
                              std::uint64_t size, const Children& children);
    std::optional<std::vector<SharedIncludeRecord>> readIncludes(const Digest& base);
    Status writeIncludes(const Digest& base, const std::vector<SharedIncludeRecord>& records);

    std::string dir_;
    SharedStoreOptions options_;
    std::function<Time()> now_;
    std::uint64_t limit_ = 0;
    std::uint64_t minFree_ = 0;
    int lockFd_;

    mutable gopp::sync::Mutex mu_;
    std::map<Digest, ObjectInfo> objects_;
    std::map<Digest, ArtifactInfo> artifacts_;
    std::map<Digest, IncludeInfo> includes_;
    std::map<Digest, NixInfo> nix_;  // by nixKey
    std::map<BuildId, BuildHolds> builds_;
    std::map<SessionKey, SessionInfo> sessions_;  // ENGINE-016
    std::uint64_t size_ = 0;
};

}  // namespace jolt::cache

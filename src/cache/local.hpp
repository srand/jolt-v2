// The local cache (CACHE-001): one per user and machine, shared by every
// build, checkout and local worker of that user.
#pragma once

#include "ident/fingerprint.hpp"
#include "ident/hash.hpp"

#include <gopp/sync.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::cache {

// The default location: $XDG_CACHE_HOME/jolt or ~/.cache/jolt on Linux,
// ~/Library/Caches/jolt on macOS, %LOCALAPPDATA%\jolt on Windows.
std::string DefaultDirectory();

// 10% of the file system that holds dir, at most 100 GiB.
std::uint64_t DefaultLimit(const std::string& dir);
// The same rule for a file system of total bytes.
std::uint64_t LimitFor(std::uint64_t total);

// A file, a symbolic link (CACHE-004) or an empty directory (CACHE-005) of
// an artifact. A link has its target string and no content: size 0, no
// hash, not executable. An empty directory has its path and nothing else.
struct FileEntry {
    std::string path;  // relative to the artifact's root, with "/"
    std::uint64_t size = 0;
    ident::Digest hash{};
    bool executable = false;
    std::string link_target = {};  // a symbolic link's target; empty for a file
    bool directory = false;        // an empty directory (CACHE-005)

    bool IsLink() const { return !link_target.empty(); }
    bool IsDirectory() const { return directory; }
    // A file, with content: neither a link nor an empty directory.
    bool IsFile() const { return !IsLink() && !directory; }
};

// Whether p is a directory, not a link to one, that holds nothing: an
// empty directory as an artifact keeps it (CACHE-005).
bool IsEmptyDirectory(const std::string& p);

struct Artifact {
    std::vector<FileEntry> files;
    std::string output;  // the job's stdout and stderr (ENGINE-006)
};

// What the record of an artifact's file holds (CACHE-001): its inode
// number, size, modification time and change time, in nanoseconds, when
// its content last matched its hash. Any write changes the times;
// replacing it, the inode.
struct FileStamp {
    std::uint64_t ino = 0, size = 0;
    std::int64_t mtime = 0, ctime = 0;
    bool operator==(const FileStamp&) const = default;
};

// How long a hold lasts without being renewed (domain/README.md).
inline constexpr std::chrono::seconds HoldExpiry{300};

// A job's staging directory (CACHE-001): held, with a lock on the
// directory that the system releases if the process dies, from before it
// appears at its path until the Stage is destroyed, which removes it.
class Stage {
public:
    Stage(std::string path, std::shared_ptr<void> lock, std::function<void()> unstage = {})
        : path_(std::move(path)), lock_(std::move(lock)), unstage_(std::move(unstage)) {}
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;
    // Removes the links the cache made in it (unstage), then the directory,
    // then releases it.
    ~Stage();
    const std::string& Path() const { return path_; }

private:
    std::string path_;
    std::shared_ptr<void> lock_;
    std::function<void()> unstage_;
};

class LocalCache {
public:
    // Opens (creating it if needed, owner-only) the cache in dir, with a size
    // limit in bytes (DefaultLimit if none), and removes partial data left by
    // processes that no longer run, and the staging directories that no
    // process holds (NewStage).
    static std::variant<std::unique_ptr<LocalCache>, std::string> Open(const std::string& dir,
                                                                        std::optional<std::uint64_t> limit = std::nullopt);

    // Writes the records that staging changed and hasn't written yet.
    ~LocalCache();
    // The same, now: for a process that exits without destroying the cache.
    void Flush();

    const std::string& Dir() const { return dir_; }
    std::uint64_t Limit() const { return limit_; }
    // The bytes of the staging directories that Open removed.
    std::uint64_t Reclaimed() const { return reclaimed_; }

    // Creates a job's staging directory at path, a new directory in the
    // cache's jobs/ or worker/jobs/, with the directories dirs below it, held
    // until the Stage is destroyed (CACHE-001). It is made in the cache's
    // tmp/ and locked there, then moved to path, so that no process sees it
    // at path unheld. An error says why it can't be made.
    std::variant<std::unique_ptr<Stage>, std::string> NewStage(const std::string& path, std::initializer_list<const char*> dirs);
    // Removes the staging directories in jobs/ and worker/jobs/ that no
    // process holds, whoever made them; the bytes of their files.
    std::uint64_t ReclaimStages();

    // Whether the cache holds the complete artifact of fingerprint fp. A hit
    // counts as a use.
    bool Has(const std::string& fp);
    // Whether it holds it, without counting a use (ENGINE-009).
    bool Contains(const std::string& fp) const;

    // Stores the files of a job's output directory (paths relative to it)
    // and its output under fp, atomically. A path that is a symbolic link
    // there is stored as a link, never followed, and fails the store if its
    // target breaks CACHE-004's rule (CheckLinks); a link counts zero bytes
    // toward the limit. A path that is a directory there is stored as an
    // empty directory (CACHE-005), counts zero bytes, and fails the store if
    // another path of files lies below it. An artifact that is already there
    // is left unchanged (CACHE-INV-003). Evicts unheld artifacts first if the
    // cache would go over its limit, and fails if the disk can't take it.
    // links names paths of files that are symbolic links with these
    // targets whatever src holds there: an artifact's links from the shared
    // cache's manifest, placed as copies where links can't be made. The
    // stored files have no write permission for anyone, and keep their
    // executable flag (CACHE-001 rule 17).
    std::optional<std::string> Store(const std::string& fp, const std::string& src, const std::vector<std::string>& files,
                                     const std::string& output, const std::map<std::string, std::string>& links = {});

    // The artifact's manifest and output; a use, unless use is false, as
    // for jolt inspect, which changes nothing in the cache (ENGINE-009).
    std::variant<Artifact, std::string> Read(const std::string& fp, bool use = true);

    // How Extract and ExtractFile place a file. A copy is a file of its own,
    // which its owner may write. A link is a hard link to the cache's own
    // file, which costs the same however large the file is; it is a copy
    // where a link can't be made (another file system, too many links).
    // Only for a destination that nothing writes to, such as the
    // dependencies staged for a job, which its sandbox shows read-only:
    // writing through a link would change the cache's file. out places a
    // requested artifact's file in .jolt/out (ENGINE-004 rule 15): a clone
    // of the cache's file, sharing its blocks (a reflink), where the file
    // system holding both can make one; else a hard link to it, which has
    // no write permission (rule 17), where both are on one file system;
    // else a copy. A clone, as a copy, is a file of its own that its owner
    // may write. Each keeps the cache file's executable flag.
    enum class Place { copy, link, out };

    // A file of an artifact that ExtractFile placed by hard link with
    // Place::out: its path in the artifact, and where it was placed.
    struct Linked {
        std::string path;
        std::string at;
    };

    // Copies the artifact's files into dest, checking every file's hash,
    // and recreates its symbolic links as links with the same target
    // (CACHE-004; copies of what they name where links can't be made) and
    // its empty directories (CACHE-005). A
    // corrupt artifact is removed, and the error says so (CACHE-001).
    std::optional<std::string> Extract(const std::string& fp, const std::string& dest, Place place = Place::copy);
    // Copies one file of the artifact (path relative to its root) to dest,
    // checking its hash as Extract does. A path that ends with "/" is a
    // directory output (DSL-008): every file, link and empty directory below
    // it is placed below dest. With Place::out, the files placed by hard
    // link are added to linked, if given; the change time each link gives
    // the cache's file is recorded, so that the link doesn't make the next
    // read hash it again (CACHE-001 rule 11).
    std::optional<std::string> ExtractFile(const std::string& fp, const std::string& path, const std::string& dest,
                                           Place place = Place::copy, std::vector<Linked>* linked = nullptr);
    // Removes a file that ExtractFile placed by hard link (l.at, linked to
    // the file l.path of the artifact fp), as emptying .jolt/out does
    // (ENGINE-004). Removing a link changes the cache file's change time:
    // if the file was as its record says, the record gets the new change
    // time, so that the next read doesn't hash it again (CACHE-001 rule
    // 11). Whatever is at l.at is removed.
    void RemovePlaced(const std::string& fp, const Linked& l);

    // Checks the artifact's files as CACHE-001 says before they are read: a
    // file whose inode number, size, modification time and change time are
    // those recorded when its hash last matched is taken as it is; any
    // other is hashed, and gets a new record if it matches. Only the files
    // at or below path (relative to the artifact's root; a directory output
    // ends with "/"), or all of them if path is empty. A corrupt artifact is
    // removed, and the error says so.
    std::optional<std::string> Check(const std::string& fp, const std::string& path = {});
    // The directory that holds the artifact's files, by their paths, with
    // its symbolic links and empty directories: what a job's sandbox shows
    // read-only (SANDBOX-001, ADR-0020). Nothing writes there.
    std::string FilesDir(const std::string& fp) const;

    // How many bytes of file content the cache has hashed to check files
    // since it was opened (CACHE-001-S11).
    std::uint64_t BytesHashed() const { return hashed_.load(); }

    // The include records of a compile's base fingerprint (IDENT-002), the
    // most recently added or matched first; at most MaxIncludeRecords.
    using IncludeRecord = std::vector<ident::ReadHeader>;
    static constexpr std::size_t MaxIncludeRecords = 16;
    std::vector<IncludeRecord> IncludeRecords(const std::string& base);
    // Adds a record first, dropping an equal one and the oldest beyond the limit.
    void AddIncludeRecord(const std::string& base, IncludeRecord record);
    // Moves a matched record first.
    void MatchedIncludeRecord(const std::string& base, const IncludeRecord& record);
    // Which file holds base's include records now: another once a record is
    // added, moved or dropped. Nothing without records.
    struct RecordsMark {
        std::uint64_t ino = 0;
        std::uint64_t size = 0;
        bool operator==(const RecordsMark&) const = default;
    };
    std::optional<RecordsMark> IncludeRecordsMark(const std::string& base) const;
    // Marks base's include records as used now, without reading them, if
    // they are still as mark says: their first record is then the one it
    // was (IDENT-004 rule 6). False otherwise.
    bool UseIncludeRecords(const std::string& base, const RecordsMark& mark);

    // Holds protect artifacts from eviction while a build counts on them.
    void Hold(const std::string& fp, const std::string& build);
    void Release(const std::string& fp, const std::string& build);

    // The roots of images that jobs run in (SANDBOX-008): an image unpacked
    // once per machine into roots/<name>, named after the hex of its
    // manifest's digest. They are local cache content as artifacts are
    // (CACHE-001): they count toward the size limit, are evicted least
    // recently used first, and RemoveAll removes them; but never while a
    // job uses one (UseRoot), in this process or another.
    std::string RootDir(const std::string& name) const;
    // Places the directory tree from, such as an image's root file system
    // below RootDir, at to as Place::out places an artifact's files: each
    // file a clone, a hard link or a copy; its links recreated with their
    // targets; its directories created (IDE-002 rules 6 and 8).
    std::optional<std::string> PlaceTree(const std::string& from, const std::string& to);
    // Moves the directory from, a root unpacked in the cache's tmp/, into
    // place as roots/<name>, as just used. If another job placed it first,
    // that one is kept. An error if it isn't there afterwards.
    std::optional<std::string> PlaceRoot(const std::string& name, const std::string& from);
    // Marks the root as in use until the returned handle is destroyed (a
    // shared lock on its directory, which the system releases if the
    // process dies), and as used now; nothing if it isn't there, or was
    // removed while this waited.
    std::shared_ptr<void> UseRoot(const std::string& name);

    // jolt clean (ENGINE-012). Removes an artifact unless a build holds it;
    // the bytes freed, or nothing if it is held. A missing artifact frees 0.
    std::optional<std::uint64_t> Remove(const std::string& fp);
    // Removes the include records of a compile's base fingerprint.
    void RemoveIncludeRecords(const std::string& base);
    // Removes every artifact that no build holds, every include record,
    // every root that no job uses and every staging directory that no
    // process holds.
    struct Removed {
        std::uint64_t freed = 0;            // bytes
        std::vector<std::string> held;      // the artifacts a build holds, kept
        std::vector<std::string> in_use;    // the directories of the roots a job uses, kept
    };
    Removed RemoveAll();

    // The bytes the cache's artifacts, include records and roots take, and
    // eviction down to the limit, least recently used first (CACHE-001).
    std::uint64_t Size();
    void EvictToLimit();
    // Kept evaluations (ENGINE-020 rule 8), which keep::Store writes below
    // the cache's directory kept: they count in the size and are evicted
    // file by file, least recently used first, as the other entries; a
    // session says how many bytes it wrote of them.
    void CountKept(std::uint64_t written);

private:
    LocalCache(std::string dir, std::uint64_t limit) : dir_(std::move(dir)), limit_(limit) {}
    std::string dir_;
    std::uint64_t limit_;
    std::uint64_t reclaimed_ = 0;
    std::atomic<std::uint64_t> hashed_{0};

    // Manifests parsed and file records known in this process, for the
    // most recently read artifacts: a large artifact staged into many jobs
    // is parsed once (ADR-0020). At most MemoryEntries files' worth.
    using Manifest = std::vector<FileEntry>;
    static constexpr std::size_t MemoryEntries = 1'000'000;
    gopp::sync::Mutex memMu_;
    std::map<std::string, std::shared_ptr<const Manifest>> manifests_;
    std::map<std::string, std::shared_ptr<const std::map<std::string, FileStamp>>> stamps_;
    std::vector<std::string> order_;  // least recently parsed first
    std::variant<std::shared_ptr<const Manifest>, std::string> manifest(const std::string& fp);
    std::variant<Manifest, std::string> parseManifest(const std::string& fp);
    void remember(const std::string& fp);  // with memMu_ held

    // The include records files this process read (IncludeRecords), by
    // base fingerprint: the file's stamp then, and a digest of its first
    // record, so that matching that record again only marks it used.
    struct RecordsSeen {
        FileStamp stamp;
        std::uint64_t first = 0;
    };
    static constexpr std::size_t MaxRecordsSeen = 1'000'000;
    gopp::sync::Mutex recMu_;
    std::map<std::string, RecordsSeen> recordsSeen_;

    std::string artifactDir(const std::string& fp) const;

    // The records of the files of the artifact whose links RemovePlaced
    // removes, read once for all of them.
    struct Unlinked {
        std::string fp;
        std::map<std::string, FileStamp> stamps;
    };
    gopp::sync::Mutex unlinkedMu_;
    std::optional<Unlinked> unlinked_;

    // The files linked into staging directories (Place::link), by the
    // directory, so that its removal removes them first (unstage). A link
    // and its removal change the linked file's change time: the record
    // takes the new one where the file was as its record said just before
    // and only its change time changed (CACHE-001 rule 11), so that the
    // next job's staging doesn't hash it again. Those records are kept in
    // relinked_, ahead of stamps_ and the file on disk, and written with
    // the others at most every RelinkedWriteInterval, and when the cache
    // is closed.
    struct StagedLink {
        std::string fp, path, at;
    };
    struct Relinked {
        std::map<std::string, FileStamp> stamps;
        std::int64_t written = 0;  // when last written, or first changed
    };
    static constexpr std::chrono::seconds RelinkedWriteInterval{10};
    gopp::sync::Mutex linkMu_;
    std::map<std::string, std::vector<StagedLink>> staged_;
    std::map<std::string, Relinked> relinked_;
    std::shared_ptr<LocalCache*> self_ = std::make_shared<LocalCache*>(this);
    // Does op, a link or a removal of a link of fp's file at path, and
    // records the file's new change time if the file was as recorded;
    // op's result.
    bool relink(const std::string& fp, const std::string& path, const std::function<bool()>& op);
    // The record relink keeps for fp's file at path, if any.
    std::optional<FileStamp> relinkedStamp(const std::string& fp, const std::string& path);
    void forgetRelinked(const std::string& fp, const std::string& path);
    // The staging directory at stage, if registered, that holds to.
    bool inStage(const std::string& to, std::string* stage);
    void unstage(const std::string& stage);
    void writeRelinked(const std::string& fp);
    // Places one entry f of the artifact of fp, whose entries are entries,
    // at to, its content checked already (checkFiles): a file, a link
    // recreated (CACHE-004), an empty directory created (CACHE-005).
    // With Place::out, *linked tells whether a file was placed by hard
    // link, and *clone whether to try a clone first (false once one
    // couldn't be made).
    std::optional<std::string> placeEntry(const std::string& fp, const std::vector<FileEntry>& entries, const FileEntry& f, const std::string& to, Place place,
                                          bool* linked = nullptr, bool* clone = nullptr);
    // The records of the artifact's files (CACHE-001), this process's or
    // those on disk; and an update of them by f, written if f returns true.
    std::shared_ptr<const std::map<std::string, FileStamp>> knownStamps(const std::string& fp);
    void updateStamps(const std::string& fp, const std::function<bool(std::map<std::string, FileStamp>&)>& f);
    // Check, for the entries for which want is true.
    std::optional<std::string> checkFiles(const std::string& fp, const std::vector<FileEntry>& entries,
                                          const std::function<bool(const FileEntry&)>& want);
    void touch(const std::string& fp);
    bool held(const std::string& fp) const;
    // Evicts at least need bytes of unheld artifacts, include records and
    // unused roots, least recently used first, if there are; the bytes
    // freed.
    std::uint64_t evict(std::uint64_t need);
    // Removes an artifact, held or not, and its bytes from the counted
    // size; the bytes.
    std::uint64_t removeArtifact(const std::string& fp);
    // Removes an artifact found corrupt.
    void dropCorrupt(const std::string& fp);

    // The cache's size, kept in the file size beside artifacts/ (CACHE-001
    // rule 8), under a lock on size.lock and this process's sizeMu_: every
    // change of this process to the content that counts, a store, a removal,
    // an eviction, a rewrite of records, adds its bytes there as it makes
    // it, so that a store needn't walk the cache. The bytes counted are
    // those Size() counts. A walk of the cache replaces the number when it
    // is missing, older than SizeWalkInterval, or says that the cache may
    // go over its limit, and before every eviction, which therefore sees
    // what Size() would. A crash between a change and its count leaves the
    // number above the cache's size, never below: a store counts its bytes
    // before it makes them visible, a removal after.
    static constexpr std::chrono::seconds SizeWalkInterval{3600};
    gopp::sync::Mutex sizeMu_;
    class SizeLock;
    // Adds delta to the counted size, if one is counted.
    void adjustSize(std::int64_t delta);
    // Makes room for incoming bytes: walks the cache unless the counted size
    // is recent and leaves room, then evicts what goes over the limit.
    void makeRoom(std::uint64_t incoming);
    // Removes a root unless a job uses it: the bytes freed, or nothing if
    // it is in use. A missing root frees 0.
    std::optional<std::uint64_t> removeRoot(const std::string& name);
};

}  // namespace jolt::cache

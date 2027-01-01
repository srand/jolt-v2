// The workspace index (DIST-001, ADR-0019): the BLAKE3 hashes of the files
// of a checkout, kept between builds in the local cache, one binary file per
// checkout named by the workspace root's path, so that a file is hashed
// again only when its size or modification time changed.
//
// Recipe discovery's walk (ENGINE-001) lists every directory it walks into
// the index (AddListing); once the walk is complete, Complete merges the
// listings with the entries loaded from the file, hashes the files that
// changed in parallel, in path order, and computes the Merkle tree of the
// workspace in Jolt's own tree encoding (contracts/cache.proto TreeObject,
// DIST-003). That snapshot is taken once per invocation: fingerprints and
// input trees read it for the whole build, and a job's workspace input whose
// size or modification time no longer matches it changed during the build
// (Changed).
//
// Files outside the walked tree, such as toolchain files, host programs and
// system libraries, are kept in a second section of the same file, by
// absolute path, by the same rules (DIST-001).
#pragma once

#include "ident/hash.hpp"
#include "util/clock.hpp"

#include <gopp/sync.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace jolt::ident {

enum class IndexType : std::uint8_t { file = 1, directory = 2, symlink = 3 };

// One file, directory or symbolic link of the index.
struct IndexEntry {
    // Relative to the workspace root, '/'-separated, in the workspace
    // section; absolute in the section of files outside it.
    std::string path;
    IndexType type = IndexType::file;
    bool executable = false;
    // Its digest mustn't be reused: the file was modified less than 2 s
    // before it was hashed, or changed while it was, so that a later change
    // in the same tick of the clock wouldn't show in its modification time.
    bool unverified = false;
    // The file couldn't be read: it has no digest.
    bool unreadable = false;
    // A file's bytes; for a directory, those of every file below it.
    std::uint64_t size = 0;
    // A file's or link's modification time in nanoseconds; 0 for a
    // directory.
    std::int64_t mtime_ns = 0;
    // A file's content hash, or a directory's tree object's digest.
    Digest digest{};
    std::string target;  // a symbolic link's, never followed (IDENT-001, CACHE-004)

    bool operator==(const IndexEntry&) const = default;
};

inline IndexEntry MakeIndexEntry(std::string path, IndexType type) {
    IndexEntry e;
    e.path = std::move(path);
    e.type = type;
    return e;
}

// The index's order: by path, element by element, each element's bytes
// compared as unsigned, so that a directory's entries follow it, sorted by
// name as tree objects are, before the next entry beside it.
bool IndexOrder(std::string_view a, std::string_view b);

// The two sections of an index file.
struct IndexContents {
    std::vector<IndexEntry> workspace;  // sorted in IndexOrder
    std::vector<IndexEntry> outside;    // sorted in IndexOrder
};

// The file's format version, after its magic number "JOLTIDX\n".
inline constexpr std::uint32_t IndexFormatVersion = 1;

// The bytes of an index file: the magic number and the version, then each
// section as a count and its entries, then the BLAKE3 hash of all the bytes
// before it. Integers are fixed-width little-endian.
std::string EncodeIndex(const IndexContents& c);
// The same, from the two sections.
std::string EncodeIndex(const std::vector<IndexEntry>& workspace, const std::vector<IndexEntry>& outside);
// The contents, or nothing if the bytes aren't an index of this version: a
// truncated or corrupt file is an empty index, rebuilt by the next build.
std::optional<IndexContents> DecodeIndex(std::string_view bytes);
// The file, decoded; nothing if it doesn't exist or isn't an index.
std::optional<IndexContents> ReadIndexFile(const std::string& file);

// The index file of the checkout whose workspace root is root, in the local
// cache directory: <cache>/indexes/<BLAKE3 of the root's absolute path>.
std::string IndexFileOf(const std::string& cache_dir, const std::string& root);
// The file beside it that holds what the client last printed of the builtin
// configuration host's toolchain in a build of that checkout (DSL-005 rule
// 8): <cache>/host/<BLAKE3 of the root's absolute path>.
std::string HostNoteFileOf(const std::string& cache_dir, const std::string& root);

// What hashing threads take their CPUs from (ENGINE-005 rule 14): one CPU of
// the machine's limit and the build's -j each, taken without waiting.
class IndexCpus {
public:
    virtual ~IndexCpus() = default;
    // Takes one CPU if one is free under every limit, without waiting.
    virtual bool TryTake() = 0;
    // Gives back every CPU taken.
    virtual void GiveBack() = 0;
};

// What Complete reports.
struct IndexStats {
    std::size_t entries = 0;       // in the workspace section
    std::size_t hashed = 0;        // workspace files hashed, not reused
    int max_threads = 0;           // files hashed at the same time, at most
    double seconds = 0;            // the time from the first listing to the end of Complete
};

class WorkspaceIndex {
public:
    // The index of the workspace at root, kept in file; nothing is read
    // until it is needed. Without a walk (ExpectWalk), the workspace section
    // is empty and every file is looked up as a file outside the workspace.
    WorkspaceIndex(std::string root, std::string file);
    WorkspaceIndex(const WorkspaceIndex&) = delete;
    WorkspaceIndex& operator=(const WorkspaceIndex&) = delete;

    const std::string& Root() const { return root_; }
    const std::string& File() const { return file_; }

    // A line of the debug level (ENGINE-006) summing up Complete.
    void SetDebug(std::function<void(const std::string&)> debug) { debug_ = std::move(debug); }
    // Called with each file hashed, from the thread that hashed it: its
    // workspace path, or its absolute path outside the workspace.
    void SetHashed(std::function<void(const std::string&)> hashed) { hashed_fn_ = std::move(hashed); }

    // ---- the walk

    // The walk will list the workspace: lookups of files below the root
    // wait until Complete has made the snapshot.
    void ExpectWalk();
    // One directory's entries, as lstat gives them, with their paths
    // relative to the root; from any thread. dir is the directory's own
    // entry (none for the root), so that an included workspace's root,
    // which its parent's walk doesn't list, is in the index too (DSL-022).
    void AddListing(std::optional<IndexEntry> dir, std::vector<IndexEntry> entries);
    // A directory the walk saw and didn't walk into, by its path relative
    // to the root: a hidden or an excluded one, or another workspace's root
    // (ENGINE-001). List names it in its parent's entries, and can't list
    // the directory itself, unless a walk of its own did (DSL-022).
    void AddUnlisted(std::string dir);
    // The walk failed, as for a directory it couldn't read (ENGINE-001): the
    // snapshot is made of what was listed, and the file's workspace section
    // isn't replaced.
    void WalkFailed();
    // Makes the snapshot: merges the listings with the loaded entries,
    // hashes the files whose size or modification time changed, and
    // computes the Merkle tree. Hashing runs on at least one thread, and on
    // one more for each CPU cpus gives (none if null). Lookups waiting for
    // the snapshot then continue.
    IndexStats Complete(IndexCpus* cpus);
    // Whether the snapshot is made: Complete ran, or no walk is expected.
    bool Completed() const;

    // ---- lookups
    //
    // Once the snapshot is made it doesn't change: lookups in it take no
    // lock (ADR-0019).

    // The content hash of the file at p (absolute, or relative to the
    // current directory): from the snapshot for a workspace file; for any
    // other, from the outside section if its size and modification time
    // still match, or else hashed now. Nothing if it can't be read.
    std::optional<Digest> Hash(const std::string& p);
    // The snapshot's entry of the file at p (absolute, or relative to the
    // current directory), if p is below the root and the snapshot has a
    // file there; null otherwise, as without a walk. The entry stays as it
    // is for the index's life. Hash gives an entry's digest, or nothing if
    // it is unreadable, and hashes any other path as a file outside the
    // workspace.
    const IndexEntry* SnapshotFile(const std::string& p);
    // The snapshot's entry of a workspace path (relative to the root), if
    // it has one.
    std::optional<IndexEntry> Find(std::string_view rel);
    // The entries directly in the workspace directory rel ("" is the root)
    // as the walk listed them, each with its name and type, in no order:
    // its files, symbolic links and directories, those of AddUnlisted
    // among them. False, calling nothing, when the snapshot can't say what
    // the directory holds: it isn't made yet (List doesn't wait for it), no
    // walk was expected or the walk failed, or the walk didn't list rel
    // (AddUnlisted's, a directory that doesn't exist, a path that isn't a
    // directory's). Takes no lock.
    bool List(std::string_view rel, const std::function<void(std::string_view, IndexType)>& each) const;
    // Whether List can answer: the snapshot is made, of a walk that
    // completed without an error.
    bool Listable() const { return ready_.load(std::memory_order_acquire) && listable_; }
    // An error naming the file, relative to the root, if p is a file of the
    // snapshot whose size or modification time is no longer the snapshot's:
    // it changed during the build (DIST-001).
    std::optional<std::string> Changed(const std::string& p);
    // The digest of the workspace's tree object (the Merkle tree's root).
    Digest Tree();

    // Files hashed in this invocation: workspace files by Complete, and
    // files outside it.
    std::size_t Hashed() const;
    std::size_t OutsideHashed() const;

    // Writes the file, replacing it at once, if anything changed. The
    // workspace section is the snapshot, without the files that no longer
    // exist; the outside section keeps the files this invocation didn't
    // look up while they still exist.
    void Save();

private:
    struct Outside {
        IndexEntry e;
        bool used = false;
    };

    void load();  // once, under mu_
    // Returns once the snapshot is made; without a lock if it is.
    void waitSnapshot();
    // The workspace path of p, if it is below the root.
    std::optional<std::string> relative(const std::string& p) const;
    // The snapshot's entry of a workspace path, once the snapshot is made.
    const IndexEntry* findLocked(std::string_view rel) const;
    std::optional<Digest> hashOutside(const std::string& key, const std::string& p);
    void debug(const std::string& line) const {
        if (debug_) debug_(line);
    }

    std::string root_;
    std::string root_prefix_;  // root_ and a '/'
    std::string file_;
    std::function<void(const std::string&)> debug_;
    std::function<void(const std::string&)> hashed_fn_;

    mutable gopp::sync::Mutex mu_;
    gopp::sync::Cond done_{&mu_};
    bool loaded_ = false;
    IndexContents old_;  // as loaded
    std::atomic<bool> walk_{false};
    bool walk_ok_ = true;
    bool completed_ = true;
    // Set, after completed_, once the snapshot is made: from then on
    // snapshot_ and by_path_ don't change and are read without mu_.
    std::atomic<bool> ready_{false};
    util::SteadyClock::time_point walk_start_{};
    std::vector<std::pair<std::optional<IndexEntry>, std::vector<IndexEntry>>> listings_;
    std::vector<IndexEntry> snapshot_;  // the workspace, sorted in IndexOrder
    std::unordered_map<std::string_view, std::size_t> by_path_;  // snapshot_'s entries by path
    // For List, as snapshot_ and by_path_ are: whether the walk completed
    // without an error; for each directory of snapshot_, the index after
    // the last entry below it, or 0 if the walk didn't list it; whether it
    // listed the root; and the directories it didn't walk into, by parent.
    bool listable_ = false;
    std::vector<std::size_t> below_end_;
    bool root_listed_ = false;
    std::vector<std::string> unlisted_new_;  // AddUnlisted's, until Complete
    std::unordered_map<std::string, std::vector<std::string>> unlisted_;
    Digest tree_{};
    bool workspace_changed_ = false;
    std::map<std::string, Outside> outside_;
    bool outside_changed_ = false;
    std::size_t hashed_ = 0;
    std::atomic<std::size_t> outside_hashed_{0};
};

}  // namespace jolt::ident

// The directories that hold nothing but files a job reads (SANDBOX-001).
#pragma once

#include "ident/hash.hpp"

#include <gopp/sync.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace jolt::engine {

// What a directory held when a build listed it.
struct WholeDirListing {
    bool ok = false;            // listed, and every entry a regular file or a directory
    bool other = false;         // it has an entry that is neither: a symbolic link, say
    std::int64_t mtime_ns = 0;  // its modification time just before it was listed
    std::vector<std::string> files, dirs;  // sorted
};

// Of a list of files: the directories of the machine that hold those files
// and nothing else, so that showing a job such a directory shows it what
// showing it each of the files does (SANDBOX-001 rules 2 and 5). A job with
// thousands of candidate headers then needs a mount for each directory of
// headers and not one for each header.
struct WholeDirPlan {
    struct Dir {
        std::string path;
        // Its files, at any depth, by their places in the list; a file the
        // list has twice, at its first.
        std::vector<std::uint32_t> files;
    };
    // The highest such directories: none lies below another.
    std::vector<Dir> dirs;
    // For each file of the list, its directory in dirs, or -1 for a file
    // that no such directory holds.
    std::vector<std::int32_t> dir_of;
    // Every directory of dirs and every directory inside one, as it was
    // listed: a directory whose modification time is another since has
    // had an entry added, removed or renamed.
    std::vector<std::pair<std::string, std::shared_ptr<const WholeDirListing>>> listed;
};

// Makes the plans of a build, each once for the lists that are equal, and
// lists each directory once: the compiles of a task read the same headers,
// and those of the tasks that require it read them too.
class WholeDirs {
public:
    // files: absolute paths without "." and ".." elements or a trailing
    // separator, in any order. A directory is whole when every entry in it
    // is a regular file of the list or a directory that is whole, and it
    // has an entry: an empty directory, a symbolic link, or a file that
    // isn't in the list keeps the directory, and those above it, out. Only
    // directories below the directory below are looked at, never below
    // itself: a job's workspace root, which other things are placed in.
    //
    // The directories are listed when a plan first needs them, and a
    // plan is that of the listings: Changed says whether its directories
    // are still as they were listed.
    std::shared_ptr<const WholeDirPlan> Plan(const std::string& below, const std::vector<std::string>& files);

    // A directory of the plan's whose entries may not be those listed, if
    // any: its modification time is another. (Where the file system's
    // clock ticks every few milliseconds, a change within the tick of the
    // listing isn't seen.)
    static std::optional<std::string> Changed(const WholeDirPlan& plan);

    // A directory of the plan's that now holds what it didn't when it was
    // listed, if any: a file or a directory of another name, or something
    // else under a listed name. The plan's directory showed it to a job
    // that ran meanwhile, though the list doesn't have it. A directory
    // that only lost entries isn't one.
    static std::optional<std::string> Added(const WholeDirPlan& plan);

    // Forgets the plan and the listings of its directories, and every
    // other plan: the next Plan lists them again.
    void Forget(const WholeDirPlan& plan);

    // How many directories were listed, and how many plans were made (for
    // tests).
    std::size_t Listed() const;
    std::size_t Made() const;

private:
    using Listing = WholeDirListing;
    static std::shared_ptr<const Listing> read(const std::string& dir);
    std::shared_ptr<const Listing> list(const std::string& dir);
    std::shared_ptr<const WholeDirPlan> make(const std::string& below, const std::vector<std::string>& files);

    mutable gopp::sync::Mutex mu_;
    std::unordered_map<std::string, std::shared_ptr<const Listing>> listings_;
    std::map<ident::Digest, std::shared_ptr<const WholeDirPlan>> plans_;
    std::size_t made_ = 0;
};

}  // namespace jolt::engine

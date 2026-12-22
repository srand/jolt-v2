// Where kept evaluations are, in the local cache directory (ENGINE-020,
// CACHE-001): <cache>/kept/<hash of the workspace root>/<hash of the task
// instance's name>/<key>, one file for each key, at most four for a task
// instance, the least recently used dropped. A file is the build of Jolt
// that wrote it, the bytes, and the hash of both: one written by another
// build, cut short or changed reads as nothing (rule 6).
#pragma once

#include <atomic>
#include "ident/hash.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace jolt::keep {

class Store {
public:
    // The most kept for one name (ENGINE-020 rule 8).
    static constexpr std::size_t Most = 4;

    // build: what tells this build of Jolt from any other.
    Store(const std::string& cache_dir, const std::string& root, const ident::Digest& build);

    // The bytes kept for name under key; nothing if there are none that
    // this build wrote whole. What is read becomes the most recently used.
    std::optional<std::string> Read(const std::string& name, const ident::Digest& key) const;
    // Whether a file is there for name under key, readable or not.
    bool Has(const std::string& name, const ident::Digest& key) const;
    // Keeps bytes for name under key, and drops the least recently used of
    // name's beyond Most. A failure to write keeps nothing.
    void Write(const std::string& name, const ident::Digest& key, std::string_view bytes) const;

    // Storage kept apart from the evaluations that refer to it, by its
    // hash: <root's directory>/blobs/<two characters>/<hash>. As Read and
    // Write, without a limit; Drop removes one that can't be used.
    std::optional<std::string> ReadBlob(const ident::Digest& d) const;
    bool HasBlob(const ident::Digest& d) const;
    // Whether it is kept, which also makes it the most recently used.
    bool TouchBlob(const ident::Digest& d) const;
    // The bytes of the files this Store has written.
    std::uint64_t Written() const { return written_.load(); }
    void WriteBlob(const ident::Digest& d, std::string_view bytes) const;
    void DropBlob(const ident::Digest& d) const;
    std::string BlobFile(const ident::Digest& d) const;

    // The file of name's key, for tests.
    std::string FileOf(const std::string& name, const ident::Digest& key) const;
    // The directory of every checkout's kept evaluations in a local cache.
    static std::string DirOf(const std::string& cache_dir);

private:
    std::optional<std::string> readFile(const std::string& file) const;
    bool writeFile(const std::string& file, std::string_view bytes) const;

    mutable std::atomic<std::uint64_t> written_{0};
    std::string dir_;  // <cache>/kept/<hash of root>
    ident::Digest build_{};
};

}  // namespace jolt::keep

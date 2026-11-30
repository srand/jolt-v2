// Merkle trees of files (DIST-003): the input tree of a job sent to the
// cluster, and the tree an artifact is stored as. The model is fstree's
// (ADR-0010): a tree object lists the entries of one directory, each named
// by the digest of its content, so a directory's digest covers everything
// below it, and jobs that declare the same files under a directory share
// that subtree. Unlike fstree's, each entry also records the bytes and
// objects below it, which the scheduler's fetch estimates count.
#pragma once

#include "ident/index.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace jolt::dist {

using ident::Digest;

enum class EntryKind : char { file = 'f', executable = 'x', directory = 'd', symlink = 'l' };

struct TreeEntry {
    std::string name;  // one element of a path
    EntryKind kind = EntryKind::file;
    Digest digest{};          // of the file's content, or of the directory's tree object
    std::uint64_t size = 0;   // the file's bytes, or those of every file below the directory
    std::uint64_t objects = 1;  // 1 for a file; for a directory, its tree object and every object below
    std::string target;       // a symbolic link's

    bool operator==(const TreeEntry&) const = default;
};

// The entries of one directory, sorted by name.
struct Tree {
    std::vector<TreeEntry> entries;

    // The tree object: contracts/cache.proto's TreeObject, deterministically
    // encoded (DIST-003), the same bytes on every machine.
    std::string Encode() const;
    // The entries, or nothing if the bytes aren't a valid tree object: not a
    // TreeObject, not its deterministic encoding (fields out of order or
    // twice, defaults written, unknown fields), names unsorted, repeated or
    // invalid, a kind that isn't one, or a digest that isn't 32 bytes (empty
    // for a symbolic link).
    static std::optional<Tree> Decode(std::string_view data);
};

// The digest of an object: a file's content, or an encoded tree.
inline Digest ObjectDigest(std::string_view content) { return ident::HashBytes(content); }

// A file of a tree: its path relative to the tree's root, '/'-separated.
struct FileInput {
    std::string path;
    Digest digest{};
    std::uint64_t size = 0;
    bool executable = false;
};

// A Merkle tree with its tree objects, and where each of its files can be
// read on this machine.
struct MerkleTree {
    Digest root{};
    std::uint64_t size = 0;     // bytes of its files
    std::uint64_t objects = 1;  // its tree objects and files
    std::map<Digest, std::string> trees;  // encoded tree objects, by digest
    struct File {
        std::filesystem::path source;  // where it is read from
        std::uint64_t size = 0;
    };
    std::map<Digest, File> files;

    // The entry of the tree object of digest, or nothing if it isn't one of
    // this tree's.
    const Tree* TreeOf(const Digest& digest) const;

private:
    mutable std::map<Digest, Tree> decoded_;
};

// The tree of files at their paths; each file is read from base / its path.
// An error for a path that is empty, absolute, has "." or ".." elements, or
// is both a file and a directory.
std::variant<MerkleTree, std::string> BuildTree(const std::vector<FileInput>& files, const std::filesystem::path& base);

// The input tree of a job: its declared inputs at their workspace paths,
// hashed through the workspace index (DIST-001); an error for a file that
// changed since the index was taken.
std::variant<MerkleTree, std::string> InputTree(const std::vector<std::string>& paths, const std::filesystem::path& workspace,
                                                ident::WorkspaceIndex& index);

}  // namespace jolt::dist

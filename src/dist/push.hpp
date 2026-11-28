// Pushing the input trees of a build's remote jobs to the workspace object
// store (DIST-003, DIST-001).
#pragma once

#include "dist/store.hpp"
#include "dist/tree.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jolt::dist {

struct PushResult {
    std::size_t queries = 0;  // Has calls
    std::size_t queried = 0;  // digests asked about, each once
    std::size_t uploads = 0;  // Put calls
    std::size_t uploaded = 0;  // objects pushed
    std::uint64_t uploaded_bytes = 0;
    std::optional<std::string> error;
};

// Pushes what the trees need and the store lacks. It asks about each tree's
// root first and descends only into the subtrees the store lacks, a level
// at a time across all the trees, never asking twice about one digest, in
// Has calls of at most batch digests. It then uploads, in Put calls of at
// most batch objects, the files and then the tree objects, each after
// everything below it, so that a tree object the store holds always has all
// of its subtree.
PushResult Push(const std::vector<const MerkleTree*>& trees, ObjectStore& store, std::size_t batch = 1024);

}  // namespace jolt::dist

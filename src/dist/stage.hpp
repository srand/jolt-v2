// A worker's staging of trees (DIST-003): it fetches what its local copies
// lack, once, and places trees read-only for its jobs' sandboxes.
#pragma once

#include "dist/store.hpp"
#include "dist/tree.hpp"

#include <gopp/sync.hpp>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace jolt::dist {

struct FetchResult {
    std::size_t gets = 0;  // Get calls to the remote store
    std::size_t fetched = 0;  // objects fetched
    std::uint64_t fetched_bytes = 0;
    std::optional<std::string> error;
};

class Stager {
public:
    explicit Stager(DirStore& local) : local_(local) {}

    // Fetches what the local copies lack of the tree at root from remote,
    // as Push asks: from the root down, only into subtrees it lacks, a level
    // at a time, in Get calls of at most batch objects. Files are kept as
    // they arrive, tree objects after their subtrees. Two calls for trees
    // that share subtrees fetch them once.
    FetchResult Fetch(const Digest& root, ObjectStore& remote, std::size_t batch = 1024);

    // Places the tree at root, which the local copies hold, at dest: its
    // directories and symbolic links, and its files linked to the local
    // copies, which are read-only; the sandbox mounts them read-only
    // (SANDBOX-001).
    std::optional<std::string> Place(const Digest& root, const std::string& dest);

private:
    DirStore& local_;
    gopp::sync::Mutex mu_;  // one fetch at a time, so that shared subtrees come once
};

}  // namespace jolt::dist

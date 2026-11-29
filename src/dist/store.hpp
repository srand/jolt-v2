// Stores of objects, files and tree objects named by their digest
// (DIST-003): the workspace object store and artifact trees of the shared
// cache (DIST-001, CACHE-002), and a worker's local copies. Every call takes
// a batch, as transfers between machines are batched.
#pragma once

#include "dist/tree.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dist {

// An object as the caller knows it from a tree: whether it is a tree
// object, and for a file its size, so that a store on the network can
// batch or stream it (contracts/cache.proto).
struct ObjectRef {
    Digest digest{};
    bool tree = false;
    std::uint64_t size = 0;  // a file's bytes; 0 if unknown
};

class ObjectStore {
public:
    virtual ~ObjectStore() = default;
    // Which of these objects it holds, in their order. A store that holds a
    // tree object holds everything below it.
    virtual std::vector<bool> Has(const std::vector<Digest>& digests) = 0;
    // Stores objects, each checked against its digest; an error naming the
    // first that differs, and then none of them are stored (DIST-001).
    virtual std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) = 0;
    // The contents of the objects it holds of these.
    virtual std::map<Digest, std::string> Get(const std::vector<Digest>& digests) = 0;

    // Put and Get with what the caller knows of each object, which a store
    // on the network needs (RemoteStore); by default Put and Get.
    virtual std::optional<std::string> PutKnown(const std::vector<std::pair<ObjectRef, std::string>>& objects) {
        std::vector<std::pair<Digest, std::string>> plain;
        plain.reserve(objects.size());
        for (const auto& [r, content] : objects) plain.emplace_back(r.digest, content);
        return Put(plain);
    }
    virtual std::map<Digest, std::string> GetKnown(const std::vector<ObjectRef>& refs) {
        std::vector<Digest> digests;
        digests.reserve(refs.size());
        for (const auto& r : refs) digests.push_back(r.digest);
        return Get(digests);
    }
};

// Checks objects against their digests; the error for the first that differs.
std::optional<std::string> CheckObjects(const std::vector<std::pair<Digest, std::string>>& objects);

// A store in memory, which counts its calls; for tests and as a buffer.
class MemoryStore final : public ObjectStore {
public:
    std::vector<bool> Has(const std::vector<Digest>& digests) override;
    std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) override;
    std::map<Digest, std::string> Get(const std::vector<Digest>& digests) override;

    struct Calls {
        std::vector<std::vector<Digest>> has;  // each Has call's digests
        std::size_t puts = 0, gets = 0;
        std::size_t put_objects = 0, got_objects = 0;
    };
    Calls calls() const;
    std::size_t size() const;

private:
    mutable std::mutex mu_;
    std::map<Digest, std::string> objects_;
    Calls calls_;
};

// A store of files in a directory, one per object, named by its digest and
// read-only: a worker's local copies of the objects it fetched.
class DirStore final : public ObjectStore {
public:
    explicit DirStore(std::filesystem::path dir);
    std::vector<bool> Has(const std::vector<Digest>& digests) override;
    std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) override;
    std::map<Digest, std::string> Get(const std::vector<Digest>& digests) override;
    // Where the object is kept, which jobs' files are linked to.
    std::filesystem::path PathOf(const Digest& d) const;

private:
    std::filesystem::path dir_;
};

}  // namespace jolt::dist

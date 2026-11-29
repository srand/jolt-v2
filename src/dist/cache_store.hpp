// The shared cache's ObjectStore service (contracts/cache.proto) as a
// dist::ObjectStore (DIST-001, DIST-003): the workspace object store that a
// remote build pushes its input trees to, and that workers fetch input
// trees and artifact trees from.
//
//     dist::CacheObjectStore store(client, build);   // the build's id protects what it finds and puts
//     store.KnowTrees(tree);                         // which digests are tree objects
//     dist::Push({&tree}, store);
#pragma once

#include "cache/client.hpp"
#include "dist/store.hpp"

#include <gopp/sync.hpp>

#include <set>

namespace jolt::dist {

class CacheObjectStore final : public ObjectStore {
public:
    CacheObjectStore(cache::Client& client, cache::BuildId build) : client_(client), build_(build) {}

    // The tree objects of tree: the store marks them as such when it puts
    // them (cache.proto ObjectKind); any other object is a file.
    void KnowTrees(const MerkleTree& tree);

    // Has: FindMissing. Put: small objects in PutObjects batches of at most
    // 3 MiB, larger files streamed with WriteObject first, so that a tree
    // object is put only after what it lists. Get: GetObjects, and
    // ReadObject for what that doesn't return. A call that fails makes Has
    // answer that nothing is held, Put return the error, and Get return what
    // it got.
    std::vector<bool> Has(const std::vector<Digest>& digests) override;
    std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) override;
    std::map<Digest, std::string> Get(const std::vector<Digest>& digests) override;

    // The last error of a call, for the caller's message; empty if none.
    std::string LastError();

private:
    cache::Client& client_;
    cache::BuildId build_;
    gopp::sync::Mutex mu_;
    std::set<Digest> trees_;
    std::string last_;
    void failed(const std::string& e);
};

}  // namespace jolt::dist

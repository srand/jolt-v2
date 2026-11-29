// The workspace object store and the artifact trees of the shared cache
// (DIST-001, DIST-003, CACHE-002) as a dist::ObjectStore: the shared
// cache's ObjectStore service of contracts/cache.proto, through the gRPC
// client of src/cache/client. Push and Stager use it as they use any
// store; it batches within the contract's limits (4096 digests per
// FindMissing, 3 MiB of content per PutObjects and GetObjects) and streams
// files over 1 MiB (WriteObject, ReadObject).
//
//     auto client = cache::Client::Dial({...});
//     dist::RemoteStore store(*client, build);   // build: the build id
//     dist::Push(trees, store);                  // the client (DIST-003)
//     stager.Fetch(root, store);                 // a worker (DIST-003)
#pragma once

#include "cache/client.hpp"
#include "dist/store.hpp"

#include <gopp/sync.hpp>

#include <optional>
#include <string>

namespace jolt::dist {

class RemoteStore final : public ObjectStore {
public:
    // Calls are made for build: found and stored objects are protected for
    // it (contracts/cache.proto).
    RemoteStore(cache::Client& client, cache::BuildId build) : client_(client), build_(build) {}

    // Which of these it holds; from a call that failed on, none (LastError
    // says why).
    std::vector<bool> Has(const std::vector<Digest>& digests) override;
    // Each object's kind is taken from its content: a tree object if it
    // decodes as one. PutKnown says it.
    std::optional<std::string> Put(const std::vector<std::pair<Digest, std::string>>& objects) override;
    std::map<Digest, std::string> Get(const std::vector<Digest>& digests) override;
    std::optional<std::string> PutKnown(const std::vector<std::pair<ObjectRef, std::string>>& objects) override;
    std::map<Digest, std::string> GetKnown(const std::vector<ObjectRef>& refs) override;

    // The error of the last call that failed, if any, such as an
    // unreachable cache (cache::FailureOf).
    std::optional<cache::CallError> LastError() const;

private:
    cache::Client& client_;
    cache::BuildId build_;
    mutable gopp::sync::Mutex mu_;
    std::optional<cache::CallError> last_;
    void failed(const cache::CallError& e);
};

}  // namespace jolt::dist

// The gRPC services of contracts/cache.proto, Cache and ObjectStore, over a
// SharedStore (CACHE-002, ADR-0010), and the interceptors that check every
// call's token and role before any handler runs (SEC-001, SEC-INV-001).
#pragma once

#include "cache/shared_store.hpp"
#include "sec/token.hpp"

#include "cache_grpc.pb.hpp"

#include <gopp/grpc.hpp>

#include <functional>
#include <string>

namespace jolt::cache {

// One line of the server's log (CACHE-003). Never a token or key.
using ServerLog = std::function<void(const std::string&)>;

// The Cache and ObjectStore services over store. Store errors become the
// contract's status codes; each published artifact is logged with its
// fingerprint and size.
class CacheServices final : public v1::CacheServer, public v1::ObjectStoreServer {
public:
    CacheServices(SharedStore& store, ServerLog log) : store_(store), log_(std::move(log)) {}

    // Cache
    std::pair<gopp::ptr<v1::LookupResponse>, gopp::error> Lookup(gopp::ptr<gopp::context::Context> ctx, const v1::LookupRequest& in) override;
    std::pair<gopp::ptr<v1::RenewHoldsResponse>, gopp::error> RenewHolds(gopp::ptr<gopp::context::Context> ctx,
                                                                         const v1::RenewHoldsRequest& in) override;
    std::pair<gopp::ptr<v1::ReleaseHoldsResponse>, gopp::error> ReleaseHolds(gopp::ptr<gopp::context::Context> ctx,
                                                                             const v1::ReleaseHoldsRequest& in) override;
    std::pair<gopp::ptr<v1::Artifact>, gopp::error> GetArtifact(gopp::ptr<gopp::context::Context> ctx, const v1::GetArtifactRequest& in) override;
    std::pair<gopp::ptr<v1::PutArtifactResponse>, gopp::error> PutArtifact(gopp::ptr<gopp::context::Context> ctx,
                                                                           const v1::PutArtifactRequest& in) override;
    std::pair<gopp::ptr<v1::GetIncludeRecordsResponse>, gopp::error> GetIncludeRecords(gopp::ptr<gopp::context::Context> ctx,
                                                                                       const v1::GetIncludeRecordsRequest& in) override;
    std::pair<gopp::ptr<v1::AddIncludeRecordsResponse>, gopp::error> AddIncludeRecords(gopp::ptr<gopp::context::Context> ctx,
                                                                                       const v1::AddIncludeRecordsRequest& in) override;
    std::pair<gopp::ptr<v1::GetNixPathsResponse>, gopp::error> GetNixPaths(gopp::ptr<gopp::context::Context> ctx,
                                                                           const v1::GetNixPathsRequest& in) override;
    std::pair<gopp::ptr<v1::PutSessionArtifactResponse>, gopp::error> PutSessionArtifact(gopp::ptr<gopp::context::Context> ctx,
                                                                                         const v1::PutSessionArtifactRequest& in) override;
    std::pair<gopp::ptr<v1::SessionArtifact>, gopp::error> GetSessionArtifact(gopp::ptr<gopp::context::Context> ctx,
                                                                              const v1::GetSessionArtifactRequest& in) override;
    std::pair<gopp::ptr<v1::PutNixPathsResponse>, gopp::error> PutNixPaths(gopp::ptr<gopp::context::Context> ctx,
                                                                           const v1::PutNixPathsRequest& in) override;
    // ENGINE-016: not implemented yet (UNIMPLEMENTED).
    std::pair<gopp::ptr<v1::PutSessionArtifactResponse>, gopp::error> PutSessionArtifact(
        gopp::ptr<gopp::context::Context> ctx, const v1::PutSessionArtifactRequest& in) override;
    std::pair<gopp::ptr<v1::SessionArtifact>, gopp::error> GetSessionArtifact(
        gopp::ptr<gopp::context::Context> ctx, const v1::GetSessionArtifactRequest& in) override;

    // ObjectStore
    std::pair<gopp::ptr<v1::FindMissingResponse>, gopp::error> FindMissing(gopp::ptr<gopp::context::Context> ctx,
                                                                           const v1::FindMissingRequest& in) override;
    std::pair<gopp::ptr<v1::PutObjectsResponse>, gopp::error> PutObjects(gopp::ptr<gopp::context::Context> ctx,
                                                                         const v1::PutObjectsRequest& in) override;
    gopp::error WriteObject(gopp::ptr<gopp::grpc::ClientStreamingServer<v1::WriteObjectRequest, v1::WriteObjectResponse>> stream) override;
    std::pair<gopp::ptr<v1::GetObjectsResponse>, gopp::error> GetObjects(gopp::ptr<gopp::context::Context> ctx,
                                                                         const v1::GetObjectsRequest& in) override;
    gopp::error ReadObject(const v1::ReadObjectRequest& in,
                           gopp::ptr<gopp::grpc::ServerStreamingServer<v1::ReadObjectResponse>> stream) override;

private:
    SharedStore& store_;
    ServerLog log_;
};

// Whether a method of contracts/cache.proto is marked "write": only ci and
// worker tokens may call it (SEC-001).
bool IsWriteMethod(std::string_view full_method);

// The interceptors of the cache's gRPC server: every call's token is checked
// against verifier, and a write method with a developer token is refused as
// PERMISSION_DENIED. Each refused call (any status but OK and NOT_FOUND) is
// logged with its method, status code, token id if known and peer address.
struct Interceptors {
    gopp::grpc::UnaryServerInterceptor unary;
    gopp::grpc::StreamServerInterceptor stream;
};
Interceptors CacheInterceptors(sec::Verifier& verifier, ServerLog log);

}  // namespace jolt::cache

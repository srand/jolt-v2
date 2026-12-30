// The shared cache's store (CACHE-002) on Windows: the shared cache runs on
// Linux only (the product's scope), so Open fails and nothing else is ever
// reached; the client's side of the shared cache is portable
// (docs/windows-port.md). Other systems' builds compile this file to
// nothing: macOS has Linux's store, for the tests (docs/macos-port.md).
#if defined(_WIN32)

#include "cache/shared_store.hpp"

namespace jolt::cache {

namespace {

StoreError unsupported() {
    return StoreError{ErrorCode::failed_precondition, "the shared cache's store runs only on Linux"};
}

}  // namespace

ObjectWriter::ObjectWriter(SharedStore& store, BuildId build, Digest digest, std::uint64_t size, bool present, int fd, std::string tmp)
    : store_(store), build_(build), digest_(digest), size_(size), present_(present), fd_(fd), tmp_(std::move(tmp)) {}
ObjectWriter::~ObjectWriter() = default;
void ObjectWriter::abort() {}
Status ObjectWriter::Write(std::string_view) { return unsupported(); }
Result<bool> ObjectWriter::Finish() { return unsupported(); }

ObjectReader::~ObjectReader() = default;
Result<std::string> ObjectReader::Next(std::size_t) { return unsupported(); }

Result<std::unique_ptr<SharedStore>> SharedStore::Open(const std::string&, SharedStoreOptions) { return unsupported(); }
SharedStore::~SharedStore() = default;
std::uint64_t SharedStore::Size() const { return 0; }
Result<std::vector<bool>> SharedStore::Lookup(const BuildId&, const std::vector<LookupEntry>&) { return unsupported(); }
Status SharedStore::RenewHolds(const BuildId&) { return unsupported(); }
Status SharedStore::ReleaseHolds(const BuildId&, const std::vector<Digest>&, bool) { return unsupported(); }
Result<SharedArtifact> SharedStore::GetArtifact(const Digest&) { return unsupported(); }
Result<bool> SharedStore::PutArtifact(const Digest&, std::vector<FileEntry>, std::optional<OutputRef>) { return unsupported(); }
Result<std::vector<SharedIncludeRecord>> SharedStore::GetIncludeRecords(const Digest&) { return unsupported(); }
Status SharedStore::AddIncludeRecords(const std::vector<NewIncludeRecord>&) { return unsupported(); }
Result<std::vector<NixPathRecord>> SharedStore::GetNixPaths(const std::vector<std::string>&) { return unsupported(); }
Status SharedStore::PutNixPaths(std::vector<NixPathRecord>) { return unsupported(); }
Status SharedStore::PutSessionArtifact(const SessionKey&, std::vector<FileEntry>) { return unsupported(); }
Result<std::vector<FileEntry>> SharedStore::GetSessionArtifact(const SessionKey&) { return unsupported(); }
Result<std::vector<Digest>> SharedStore::FindMissing(const BuildId&, const std::vector<Digest>&) { return unsupported(); }
Status SharedStore::PutObjects(const BuildId&, const std::vector<Object>&) { return unsupported(); }
Result<std::unique_ptr<ObjectWriter>> SharedStore::WriteObject(const BuildId&, const Digest&, std::uint64_t) { return unsupported(); }
Result<SharedStore::GetObjectsResult> SharedStore::GetObjects(const std::vector<Digest>&) { return unsupported(); }
Result<std::unique_ptr<ObjectReader>> SharedStore::ReadObject(const Digest&) { return unsupported(); }
EvictionReport SharedStore::EvictToLimit() { return {}; }

}  // namespace jolt::cache

#endif  // _WIN32

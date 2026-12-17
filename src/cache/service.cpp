#include "cache/service.hpp"

#include "ident/hash.hpp"
#include "sec/grpc.hpp"

#include <cstring>
#include <format>

namespace jolt::cache {

using namespace gopp;
namespace codes = gopp::grpc::codes;
namespace status = gopp::grpc::status;
using Ctx = ptr<context::Context>;

namespace {

std::string_view view(const slice<byte>& b) { return std::string_view(reinterpret_cast<const char*>(b.data()), b.size()); }

slice<byte> bytes(std::string_view s) {
    auto out = slice<byte>::make(s.size());
    if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    return out;
}

template <std::size_t N>
slice<byte> bytes(const std::array<std::uint8_t, N>& a) {
    return bytes(std::string_view(reinterpret_cast<const char*>(a.data()), N));
}

gopp::error invalid(std::string msg) { return status::Error(codes::InvalidArgument, msg); }

gopp::error toStatus(const StoreError& e) {
    switch (e.code) {
        case ErrorCode::invalid_argument: return status::Error(codes::InvalidArgument, e.message);
        case ErrorCode::failed_precondition: return status::Error(codes::FailedPrecondition, e.message);
        case ErrorCode::not_found: return status::Error(codes::NotFound, e.message);
        case ErrorCode::resource_exhausted: return status::Error(codes::ResourceExhausted, e.message);
        case ErrorCode::internal: return status::Error(codes::Internal, e.message);
    }
    return status::Error(codes::Internal, e.message);
}

// A digest or fingerprint field: 32 bytes, or INVALID_ARGUMENT naming it.
std::pair<Digest, gopp::error> digestOf(const slice<byte>& b, std::string_view field) {
    auto d = DigestFromBytes(view(b));
    if (!d) return {Digest{}, invalid(std::format("{} must be 32 bytes, not {}", field, b.size()))};
    return {*d, nullptr};
}

std::pair<BuildId, gopp::error> buildOf(const slice<byte>& b) {
    if (b.size() == 0) return {BuildId{}, invalid("build_id is missing")};
    auto id = BuildIdFromBytes(view(b));
    if (!id) return {BuildId{}, invalid(std::format("build_id must be 16 bytes, not {}", b.size()))};
    return {*id, nullptr};
}

std::pair<std::vector<FileEntry>, gopp::error> filesOf(const slice<ptr<v1::FileEntry>>& in) {
    std::vector<FileEntry> out;
    for (const auto& f : in) {
        if (!f) return {{}, invalid("a file entry is empty")};
        if (f->Directory) {
            // An empty directory (CACHE-005): its path and nothing else.
            if (f->Size_ != 0 || f->Executable || f->Hash.size() != 0 || !f->LinkTarget.view().empty()) {
                return {{}, invalid(std::format("the empty directory \"{}\" has a size, hash, executable flag or link target", f->Path.view()))};
            }
            FileEntry d;
            d.path = std::string(f->Path.view());
            d.directory = true;
            out.push_back(std::move(d));
            continue;
        }
        if (!f->LinkTarget.view().empty()) {
            // A symbolic link (CACHE-004): its target, and no content.
            if (f->Size_ != 0 || f->Executable || f->Hash.size() != 0) {
                return {{}, invalid(std::format("the symbolic link \"{}\" has a size, hash or executable flag", f->Path.view()))};
            }
            FileEntry l;
            l.path = std::string(f->Path.view());
            l.link_target = std::string(f->LinkTarget.view());
            out.push_back(std::move(l));
            continue;
        }
        auto [hash, err] = digestOf(f->Hash, "a file's hash");
        if (err) return {{}, err};
        out.push_back(FileEntry{std::string(f->Path.view()), f->Size_, hash, f->Executable});
    }
    return {out, nullptr};
}

std::pair<std::optional<OutputRef>, gopp::error> outputOf(const slice<byte>& digest, std::uint64_t size) {
    if (size == 0) {
        if (digest.size() != 0) return {std::nullopt, invalid("output is set but output_size is 0")};
        return {std::nullopt, nullptr};
    }
    auto [d, err] = digestOf(digest, "output");
    if (err) return {std::nullopt, err};
    return {OutputRef{d, size}, nullptr};
}

std::pair<std::vector<ident::ReadHeader>, gopp::error> headersOf(const slice<ptr<v1::ReadHeader>>& in) {
    std::vector<ident::ReadHeader> out;
    for (const auto& h : in) {
        if (!h) return {{}, invalid("a header is empty")};
        auto [hash, err] = digestOf(h->Hash, "a header's hash");
        if (err) return {{}, err};
        out.push_back(ident::ReadHeader{std::string(h->Path.view()), hash});
    }
    return {out, nullptr};
}

std::pair<std::vector<Digest>, gopp::error> digestsOf(const slice<slice<byte>>& in, std::string_view field) {
    std::vector<Digest> out;
    for (const auto& b : in) {
        auto [d, err] = digestOf(b, field);
        if (err) return {{}, err};
        out.push_back(d);
    }
    return {out, nullptr};
}

template <class T>
std::pair<ptr<T>, gopp::error> fail(gopp::error e) {
    return {nullptr, std::move(e)};
}

}  // namespace

// ---------------------------------------------------------------- Cache

std::pair<ptr<v1::LookupResponse>, gopp::error> CacheServices::Lookup(Ctx, const v1::LookupRequest& in) {
    auto [build, berr] = buildOf(in.BuildId);
    if (berr) return fail<v1::LookupResponse>(berr);
    std::vector<LookupEntry> entries;
    for (const auto& e : in.Entries) {
        if (!e) return fail<v1::LookupResponse>(invalid("a lookup entry is empty"));
        auto [fp, err] = digestOf(e->Fingerprint, "fingerprint");
        if (err) return fail<v1::LookupResponse>(err);
        LookupEntry le{fp, std::nullopt};
        if (e->IncludeMatch) {
            auto [base, err1] = digestOf(e->IncludeMatch->BaseFingerprint, "base_fingerprint");
            if (err1) return fail<v1::LookupResponse>(err1);
            auto [rid, err2] = digestOf(e->IncludeMatch->RecordId, "record_id");
            if (err2) return fail<v1::LookupResponse>(err2);
            le.include_match = IncludeMatch{base, rid};
        }
        entries.push_back(std::move(le));
    }
    auto r = store_.Lookup(build, entries);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::LookupResponse>(toStatus(*e));
    auto out = make_ptr<v1::LookupResponse>();
    for (bool hit : std::get<std::vector<bool>>(r)) out->Hit = append(std::move(out->Hit), hit);
    return {out, nullptr};
}

std::pair<ptr<v1::RenewHoldsResponse>, gopp::error> CacheServices::RenewHolds(Ctx, const v1::RenewHoldsRequest& in) {
    auto [build, berr] = buildOf(in.BuildId);
    if (berr) return fail<v1::RenewHoldsResponse>(berr);
    if (auto e = store_.RenewHolds(build)) return fail<v1::RenewHoldsResponse>(toStatus(*e));
    return {make_ptr<v1::RenewHoldsResponse>(), nullptr};
}

std::pair<ptr<v1::ReleaseHoldsResponse>, gopp::error> CacheServices::ReleaseHolds(Ctx, const v1::ReleaseHoldsRequest& in) {
    auto [build, berr] = buildOf(in.BuildId);
    if (berr) return fail<v1::ReleaseHoldsResponse>(berr);
    auto [fps, err] = digestsOf(in.Fingerprints, "fingerprint");
    if (err) return fail<v1::ReleaseHoldsResponse>(err);
    if (auto e = store_.ReleaseHolds(build, fps, in.All)) return fail<v1::ReleaseHoldsResponse>(toStatus(*e));
    return {make_ptr<v1::ReleaseHoldsResponse>(), nullptr};
}

std::pair<ptr<v1::Artifact>, gopp::error> CacheServices::GetArtifact(Ctx, const v1::GetArtifactRequest& in) {
    auto [fp, err] = digestOf(in.Fingerprint, "fingerprint");
    if (err) return fail<v1::Artifact>(err);
    auto r = store_.GetArtifact(fp);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::Artifact>(toStatus(*e));
    const auto& a = std::get<SharedArtifact>(r);
    auto out = make_ptr<v1::Artifact>();
    out->Fingerprint = bytes(a.fingerprint);
    for (const auto& f : a.files) {
        auto e = make_ptr<v1::FileEntry>();
        e->Path = string(f.path);
        if (f.IsLink()) {
            e->LinkTarget = string(f.link_target);  // CACHE-004
        } else if (f.IsDirectory()) {
            e->Directory = true;  // CACHE-005
        } else {
            e->Size_ = f.size;
            e->Executable = f.executable;
            e->Hash = bytes(f.hash);
        }
        out->Files = append(std::move(out->Files), e);
    }
    out->Root = bytes(a.root);
    if (a.output) {
        out->Output = bytes(a.output->digest);
        out->OutputSize = a.output->size;
    }
    return {out, nullptr};
}

std::pair<ptr<v1::PutArtifactResponse>, gopp::error> CacheServices::PutArtifact(Ctx, const v1::PutArtifactRequest& in) {
    auto [fp, err] = digestOf(in.Fingerprint, "fingerprint");
    if (err) return fail<v1::PutArtifactResponse>(err);
    auto [files, ferr] = filesOf(in.Files);
    if (ferr) return fail<v1::PutArtifactResponse>(ferr);
    auto [output, oerr] = outputOf(in.Output, in.OutputSize);
    if (oerr) return fail<v1::PutArtifactResponse>(oerr);
    std::uint64_t size = output ? output->size : 0;
    for (const auto& f : files) size += f.size;
    auto r = store_.PutArtifact(fp, std::move(files), output);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::PutArtifactResponse>(toStatus(*e));
    auto out = make_ptr<v1::PutArtifactResponse>();
    out->AlreadyPresent = std::get<bool>(r);
    if (!out->AlreadyPresent && log_) log_(std::format("published artifact {} ({} bytes)", ident::Hex(fp), size));
    return {out, nullptr};
}

std::pair<ptr<v1::GetIncludeRecordsResponse>, gopp::error> CacheServices::GetIncludeRecords(Ctx, const v1::GetIncludeRecordsRequest& in) {
    auto [base, err] = digestOf(in.BaseFingerprint, "base_fingerprint");
    if (err) return fail<v1::GetIncludeRecordsResponse>(err);
    auto r = store_.GetIncludeRecords(base);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::GetIncludeRecordsResponse>(toStatus(*e));
    auto out = make_ptr<v1::GetIncludeRecordsResponse>();
    for (const auto& rec : std::get<std::vector<SharedIncludeRecord>>(r)) {
        auto m = make_ptr<v1::IncludeRecord>();
        m->Id = bytes(rec.id);
        for (const auto& h : rec.headers) {
            auto hm = make_ptr<v1::ReadHeader>();
            hm->Path = string(h.path);
            hm->Hash = bytes(h.hash);
            m->Headers = append(std::move(m->Headers), hm);
        }
        out->Records = append(std::move(out->Records), m);
    }
    return {out, nullptr};
}

std::pair<ptr<v1::AddIncludeRecordsResponse>, gopp::error> CacheServices::AddIncludeRecords(Ctx, const v1::AddIncludeRecordsRequest& in) {
    std::vector<NewIncludeRecord> records;
    for (const auto& r : in.Records) {
        if (!r) return fail<v1::AddIncludeRecordsResponse>(invalid("an include record is empty"));
        auto [base, err] = digestOf(r->BaseFingerprint, "base_fingerprint");
        if (err) return fail<v1::AddIncludeRecordsResponse>(err);
        auto [headers, herr] = headersOf(r->Headers);
        if (herr) return fail<v1::AddIncludeRecordsResponse>(herr);
        records.push_back(NewIncludeRecord{base, std::move(headers)});
    }
    if (auto e = store_.AddIncludeRecords(records)) return fail<v1::AddIncludeRecordsResponse>(toStatus(*e));
    return {make_ptr<v1::AddIncludeRecordsResponse>(), nullptr};
}

// Nix store paths (DIST-005).
std::pair<ptr<v1::GetNixPathsResponse>, gopp::error> CacheServices::GetNixPaths(Ctx, const v1::GetNixPathsRequest& in) {
    std::vector<std::string> names;
    for (const auto& n : in.Names) names.emplace_back(n.view());
    auto r = store_.GetNixPaths(names);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::GetNixPathsResponse>(toStatus(*e));
    auto out = make_ptr<v1::GetNixPathsResponse>();
    for (const auto& p : std::get<std::vector<NixPathRecord>>(r)) {
        auto m = make_ptr<v1::NixPath>();
        m->Name = string(p.name);
        m->NarObject = bytes(p.nar_object);
        m->NarHash = string(p.nar_hash);
        m->NarSize = p.nar_size;
        for (const auto& ref : p.references) m->References = append(std::move(m->References), string(ref));
        out->Paths = append(std::move(out->Paths), m);
    }
    return {out, nullptr};
}

namespace {

// A session artifact's key (ENGINE-016), or INVALID_ARGUMENT.
std::pair<SessionKey, gopp::error> sessionKeyOf(const ptr<v1::SessionArtifactKey>& k) {
    if (!k) return {SessionKey{}, invalid("key is missing")};
    auto [build, berr] = buildOf(k->BuildId);
    if (berr) return {SessionKey{}, berr};
    return {SessionKey{build, std::string(k->TaskInstance.view()), std::string(k->Artifact.view())}, nullptr};
}

}  // namespace

std::pair<ptr<v1::PutSessionArtifactResponse>, gopp::error> CacheServices::PutSessionArtifact(Ctx, const v1::PutSessionArtifactRequest& in) {
    auto [key, kerr] = sessionKeyOf(in.Key);
    if (kerr) return fail<v1::PutSessionArtifactResponse>(kerr);
    auto [files, ferr] = filesOf(in.Files);
    if (ferr) return fail<v1::PutSessionArtifactResponse>(ferr);
    const std::size_t count = files.size();
    if (auto e = store_.PutSessionArtifact(key, std::move(files))) return fail<v1::PutSessionArtifactResponse>(toStatus(*e));
    if (log_) log_(std::format("stored {} files of the session artifact {} of {} ({})", count, key.artifact, key.task_instance, in.Job.view()));
    return {make_ptr<v1::PutSessionArtifactResponse>(), nullptr};
}

std::pair<ptr<v1::SessionArtifact>, gopp::error> CacheServices::GetSessionArtifact(Ctx, const v1::GetSessionArtifactRequest& in) {
    auto [key, kerr] = sessionKeyOf(in.Key);
    if (kerr) return fail<v1::SessionArtifact>(kerr);
    auto r = store_.GetSessionArtifact(key);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::SessionArtifact>(toStatus(*e));
    auto out = make_ptr<v1::SessionArtifact>();
    auto k = make_ptr<v1::SessionArtifactKey>();
    k->BuildId = bytes(key.build);
    k->TaskInstance = string(key.task_instance);
    k->Artifact = string(key.artifact);
    out->Key = k;
    for (const auto& f : std::get<std::vector<FileEntry>>(r)) {
        auto e = make_ptr<v1::FileEntry>();
        e->Path = string(f.path);
        if (f.IsLink()) {
            e->LinkTarget = string(f.link_target);  // CACHE-004
        } else if (f.IsDirectory()) {
            e->Directory = true;  // CACHE-005
        } else {
            e->Size_ = f.size;
            e->Executable = f.executable;
            e->Hash = bytes(f.hash);
        }
        out->Files = append(std::move(out->Files), e);
    }
    return {out, nullptr};
}

std::pair<ptr<v1::PutNixPathsResponse>, gopp::error> CacheServices::PutNixPaths(Ctx, const v1::PutNixPathsRequest& in) {
    std::vector<NixPathRecord> paths;
    for (const auto& p : in.Paths) {
        if (!p) return fail<v1::PutNixPathsResponse>(invalid("a Nix store path is empty"));
        auto [d, err] = digestOf(p->NarObject, "nar_object");
        if (err) return fail<v1::PutNixPathsResponse>(err);
        NixPathRecord r;
        r.name = std::string(p->Name.view());
        r.nar_object = d;
        r.nar_hash = std::string(p->NarHash.view());
        r.nar_size = p->NarSize;
        for (const auto& ref : p->References) r.references.emplace_back(ref.view());
        paths.push_back(std::move(r));
    }
    std::size_t n = paths.size();
    if (auto e = store_.PutNixPaths(std::move(paths))) return fail<v1::PutNixPathsResponse>(toStatus(*e));
    if (n > 0 && log_) log_(std::format("published {} Nix store paths", n));
    return {make_ptr<v1::PutNixPathsResponse>(), nullptr};
}

// ---------------------------------------------------------- ObjectStore

std::pair<ptr<v1::FindMissingResponse>, gopp::error> CacheServices::FindMissing(Ctx, const v1::FindMissingRequest& in) {
    auto [build, berr] = buildOf(in.BuildId);
    if (berr) return fail<v1::FindMissingResponse>(berr);
    auto [digests, err] = digestsOf(in.Digests, "digest");
    if (err) return fail<v1::FindMissingResponse>(err);
    auto r = store_.FindMissing(build, digests);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::FindMissingResponse>(toStatus(*e));
    auto out = make_ptr<v1::FindMissingResponse>();
    for (const auto& d : std::get<std::vector<Digest>>(r)) out->Missing = append(std::move(out->Missing), bytes(d));
    return {out, nullptr};
}

std::pair<ptr<v1::PutObjectsResponse>, gopp::error> CacheServices::PutObjects(Ctx, const v1::PutObjectsRequest& in) {
    auto [build, berr] = buildOf(in.BuildId);
    if (berr) return fail<v1::PutObjectsResponse>(berr);
    std::vector<Object> objects;
    for (const auto& o : in.Objects) {
        if (!o) return fail<v1::PutObjectsResponse>(invalid("an object is empty"));
        auto [d, err] = digestOf(o->Digest, "digest");
        if (err) return fail<v1::PutObjectsResponse>(err);
        ObjectKind kind;
        if (o->Kind == v1::ObjectKind::OBJECT_KIND_FILE) kind = ObjectKind::file;
        else if (o->Kind == v1::ObjectKind::OBJECT_KIND_TREE) kind = ObjectKind::tree;
        else return fail<v1::PutObjectsResponse>(invalid(std::format("object {} has no kind", ident::Hex(d))));
        objects.push_back(Object{d, kind, std::string(view(o->Content))});
    }
    if (auto e = store_.PutObjects(build, objects)) return fail<v1::PutObjectsResponse>(toStatus(*e));
    return {make_ptr<v1::PutObjectsResponse>(), nullptr};
}

gopp::error CacheServices::WriteObject(ptr<grpc::ClientStreamingServer<v1::WriteObjectRequest, v1::WriteObjectResponse>> stream) {
    auto [first, rerr] = stream->Recv();
    if (rerr == io::EOF_) return invalid("WriteObject needs a first message naming the object");
    if (rerr) return rerr;
    auto [build, berr] = buildOf(first->BuildId);
    if (berr) return berr;
    auto [digest, derr] = digestOf(first->Digest, "digest");
    if (derr) return derr;
    if (first->Data.size() != 0) return invalid("the first message of WriteObject carries no data");
    auto w = store_.WriteObject(build, digest, first->Size_);
    if (auto* e = std::get_if<StoreError>(&w)) return toStatus(*e);
    auto& writer = std::get<std::unique_ptr<ObjectWriter>>(w);
    v1::WriteObjectResponse res;
    if (writer->AlreadyPresent()) {
        res.AlreadyPresent = true;
        return stream->SendAndClose(res);
    }
    for (;;) {
        auto [m, err] = stream->Recv();
        if (err == io::EOF_) break;
        if (err) return err;  // an interrupted stream stores nothing
        if (auto e = writer->Write(view(m->Data))) return toStatus(*e);
    }
    auto done = writer->Finish();
    if (auto* e = std::get_if<StoreError>(&done)) return toStatus(*e);
    res.AlreadyPresent = std::get<bool>(done);
    return stream->SendAndClose(res);
}

std::pair<ptr<v1::GetObjectsResponse>, gopp::error> CacheServices::GetObjects(Ctx, const v1::GetObjectsRequest& in) {
    auto [digests, err] = digestsOf(in.Digests, "digest");
    if (err) return fail<v1::GetObjectsResponse>(err);
    auto r = store_.GetObjects(digests);
    if (auto* e = std::get_if<StoreError>(&r)) return fail<v1::GetObjectsResponse>(toStatus(*e));
    auto& got = std::get<SharedStore::GetObjectsResult>(r);
    auto out = make_ptr<v1::GetObjectsResponse>();
    for (const auto& o : got.objects) {
        auto m = make_ptr<v1::Object>();
        m->Digest = bytes(o.digest);
        m->Kind = o.kind == ObjectKind::tree ? v1::ObjectKind::OBJECT_KIND_TREE : v1::ObjectKind::OBJECT_KIND_FILE;
        m->Content = bytes(o.content);
        out->Objects = append(std::move(out->Objects), m);
    }
    for (const auto& d : got.missing) out->Missing = append(std::move(out->Missing), bytes(d));
    return {out, nullptr};
}

gopp::error CacheServices::ReadObject(const v1::ReadObjectRequest& in, ptr<grpc::ServerStreamingServer<v1::ReadObjectResponse>> stream) {
    auto [digest, err] = digestOf(in.Digest, "digest");
    if (err) return err;
    auto r = store_.ReadObject(digest);
    if (auto* e = std::get_if<StoreError>(&r)) return toStatus(*e);
    auto& reader = std::get<std::unique_ptr<ObjectReader>>(r);
    for (;;) {
        auto chunk = reader->Next(MaxChunk);
        if (auto* e = std::get_if<StoreError>(&chunk)) return toStatus(*e);
        const auto& data = std::get<std::string>(chunk);
        if (data.empty()) return nullptr;
        v1::ReadObjectResponse m;
        m.Data = bytes(data);
        if (auto serr = stream->Send(m)) return serr;
    }
}

// ---------------------------------------------------------- Interceptors

bool IsWriteMethod(std::string_view full_method) {
    return full_method == v1::Cache_PutArtifact_FullMethodName || full_method == v1::Cache_AddIncludeRecords_FullMethodName ||
           full_method == v1::Cache_PutNixPaths_FullMethodName || full_method == v1::Cache_PutSessionArtifact_FullMethodName;
}

namespace {

// Checks the call's token and role; then runs the call and logs it if it
// was refused.
template <class F>
gopp::error guarded(sec::Verifier& verifier, const ServerLog& log, const Ctx& ctx, std::string_view method, F&& call) {
    auto auth = sec::Authenticate(verifier, ctx);
    gopp::error err = auth.err;
    if (!err && auth.identity->role == sec::Role::inspect) {
        // An inspect token only lists the cluster (SEC-001 rule 10, DIST-008).
        err = status::Errorf(codes::PermissionDenied, "an inspect token can't use the shared cache: {} needs a developer, ci or worker token",
                             method);
    } else if (!err && auth.identity->role == sec::Role::developer && IsWriteMethod(method)) {
        err = status::Errorf(codes::PermissionDenied, "a {} token can't write to the shared cache: {} needs a ci or worker token",
                             sec::RoleName(auth.identity->role), method);
    }
    if (!err) err = call();
    codes::Code code = status::Code(err);
    if (code != codes::OK && code != codes::NotFound && log) {
        log(std::format("refused {} {} token {} from {}", method, sec::CodeName(code), auth.token_id.value_or("-"),
                        sec::PeerOf(ctx).empty() ? "-" : sec::PeerOf(ctx)));
    }
    return err;
}

}  // namespace

Interceptors CacheInterceptors(sec::Verifier& verifier, ServerLog log) {
    Interceptors out;
    out.unary = [&verifier, log](Ctx ctx, const proto::Message& req, const grpc::UnaryServerInfo& info,
                                 const grpc::UnaryHandler& handler) -> std::pair<ptr<proto::Message>, gopp::error> {
        ptr<proto::Message> reply;
        gopp::error err = guarded(verifier, log, ctx, info.FullMethod.view(), [&]() -> gopp::error {
            auto [r, e] = handler(ctx, req);
            reply = r;
            return e;
        });
        if (err) return {nullptr, err};
        return {reply, nullptr};
    };
    out.stream = [&verifier, log](ptr<object> srv, ptr<grpc::ServerStream> stream, const grpc::StreamServerInfo& info,
                                  const grpc::StreamHandler& handler) -> gopp::error {
        return guarded(verifier, log, stream->Context(), info.FullMethod.view(), [&] { return handler(srv, stream); });
    };
    return out;
}

}  // namespace jolt::cache

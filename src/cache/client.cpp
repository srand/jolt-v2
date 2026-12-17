#include "cache/client.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"
#include "sec/client.hpp"
#include "sec/grpc.hpp"

#include "cache_grpc.pb.hpp"

#include <gopp/context.hpp>
#include <gopp/errors.hpp>
#include <gopp/io.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/proto.hpp>
#include <gopp/runtime.hpp>
#include <gopp/syscall.hpp>
#include <gopp/time.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <random>
#include <set>

namespace jolt::cache {

namespace pb = jolt::cache::v1;
namespace codes = gopp::grpc::codes;
namespace status = gopp::grpc::status;
using namespace gopp;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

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

CallError errorOf(const gopp::error& err) {
    if (!err) return {};
    auto s = status::Convert(err);
    return CallError{s->Code(), std::string(s->Message().view())};
}

CallError protocolError(std::string msg) { return CallError{codes::Internal, std::move(msg)}; }

// "https://host[:port][/]" to "host:port".
std::variant<std::string, std::string> targetOf(const std::string& url) {
    constexpr std::string_view scheme = "https://";
    if (!url.starts_with(scheme)) return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{}: the url isn't https", url));
    std::string rest = url.substr(scheme.size());
    while (rest.ends_with("/")) rest.pop_back();
    if (rest.empty() || rest.find('/') != std::string::npos) {
        return std::variant<std::string, std::string>(std::in_place_index<1>, std::format("{}: the url must be https://<host>[:<port>]", url));
    }
    // A port unless the host is an IPv6 literal without one.
    bool hasPort = rest.starts_with("[") ? rest.find("]:") != std::string::npos : rest.find(':') != std::string::npos;
    if (!hasPort) rest += ":443";
    return std::variant<std::string, std::string>(std::in_place_index<0>, rest);
}

std::optional<std::string> readFile(const std::string& p) {
    auto [data, err] = os::ReadFile(p);
    if (err) return std::nullopt;
    return std::string(asStringView(data));
}

// A downloaded file's mode: owner-only, executable if its flag says so.
void setMode(const std::string& p, bool executable) { (void)os::Chmod(p, executable ? 0700 : 0600); }

// strerror's message for a system call's error, as std::error_code gave it.
std::string message(const gopp::error& err) {
    if (!err) return {};
    if (const auto* e = errors::As<syscall::Errno>(err)) return std::generic_category().message(e->Code);
    return std::string(err->Error().view());
}

// Copies the file from to to, replacing it, with from's permissions, as
// std::filesystem::copy_file with overwrite_existing did.
gopp::error copyFile(const std::string& from, const std::string& to) {
    auto [in, err] = os::Open(from);
    if (err) return err;
    auto [fi, serr] = in->Stat();
    if (serr) return serr;
    auto [out, oerr] = os::OpenFile(to, os::O_WRONLY_ | os::O_CREATE_ | os::O_TRUNC_, 0200);
    if (oerr) return oerr;
    if (auto e = out->Chmod(fi->Mode() & (os::ModePerm | os::ModeSetuid | os::ModeSetgid | os::ModeSticky))) return e;
    auto [n, cerr] = io::Copy(*out, *in);
    (void)n;
    auto clerr = out->Close();
    return cerr ? cerr : clerr;
}

// Cancels a streamed call's context when no message has passed for the
// timeout (CACHE-002): Progress after each message, Stop when it ends.
class Watchdog {
public:
    Watchdog(time::Duration timeout, ptr<context::Context> parent = nullptr) : timeout_(timeout), parent_(parent) {
        auto [ctx, cancel] = context::WithCancel(parent ? parent : context::Background());
        ctx_ = ctx;
        cancel_ = cancel;
        last_->store(time::Now().UnixNano());
        auto last = last_;
        auto stopped = stopped_;
        auto fired = fired_;
        auto c = cancel_;
        std::int64_t limit = timeout.Nanoseconds();
        time::Duration step = std::min(timeout / 10, time::Duration(100 * time::Millisecond));
        if (step.Nanoseconds() <= 0) step = time::Millisecond;
        gopp::go([last, stopped, fired, c, limit, step] {
            while (!stopped->load()) {
                time::Sleep(step);
                if (stopped->load()) break;
                if (time::Now().UnixNano() - last->load() > limit) {
                    fired->store(true);
                    c();
                    break;
                }
            }
        });
    }
    ~Watchdog() { Stop(); }
    ptr<context::Context> Context() const { return ctx_; }
    void Progress() { last_->store(time::Now().UnixNano()); }
    void Stop() {
        if (!stopped_->exchange(true)) cancel_();
    }
    // The call's error, as DEADLINE_EXCEEDED if the watchdog ended it.
    CallError Error(const gopp::error& err) const {
        if (parent_ && parent_->Err()) return CallError{codes::Canceled, "cancelled"};
        if (fired_->load()) {
            return CallError{codes::DeadlineExceeded, std::format("no message for {} ms", timeout_.Nanoseconds() / 1000000)};
        }
        return errorOf(err);
    }

private:
    time::Duration timeout_;
    ptr<context::Context> parent_;
    ptr<context::Context> ctx_;
    context::CancelFunc cancel_;
    std::shared_ptr<std::atomic<std::int64_t>> last_ = std::make_shared<std::atomic<std::int64_t>>(0);
    std::shared_ptr<std::atomic<bool>> stopped_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> fired_ = std::make_shared<std::atomic<bool>>(false);
};

}  // namespace

BuildId NewBuildId() {
    std::random_device rd;
    BuildId id{};
    for (auto& b : id) b = static_cast<std::uint8_t>(rd());
    return id;
}

std::string CallError::String() const { return std::format("{}: {}", sec::CodeName(code), message); }

Failure FailureOf(const CallError& e, bool write) {
    switch (e.code) {
        case codes::OK: return Failure::none;
        case codes::Unavailable:
        case codes::Internal:
        case codes::Unknown:
        case codes::DataLoss:
        case codes::DeadlineExceeded: return Failure::unreachable;
        case codes::Unauthenticated: return Failure::token_refused;
        case codes::PermissionDenied: return write ? Failure::failed : Failure::token_refused;
        default: return Failure::failed;
    }
}

struct Client::Impl {
    ptr<grpc::ClientConn> cc;
    ptr<pb::CacheClient> cache;
    ptr<pb::ObjectStoreClient> objects;
    time::Duration timeout;

    // A unary call that fails as DEADLINE_EXCEEDED without an answer within
    // the timeout (CACHE-002). It runs in a fiber of its own, with its own
    // copy of the request, so that the caller gets its answer in time even
    // while a connection or TLS handshake doesn't heed the context; a call
    // left behind ends on its own.
    // With a parent, it ends at once as CANCELLED when the parent is done.
    template <class Req, class F>
    auto unary(const Req& in, F call, ptr<context::Context> parent = nullptr) {
        using R = decltype(call(ptr<context::Context>{}, in));
        auto req = std::make_shared<Req>(in);
        auto [ctx, cancel] = context::WithTimeout(parent ? parent : context::Background(), timeout);
        auto done = make_chan<R>(1);
        gopp::go([req, ctx, call, done]() mutable { done.send(call(ctx, *req)); });
        R out;
        bool late = false;
        bool cancelled = false;
        if (parent) {
            select(recv(done, [&](R r) { out = std::move(r); }), recv(time::After(timeout), [&](time::Time) { late = true; }),
                   recv(parent->Done(), [&](empty) { cancelled = true; }));
        } else {
            select(recv(done, [&](R r) { out = std::move(r); }), recv(time::After(timeout), [&](time::Time) { late = true; }));
        }
        cancel();
        if (cancelled || (parent && parent->Err())) out.second = status::Errorf(codes::Canceled, "cancelled");
        else if (late) out.second = status::Errorf(codes::DeadlineExceeded, "no answer within {} ms", timeout.Nanoseconds() / 1000000);
        return out;
    }
};

std::variant<std::unique_ptr<Client>, std::string> Client::Dial(const ClientOptions& options) {
    auto target = targetOf(options.url);
    if (target.index() == 1) return std::get<1>(target);
    auto tlsConfig = sec::ClientTLS(options.ca_pem);
    if (auto* e = std::get_if<std::string>(&tlsConfig)) return std::format("the ca: {}", *e);
    std::unique_ptr<Client> c(new Client());
    c->url_ = options.url;
    c->impl_ = std::make_unique<Impl>();
    grpc::dialOptions d;
    grpc::WithTransportCredentials(grpc::credentials::NewTLS(std::get<tls::Config>(tlsConfig))).apply(d);
    if (!options.token.empty()) grpc::WithPerRPCCredentials(sec::BearerCredentials(options.token)).apply(d);
    c->impl_->cc = make_ptr<grpc::ClientConn>(string(std::get<0>(target)), std::move(d));
    c->impl_->cache = pb::NewCacheClient(c->impl_->cc);
    c->impl_->objects = pb::NewObjectStoreClient(c->impl_->cc);
    c->impl_->timeout = time::Duration(options.timeout);
    return c;
}

Client::~Client() {
    if (impl_ && impl_->cc) impl_->cc->Close();
}

// ---------------------------------------------------------------- Cache

Client::Result<std::vector<bool>> Client::Lookup(const BuildId& build, const std::vector<LookupEntry>& entries, ptr<context::Context> cctx) {
    std::vector<bool> hits;
    for (std::size_t off = 0; off < entries.size(); off += MaxLookupEntries) {
        pb::LookupRequest req;
        req.BuildId = bytes(build);
        std::size_t end = std::min(entries.size(), off + MaxLookupEntries);
        for (std::size_t i = off; i < end; ++i) {
            auto e = make_ptr<pb::LookupEntry>();
            e->Fingerprint = bytes(entries[i].fingerprint);
            if (entries[i].include_match) {
                e->IncludeMatch = make_ptr<pb::IncludeMatch>();
                e->IncludeMatch->BaseFingerprint = bytes(entries[i].include_match->base);
                e->IncludeMatch->RecordId = bytes(entries[i].include_match->record_id);
            }
            req.Entries = append(std::move(req.Entries), e);
        }
        auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->Lookup(ctx, r); }, cctx);
        if (err) return errorOf(err);
        if (res->Hit.size() != end - off) return protocolError("the lookup's answer has the wrong number of entries");
        for (bool h : res->Hit) hits.push_back(h);
    }
    return hits;
}

CallError Client::RenewHolds(const BuildId& build) {
    pb::RenewHoldsRequest req;
    req.BuildId = bytes(build);
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->RenewHolds(ctx, r); });
    return errorOf(err);
}

CallError Client::ReleaseHolds(const BuildId& build, const std::vector<Digest>& fingerprints, bool all) {
    pb::ReleaseHoldsRequest req;
    req.BuildId = bytes(build);
    for (const auto& f : fingerprints) req.Fingerprints = append(std::move(req.Fingerprints), bytes(f));
    req.All = all;
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->ReleaseHolds(ctx, r); });
    return errorOf(err);
}

Client::Result<SharedArtifact> Client::GetArtifact(const Digest& fingerprint, ptr<context::Context> cctx) {
    pb::GetArtifactRequest req;
    req.Fingerprint = bytes(fingerprint);
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->GetArtifact(ctx, r); }, cctx);
    if (err) return errorOf(err);
    SharedArtifact a;
    a.fingerprint = fingerprint;
    for (const auto& f : res->Files) {
        if (!f) return protocolError("the artifact's manifest has an empty file entry");
        if (f->Directory) {
            // An empty directory: its path alone (CACHE-005).
            if (f->Size_ != 0 || f->Executable || f->Hash.size() != 0 || !f->LinkTarget.view().empty()) {
                return protocolError(std::format("the artifact's empty directory {} has a size, hash, executable flag or link target", f->Path.view()));
            }
            FileEntry d;
            d.path = std::string(f->Path.view());
            d.directory = true;
            a.files.push_back(std::move(d));
            continue;
        }
        if (!f->LinkTarget.view().empty()) {
            // A symbolic link: its target, no content (CACHE-004).
            FileEntry l;
            l.path = std::string(f->Path.view());
            l.link_target = std::string(f->LinkTarget.view());
            a.files.push_back(std::move(l));
            continue;
        }
        auto h = DigestFromBytes(view(f->Hash));
        if (!h) return protocolError(std::format("the artifact's file {} has no valid hash", f->Path.view()));
        a.files.push_back(FileEntry{std::string(f->Path.view()), f->Size_, *h, f->Executable});
    }
    if (auto r = DigestFromBytes(view(res->Root))) a.root = *r;
    if (res->OutputSize > 0) {
        auto o = DigestFromBytes(view(res->Output));
        if (!o) return protocolError("the artifact's output has no valid digest");
        a.output = OutputRef{*o, res->OutputSize};
    }
    return a;
}

Client::Result<bool> Client::PutArtifact(const Digest& fingerprint, const std::vector<FileEntry>& files, std::optional<OutputRef> output) {
    pb::PutArtifactRequest req;
    req.Fingerprint = bytes(fingerprint);
    for (const auto& f : files) {
        auto e = make_ptr<pb::FileEntry>();
        e->Path = string(f.path);
        if (f.IsLink()) {
            e->LinkTarget = string(f.link_target);  // size, executable and hash unset (CACHE-004)
        } else if (f.IsDirectory()) {
            e->Directory = true;  // its path alone (CACHE-005)
        } else {
            e->Size_ = f.size;
            e->Executable = f.executable;
            e->Hash = bytes(f.hash);
        }
        req.Files = append(std::move(req.Files), e);
    }
    if (output && output->size > 0) {
        req.Output = bytes(output->digest);
        req.OutputSize = output->size;
    }
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->PutArtifact(ctx, r); });
    if (err) return errorOf(err);
    return res->AlreadyPresent;
}

namespace {

pb::SessionArtifactKey sessionKey(const SessionKey& key);

}  // namespace

CallError Client::PutSessionArtifact(const SessionKey& key, const std::string& job, const std::vector<FileEntry>& files) {
    pb::PutSessionArtifactRequest req;
    req.Key = make_ptr<pb::SessionArtifactKey>(sessionKey(key));
    req.Job = string(job);
    for (const auto& f : files) {
        auto e = make_ptr<pb::FileEntry>();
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
        req.Files = append(std::move(req.Files), e);
    }
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->PutSessionArtifact(ctx, r); });
    (void)res;
    if (err) return errorOf(err);
    return {};
}

Client::Result<std::vector<FileEntry>> Client::GetSessionArtifact(const SessionKey& key, ptr<context::Context> cctx) {
    pb::GetSessionArtifactRequest req;
    req.Key = make_ptr<pb::SessionArtifactKey>(sessionKey(key));
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->GetSessionArtifact(ctx, r); }, cctx);
    if (err) return errorOf(err);
    std::vector<FileEntry> out;
    for (const auto& f : res->Files) {
        if (!f) return protocolError("the session artifact has an empty file entry");
        if (f->Directory) {
            FileEntry d;
            d.path = std::string(f->Path.view());
            d.directory = true;
            out.push_back(std::move(d));
            continue;
        }
        if (!f->LinkTarget.view().empty()) {
            FileEntry l;
            l.path = std::string(f->Path.view());
            l.link_target = std::string(f->LinkTarget.view());
            out.push_back(std::move(l));
            continue;
        }
        auto h = DigestFromBytes(view(f->Hash));
        if (!h) return protocolError(std::format("the session artifact's file {} has no valid hash", f->Path.view()));
        out.push_back(FileEntry{std::string(f->Path.view()), f->Size_, *h, f->Executable});
    }
    return out;
}

namespace {

pb::SessionArtifactKey sessionKey(const SessionKey& key) {
    pb::SessionArtifactKey k;
    k.BuildId = bytes(key.build);
    k.TaskInstance = string(key.task_instance);
    k.Artifact = string(key.artifact);
    return k;
}

}  // namespace

Client::Result<std::vector<SharedIncludeRecord>> Client::GetIncludeRecords(const Digest& base) {
    pb::GetIncludeRecordsRequest req;
    req.BaseFingerprint = bytes(base);
    auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->GetIncludeRecords(ctx, r); });
    if (err) return errorOf(err);
    std::vector<SharedIncludeRecord> out;
    for (const auto& r : res->Records) {
        if (!r) continue;
        SharedIncludeRecord rec;
        auto id = DigestFromBytes(view(r->Id));
        if (!id) return protocolError("an include record has no valid id");
        rec.id = *id;
        for (const auto& h : r->Headers) {
            if (!h) continue;
            auto d = DigestFromBytes(view(h->Hash));
            if (!d) return protocolError("an include record's header has no valid hash");
            rec.headers.push_back(ident::ReadHeader{std::string(h->Path.view()), *d});
        }
        out.push_back(std::move(rec));
    }
    return out;
}

CallError Client::AddIncludeRecords(const std::vector<NewIncludeRecord>& records) {
    std::size_t off = 0;
    do {
        // At most MaxAddIncludeRecords records, in a message below
        // MaxMessage (contracts/cache.proto); a record is sent even if it
        // is alone over it, for the server to refuse.
        pb::AddIncludeRecordsRequest req;
        std::size_t end = off;
        std::size_t size = 0;
        while (end < records.size() && end - off < MaxAddIncludeRecords) {
            auto r = make_ptr<pb::NewIncludeRecord>();
            r->BaseFingerprint = bytes(records[end].base);
            for (const auto& h : records[end].headers) {
                auto m = make_ptr<pb::ReadHeader>();
                m->Path = string(h.path);
                m->Hash = bytes(h.hash);
                r->Headers = append(std::move(r->Headers), m);
            }
            std::size_t n = static_cast<std::size_t>(gopp::proto::Size(*r)) + 6;  // with its tag and length
            if (end > off && size + n > MaxMessage - MessageReserve) break;
            req.Records = append(std::move(req.Records), r);
            size += n;
            ++end;
        }
        auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->AddIncludeRecords(ctx, r); });
        if (err) return errorOf(err);
        off = end;
    } while (off < records.size());
    return {};
}

// Nix store paths (DIST-005): names in batches of 256, well below the
// contract's 1024, so that the records with their references stay below
// MaxMessage.
Client::Result<std::vector<NixPathRecord>> Client::GetNixPaths(const std::vector<std::string>& names) {
    constexpr std::size_t batch = 256;
    std::vector<NixPathRecord> out;
    for (std::size_t off = 0; off < names.size(); off += batch) {
        pb::GetNixPathsRequest req;
        std::size_t end = std::min(names.size(), off + batch);
        for (std::size_t i = off; i < end; ++i) req.Names = append(std::move(req.Names), string(names[i]));
        auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->GetNixPaths(ctx, r); });
        if (err) return errorOf(err);
        for (const auto& p : res->Paths) {
            if (!p) continue;
            NixPathRecord r;
            auto d = DigestFromBytes(view(p->NarObject));
            if (!d) return protocolError("a Nix store path has no valid NAR object digest");
            r.name = std::string(p->Name.view());
            r.nar_object = *d;
            r.nar_hash = std::string(p->NarHash.view());
            r.nar_size = p->NarSize;
            for (const auto& ref : p->References) r.references.emplace_back(ref.view());
            out.push_back(std::move(r));
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return out;
}

CallError Client::PutNixPaths(const std::vector<NixPathRecord>& paths) {
    std::size_t off = 0;
    do {
        // At most MaxNixPaths, in a message below MaxMessage; a record is
        // sent even if it is alone over it, for the server to refuse.
        pb::PutNixPathsRequest req;
        std::size_t end = off;
        std::size_t size = 0;
        while (end < paths.size() && end - off < MaxNixPaths) {
            const auto& p = paths[end];
            auto m = make_ptr<pb::NixPath>();
            m->Name = string(p.name);
            m->NarObject = bytes(p.nar_object);
            m->NarHash = string(p.nar_hash);
            m->NarSize = p.nar_size;
            for (const auto& ref : p.references) m->References = append(std::move(m->References), string(ref));
            std::size_t n = static_cast<std::size_t>(gopp::proto::Size(*m)) + 6;  // with its tag and length
            if (end > off && size + n > MaxMessage - MessageReserve) break;
            req.Paths = append(std::move(req.Paths), m);
            size += n;
            ++end;
        }
        auto [res, err] = impl_->unary(req, [c = impl_->cache](ptr<context::Context> ctx, const auto& r) { return c->PutNixPaths(ctx, r); });
        if (err) return errorOf(err);
        off = end;
    } while (off < paths.size());
    return {};
}

// ---------------------------------------------------------- ObjectStore

Client::Result<std::vector<Digest>> Client::FindMissing(const BuildId& build, const std::vector<Digest>& digests) {
    std::vector<Digest> missing;
    for (std::size_t off = 0; off < digests.size(); off += MaxFindMissingDigests) {
        pb::FindMissingRequest req;
        req.BuildId = bytes(build);
        std::size_t end = std::min(digests.size(), off + MaxFindMissingDigests);
        for (std::size_t i = off; i < end; ++i) req.Digests = append(std::move(req.Digests), bytes(digests[i]));
        auto [res, err] = impl_->unary(req, [c = impl_->objects](ptr<context::Context> ctx, const auto& r) { return c->FindMissing(ctx, r); });
        if (err) return errorOf(err);
        for (const auto& m : res->Missing) {
            auto d = DigestFromBytes(view(m));
            if (!d) return protocolError("FindMissing answered an invalid digest");
            missing.push_back(*d);
        }
    }
    return missing;
}

CallError Client::PutObjects(const BuildId& build, const std::vector<Object>& objects) {
    pb::PutObjectsRequest req;
    req.BuildId = bytes(build);
    for (const auto& o : objects) {
        auto m = make_ptr<pb::Object>();
        m->Digest = bytes(o.digest);
        m->Kind = o.kind == ObjectKind::tree ? pb::ObjectKind::OBJECT_KIND_TREE : pb::ObjectKind::OBJECT_KIND_FILE;
        m->Content = bytes(o.content);
        req.Objects = append(std::move(req.Objects), m);
    }
    auto [res, err] = impl_->unary(req, [c = impl_->objects](ptr<context::Context> ctx, const auto& r) { return c->PutObjects(ctx, r); });
    return errorOf(err);
}

Client::Result<bool> Client::WriteObject(const BuildId& build, const Digest& digest, std::uint64_t size,
                                         const std::function<std::variant<std::string, std::string>()>& read) {
    Watchdog dog(impl_->timeout);
    auto [ws, err] = impl_->objects->WriteObject(dog.Context());
    if (err) return dog.Error(err);
    pb::WriteObjectRequest first;
    first.BuildId = bytes(build);
    first.Digest = bytes(digest);
    first.Size_ = size;
    if (auto e = ws->Send(first)) return dog.Error(e);
    dog.Progress();
    for (;;) {
        auto chunk = read();
        if (auto* e = std::get_if<1>(&chunk)) {
            dog.Stop();
            return CallError{codes::Canceled, *e};
        }
        const std::string& data = std::get<0>(chunk);
        if (data.empty()) break;
        pb::WriteObjectRequest m;
        m.Data = bytes(data);
        if (auto e = ws->Send(m)) {
            // The server may answer before the last chunk when it holds the
            // object already; its answer then says so.
            auto [res, rerr] = ws->CloseAndRecv();
            if (!rerr && res) return res->AlreadyPresent;
            return dog.Error(rerr ? rerr : e);
        }
        dog.Progress();
    }
    auto [res, rerr] = ws->CloseAndRecv();
    if (rerr) return dog.Error(rerr);
    return res->AlreadyPresent;
}

Client::Result<Client::GotObjects> Client::GetObjects(const std::vector<Digest>& digests, ptr<context::Context> cctx) {
    pb::GetObjectsRequest req;
    for (const auto& d : digests) req.Digests = append(std::move(req.Digests), bytes(d));
    auto [res, err] = impl_->unary(req, [c = impl_->objects](ptr<context::Context> ctx, const auto& r) { return c->GetObjects(ctx, r); }, cctx);
    if (err) return errorOf(err);
    GotObjects out;
    for (const auto& o : res->Objects) {
        if (!o) continue;
        auto d = DigestFromBytes(view(o->Digest));
        if (!d) return protocolError("GetObjects answered an invalid digest");
        out.objects.push_back(Object{*d, o->Kind == pb::ObjectKind::OBJECT_KIND_TREE ? ObjectKind::tree : ObjectKind::file,
                                     std::string(view(o->Content))});
    }
    for (const auto& m : res->Missing) {
        if (auto d = DigestFromBytes(view(m))) out.missing.push_back(*d);
    }
    return out;
}

CallError Client::ReadObject(const Digest& digest, const std::function<void(std::string_view)>& sink, ptr<context::Context> cctx) {
    Watchdog dog(impl_->timeout, cctx);
    pb::ReadObjectRequest req;
    req.Digest = bytes(digest);
    auto [rs, err] = impl_->objects->ReadObject(dog.Context(), req);
    if (err) return dog.Error(err);
    for (;;) {
        auto [chunk, rerr] = rs->Recv();
        if (rerr) {
            if (errors::Is(rerr, io::EOF_)) return {};
            return dog.Error(rerr);
        }
        dog.Progress();
        sink(view(chunk->Data));
    }
}

// ------------------------------------------------- artifacts as a whole

namespace {

// Objects of at most this size go in PutObjects and GetObjects batches;
// larger ones are streamed in chunks of MaxChunk.
constexpr std::uint64_t SmallObject = MaxChunk;

}  // namespace

CallError Client::pushObjects(const BuildId& build, const std::string& dir, const std::vector<FileEntry>& files, const std::string& output) {
    std::optional<OutputRef> out;
    if (!output.empty()) out = OutputRef{ident::HashBytes(output), output.size()};
    // Where each object's content comes from: a file of dir, or the output.
    std::map<Digest, std::pair<std::string, std::uint64_t>> sources;  // digest -> path ("" for the output), size
    for (const auto& f : files) {
        // A link (CACHE-004) and an empty directory (CACHE-005) have no object.
        if (f.IsFile()) sources.emplace(f.hash, std::pair{f.path, f.size});
    }
    if (out) sources.emplace(out->digest, std::pair{std::string(), out->size});
    if (sources.empty()) return {};
    std::vector<Digest> all;
    for (const auto& [d, s] : sources) all.push_back(d);
    auto missing = FindMissing(build, all);
    if (auto* e = std::get_if<CallError>(&missing)) return *e;
    std::vector<Object> batch;
    std::uint64_t batchBytes = 0;
    auto flush = [&]() -> CallError {
        if (batch.empty()) return {};
        auto e = PutObjects(build, batch);
        batch.clear();
        batchBytes = 0;
        return e;
    };
    for (const auto& d : std::get<std::vector<Digest>>(missing)) {
        auto it = sources.find(d);
        if (it == sources.end()) continue;
        const auto& [path, size] = it->second;
        const std::string at = filepath::Join(dir, path).str();
        if (size > SmallObject) {
            auto [in, oerr] = os::Open(at);
            if (oerr) return CallError{codes::Canceled, std::format("can't read {}", at)};
            auto r = WriteObject(build, d, size, [&]() -> std::variant<std::string, std::string> {
                std::string chunk(MaxChunk, '\0');
                auto [n, rerr] = io::ReadFull(*in, std::span<byte>(reinterpret_cast<byte*>(chunk.data()), chunk.size()));
                chunk.resize(static_cast<std::size_t>(n));
                if (rerr && rerr != io::EOF_ && rerr != io::ErrUnexpectedEOF) {
                    return std::variant<std::string, std::string>(std::in_place_index<1>, "can't read " + at);
                }
                return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(chunk));
            });
            if (auto* e = std::get_if<CallError>(&r)) return *e;
            continue;
        }
        std::string content;
        if (path.empty()) {
            content = output;
        } else {
            auto c = readFile(at);
            if (!c) return CallError{codes::Canceled, std::format("can't read {}", at)};
            content = std::move(*c);
        }
        if (!batch.empty() && !BatchFits(batchBytes + content.size(), batch.size() + 1)) {
            if (auto e = flush()) return e;
        }
        batchBytes += content.size();
        batch.push_back(Object{d, ObjectKind::file, std::move(content)});
    }
    return flush();
}

CallError Client::UploadArtifact(const BuildId& build, const Digest& fingerprint, const std::string& dir, const std::vector<FileEntry>& files,
                                 const std::string& output) {
    std::optional<OutputRef> out;
    if (!output.empty()) out = OutputRef{ident::HashBytes(output), output.size()};
    std::vector<FileEntry> sorted = files;
    std::sort(sorted.begin(), sorted.end(), [](const FileEntry& a, const FileEntry& b) { return a.path < b.path; });
    for (int attempt = 0;; ++attempt) {
        if (auto e = pushObjects(build, dir, files, output)) return e;
        auto r = PutArtifact(fingerprint, sorted, out);
        if (std::holds_alternative<bool>(r)) return {};
        CallError e = std::get<CallError>(r);
        // An object evicted between the push and the manifest: pushed again,
        // once (contracts/cache.proto).
        if (e.code != codes::FailedPrecondition || attempt > 0) return e;
    }
}

CallError Client::UploadSessionArtifact(const BuildId& build, const SessionKey& key, const std::string& job, const std::string& dir,
                                        const std::vector<FileEntry>& files) {
    for (int attempt = 0;; ++attempt) {
        if (auto e = pushObjects(build, dir, files, {})) return e;
        auto e = PutSessionArtifact(key, job, files);
        if (!e) return {};
        if (e.code != codes::FailedPrecondition || attempt > 0) return e;
    }
}

Client::Result<Client::Downloaded> Client::DownloadArtifact(const Digest& fingerprint, const std::string& dir, ptr<context::Context> cctx) {
    auto got = GetArtifact(fingerprint, cctx);
    if (auto* e = std::get_if<CallError>(&got)) return *e;
    Downloaded d;
    d.manifest = std::get<SharedArtifact>(got);
    return downloadInto(std::move(d), dir, cctx);
}

CallError Client::DownloadFiles(const std::vector<FileEntry>& files, const std::string& dir, ptr<context::Context> cctx) {
    Downloaded d;
    d.manifest.files = files;
    auto r = downloadInto(std::move(d), dir, cctx);
    if (auto* e = std::get_if<CallError>(&r)) return *e;
    return {};
}

Client::Result<Client::Downloaded> Client::downloadInto(Downloaded d, const std::string& dir, ptr<context::Context> cctx) {
    (void)os::MkdirAll(dir, 0777);
    // The files to write, by digest: one object may be several files.
    std::map<Digest, std::vector<const FileEntry*>> byDigest;
    std::map<Digest, std::uint64_t> sizes;
    for (const auto& f : d.manifest.files) {
        if (f.IsDirectory()) {
            // An empty directory, created (CACHE-005).
            const std::string at = filepath::Join(dir, f.path).str();
            if (auto err = os::MkdirAll(at, 0777)) return CallError{codes::Canceled, std::format("can't write {}: {}", at, message(err))};
            continue;
        }
        if (f.IsLink()) continue;  // placed below, once the files are
        byDigest[f.hash].push_back(&f);
        sizes[f.hash] = f.size;
    }
    if (d.manifest.output) sizes[d.manifest.output->digest] = d.manifest.output->size;

    auto place = [&](const Digest& digest, std::string_view content) -> std::optional<CallError> {
        if (ident::HashBytes(content) != digest) return CallError{codes::DataLoss, "a downloaded object doesn't match its hash"};
        if (d.manifest.output && digest == d.manifest.output->digest) d.output = std::string(content);
        for (const FileEntry* f : byDigest[digest]) {
            const std::string to = filepath::Join(dir, f->path).str();
            (void)os::MkdirAll(filepath::Dir(to), 0777);
            if (os::WriteFile(to, content, 0666)) return CallError{codes::Canceled, std::format("can't write {}", to)};
            setMode(to, f->executable);
        }
        return std::nullopt;
    };

    // A large object, streamed to its first file (or into the output) and
    // hashed on the way, then copied to its other files.
    auto streamed = [&](const Digest& digest) -> std::optional<CallError> {
        const auto& targets = byDigest[digest];
        if (targets.empty()) {
            std::string content;
            if (auto e = ReadObject(digest, [&](std::string_view chunk) { content.append(chunk); }, cctx)) return e;
            return place(digest, content);
        }
        const std::string first = filepath::Join(dir, targets.front()->path).str();
        (void)os::MkdirAll(filepath::Dir(first), 0777);
        ident::Hasher h;
        {
            auto [o, oerr] = os::Create(first);
            gopp::error werr = oerr;
            if (auto e = ReadObject(
                    digest,
                    [&](std::string_view chunk) {
                        h.Update(chunk);
                        if (!werr) werr = o->WriteString(chunk).second;
                    },
                    cctx)) {
                if (o) (void)o->Close();
                return e;
            }
            if (o) {
                auto cerr = o->Close();
                if (!werr) werr = cerr;
            }
            if (werr) return CallError{codes::Canceled, std::format("can't write {}", first)};
        }
        if (h.Final() != digest) return CallError{codes::DataLoss, "a downloaded object doesn't match its hash"};
        if (d.manifest.output && digest == d.manifest.output->digest) d.output = readFile(first).value_or("");
        for (const FileEntry* f : targets) {
            const std::string to = filepath::Join(dir, f->path).str();
            if (to != first) {
                (void)os::MkdirAll(filepath::Dir(to), 0777);
                if (auto err = copyFile(first, to)) return CallError{codes::Canceled, std::format("can't write {}: {}", to, message(err))};
            }
            setMode(to, f->executable);
        }
        return std::nullopt;
    };

    std::vector<Digest> batch;
    std::uint64_t batchBytes = 0;
    auto flush = [&]() -> std::optional<CallError> {
        if (batch.empty()) return std::nullopt;
        auto r = GetObjects(batch, cctx);
        batch.clear();
        batchBytes = 0;
        if (auto* e = std::get_if<CallError>(&r)) return *e;
        auto& objs = std::get<GotObjects>(r);
        if (!objs.missing.empty()) return CallError{codes::NotFound, "the shared cache no longer holds one of the artifact's files"};
        for (const auto& o : objs.objects) {
            if (auto e = place(o.digest, o.content)) return e;
        }
        return std::nullopt;
    };
    for (const auto& [digest, size] : sizes) {
        if (cctx && cctx->Err()) return CallError{codes::Canceled, "cancelled"};
        if (size == 0) {
            if (auto e = place(digest, "")) return *e;
            continue;
        }
        if (size > SmallObject) {
            if (auto e = streamed(digest)) return *e;
            continue;
        }
        if (!batch.empty() && !BatchFits(batchBytes + size, batch.size() + 1)) {
            if (auto e = flush()) return *e;
        }
        batch.push_back(digest);
        batchBytes += size;
    }
    if (auto e = flush()) return *e;
    // The symbolic links, as links with their targets (CACHE-004), or
    // copies of what they name where links can't be made.
    for (const auto& f : d.manifest.files) {
        if (!f.IsLink()) continue;
        const std::string to = filepath::Join(dir, f.path).str();
        (void)os::MkdirAll(filepath::Dir(to), 0777);
        if (LinksUnavailable()) {
            if (auto e = PlaceLinkCopy(d.manifest.files, f.path, to, [&](const FileEntry& e) { return filepath::Join(dir, e.path).str(); })) return CallError{codes::DataLoss, *e};
            continue;
        }
        if (auto lec = PlaceLink(f.link_target, to)) return CallError{codes::Canceled, std::format("can't write {}: {}", to, lec.message())};
    }
    return d;
}

}  // namespace jolt::cache

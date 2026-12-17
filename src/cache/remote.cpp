#include "cache/remote.hpp"
#include "files/paths.hpp"

#include "cache/links.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/runtime.hpp>
#include <gopp/time.hpp>

#include <format>
#include <random>

namespace jolt::cache {

namespace codes = gopp::grpc::codes;

namespace {

std::vector<std::string> pathsOf(const SharedArtifact& a) {
    std::vector<std::string> out;
    for (const auto& f : a.files) out.push_back(f.path);
    return out;
}

// Its symbolic links, which the local cache stores as links (CACHE-004).
std::map<std::string, std::string> linksOf(const SharedArtifact& a) {
    std::map<std::string, std::string> out;
    for (const auto& f : a.files) {
        if (f.IsLink()) out.emplace(f.path, f.link_target);
    }
    return out;
}

std::string secondsText(std::chrono::milliseconds d) {
    if (d.count() % 1000 == 0) return std::format("{} s", d.count() / 1000);
    return std::format("{} ms", d.count());
}

}  // namespace

std::unique_ptr<SharedCache> SharedCache::Open(SharedCacheOptions options) {
    std::unique_ptr<SharedCache> s(new SharedCache(std::move(options)));
    s->build_ = NewBuildId();
    if (!s->options_.problem && s->options_.token) {
        auto c = Client::Dial(ClientOptions{s->options_.url, s->options_.ca_pem, *s->options_.token, s->options_.timeout});
        if (auto* e = std::get_if<std::string>(&c)) s->options_.problem = *e;
        else s->client_ = std::move(std::get<std::unique_ptr<Client>>(c));
    }
    if (s->client_) {
        // Holds are renewed for the whole build (domain/README.md).
        SharedCache* self = s.get();
        auto stop = s->stop_;
        auto renewer = s->renewer_;
        renewer->Add(1);
        gopp::go([self, stop, renewer] {
            auto next = std::chrono::steady_clock::now() + self->options_.renew;
            while (!stop->load()) {
                gopp::time::Sleep(gopp::time::Millisecond * 50);
                if (stop->load() || std::chrono::steady_clock::now() < next) continue;
                next = std::chrono::steady_clock::now() + self->options_.renew;
                bool held;
                {
                    std::lock_guard g(self->mu_);
                    held = self->held_;
                }
                if (held && self->available()) self->record(self->client_->RenewHolds(self->build_), false);
            }
            renewer->Done();
        });
    }
    return s;
}

SharedCache::~SharedCache() {
    Finish();
    // Uploads that Drop left running use it.
    uploads_->Wait();
}

void SharedCache::warn(const std::string& text) {
    if (options_.print) options_.print(text + "\n");
}

bool SharedCache::available() {
    std::lock_guard g(mu_);
    if (!client_) {
        // No token, or a problem: unreachable for the whole build (SEC-001),
        // with one warning.
        if (!warned_) {
            warned_ = true;
            if (options_.problem) {
                warn(std::format("warning: the shared cache {} can't be used: {}; building without it", options_.url, *options_.problem));
            } else {
                warn(std::format("warning: no token is configured for the shared cache {}: set JOLT_TOKEN or run jolt login; building "
                                 "without it",
                                 options_.url));
            }
        }
        return false;
    }
    if (!unreachable_since_) return true;
    return std::chrono::steady_clock::now() - *unreachable_since_ >= options_.retry;
}

bool SharedCache::record(const CallError& e, bool write) {
    Failure f = FailureOf(e, write);
    std::lock_guard g(mu_);
    if (f == Failure::unreachable || f == Failure::token_refused) {
        unreachable_since_ = std::chrono::steady_clock::now();
        if (!warned_) {
            // One warning per build (CACHE-002), naming the url, never the token.
            warned_ = true;
            if (f == Failure::token_refused) {
                warn(std::format("warning: the shared cache {} refused the token ({}); building without it, trying again in {}", options_.url,
                                 e.message, secondsText(options_.retry)));
            } else {
                warn(std::format("warning: the shared cache {} is unreachable ({}); building without it, trying again in {}", options_.url,
                                 e.String(), secondsText(options_.retry)));
            }
        }
        return true;
    }
    if (unreachable_since_) {
        unreachable_since_.reset();
        warn(std::format("the shared cache {} is reachable again", options_.url));
    }
    return false;
}

std::string SharedCache::scratch() {
    // Under the local cache's tmp, as <pid>-<random>, which opening the
    // local cache removes once the process is gone (CACHE-001).
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return jolt::paths::Join(options_.local->Dir(), "tmp", std::format("{}-shared-{:016x}", gopp::os::Getpid(), rng())).str();
}

bool SharedCache::Fetch(const Digest& fingerprint, const std::string& job, gopp::ptr<gopp::context::Context> ctx) {
    auto cancelled = [&] { return ctx && ctx->Err(); };
    if (!options_.local || cancelled() || !available()) return false;
    const std::string hex = ident::Hex(fingerprint);
    // One download of a fingerprint at a time.
    std::shared_ptr<gopp::sync::Mutex> once;
    {
        std::lock_guard g(mu_);
        auto& m = fetching_[fingerprint];
        if (!m) m = std::make_shared<gopp::sync::Mutex>();
        once = m;
    }
    std::lock_guard fetching(*once);
    if (options_.local->Has(hex)) return true;
    if (cancelled()) return false;

    LookupEntry entry{fingerprint, std::nullopt};
    {
        std::lock_guard g(mu_);
        if (auto it = matched_.find(fingerprint); it != matched_.end()) entry.include_match = it->second;
    }
    auto hit = client_->Lookup(build_, {entry}, ctx);
    if (auto* e = std::get_if<CallError>(&hit)) {
        // Cancelled: the cache's reachability is as it was.
        if (cancelled()) return false;
        record(*e, false);
        if (debug) debug(std::format("shared cache lookup {}: {}", hex, e->String()));
        return false;
    }
    record({}, false);
    if (!std::get<std::vector<bool>>(hit).front()) {
        if (debug) debug(std::format("shared cache lookup {}: miss", hex));
        return false;
    }
    {
        std::lock_guard g(mu_);
        held_ = true;
    }
    const bool ok = download(fingerprint, job, "hit, downloaded", ctx).has_value();
    // Every job that needs it uses the local copy now (domain/README.md).
    if (ok && available()) record(client_->ReleaseHolds(build_, {fingerprint}, false), false);
    return ok;
}

std::optional<Digest> SharedCache::Hold(const Digest& fingerprint, const std::string& job) {
    if (!options_.local || !available()) return std::nullopt;
    const std::string hex = ident::Hex(fingerprint);
    std::shared_ptr<gopp::sync::Mutex> once;
    {
        std::lock_guard g(mu_);
        auto& m = fetching_[fingerprint];
        if (!m) m = std::make_shared<gopp::sync::Mutex>();
        once = m;
    }
    std::lock_guard fetching(*once);
    LookupEntry entry{fingerprint, std::nullopt};
    {
        std::lock_guard g(mu_);
        if (auto it = matched_.find(fingerprint); it != matched_.end()) entry.include_match = it->second;
    }
    auto hit = client_->Lookup(build_, {entry});
    if (auto* e = std::get_if<CallError>(&hit)) {
        record(*e, false);
        if (debug) debug(std::format("shared cache lookup {}: {}", hex, e->String()));
        return std::nullopt;
    }
    record({}, false);
    if (!std::get<std::vector<bool>>(hit).front()) {
        if (debug) debug(std::format("shared cache lookup {}: miss", hex));
        return std::nullopt;
    }
    {
        std::lock_guard g(mu_);
        held_ = true;
    }
    if (options_.local->Has(hex)) {
        auto a = client_->GetArtifact(fingerprint);
        if (auto* e = std::get_if<CallError>(&a)) {
            record(*e, false);
            if (debug) debug(std::format("shared cache artifact {}: {}", hex, e->String()));
            return std::nullopt;
        }
        if (debug) debug(std::format("shared cache lookup {}: hit, held", hex));
        return std::get<SharedArtifact>(a).root;
    }
    return download(fingerprint, job, "hit, held and downloaded");
}

std::optional<Digest> SharedCache::download(const Digest& fingerprint, const std::string& job, const char* hit,
                                            gopp::ptr<gopp::context::Context> ctx) {
    const std::string hex = ident::Hex(fingerprint);
    // Reported as download <job> (ENGINE-006 rule 23).
    auto end = work("download", job);
    const std::string dir = scratch();
    const std::string files = jolt::paths::Join(dir, "files").str();
    auto got = client_->DownloadArtifact(fingerprint, files, ctx);
    std::optional<Digest> root;
    std::string error;
    if (ctx && ctx->Err()) {
        // Cancelled (ENGINE-003 rule 14): nothing of it is kept.
        (void)gopp::os::RemoveAll(dir);
        if (debug) debug(std::format("shared cache download {}: cancelled", hex));
        if (end) end(false, nullptr, true);
        return std::nullopt;
    }
    if (auto* e = std::get_if<CallError>(&got)) {
        // Evicted or corrupt on the server (NOT_FOUND): a miss (CACHE-002).
        record(*e, false);
        error = e->String();
        if (debug) debug(std::format("shared cache download {}: {}", hex, error));
    } else {
        record({}, false);
        const auto& d = std::get<Client::Downloaded>(got);
        if (auto err = options_.local->Store(hex, files, pathsOf(d.manifest), d.output, linksOf(d.manifest))) {
            error = *err;
            if (debug) debug(std::format("shared cache download {}: {}", hex, error));
        } else {
            root = d.manifest.root;
            if (debug) debug(std::format("shared cache lookup {}: {}", hex, hit));
        }
    }
    (void)gopp::os::RemoveAll(dir);
    if (end) {
        const std::string failed = std::format("{}: downloading its artifact from the shared cache {} failed: {}", job, options_.url, error);
        end(root.has_value(), root ? nullptr : &failed, false);
    }
    return root;
}

void SharedCache::KeepHolds() {
    std::lock_guard g(mu_);
    held_ = true;
}

bool SharedCache::MayWrite() {
    std::lock_guard g(probe_mu_);
    {
        std::lock_guard l(mu_);
        if (may_write_) return *may_write_;
    }
    // Asked with an AddIncludeRecords call that adds nothing: a write that a
    // developer token is refused (open question, see traceability.yaml).
    CallError e = client_->AddIncludeRecords({});
    if (e.code == codes::PermissionDenied) {
        record({}, false);
        std::lock_guard l(mu_);
        may_write_ = false;
        return false;
    }
    if (record(e, false) || e) return false;
    std::lock_guard l(mu_);
    may_write_ = true;
    return true;
}

void SharedCache::Upload(const std::string& job, const Digest& fingerprint) {
    auto state = std::make_shared<UploadState>();
    {
        std::lock_guard g(mu_);
        if (!options_.local || !client_) state->error = options_.problem ? std::format("it can't be used: {}", *options_.problem) : "no token is configured for it";
        else if (finished_) state->error = "the build has ended";
        else if (drop_) state->error = "the build was interrupted";
        else if (may_write_ == std::optional<bool>(false)) state->error = "the token may not write to it";
        else state->done.Add(1);
        uploaded_[fingerprint] = state;
        if (state->error) return;
    }
    uploads_->Add(1);
    gopp::go([this, job, fingerprint, state] {
        state->error = upload(job, fingerprint);
        state->done.Done();
        uploads_->Done();
    });
}

std::optional<std::string> SharedCache::WaitUploaded(const Digest& fingerprint) {
    std::shared_ptr<UploadState> state;
    {
        std::lock_guard g(mu_);
        auto it = uploaded_.find(fingerprint);
        if (it == uploaded_.end()) return std::nullopt;
        state = it->second;
    }
    state->done.Wait();
    return state->error;
}

std::optional<std::string> SharedCache::upload(const std::string& job, const Digest& fingerprint) {
    // While unreachable, artifacts stay in the local cache only (CACHE-002).
    if (!available()) return std::string("it can't be reached");
    if (!MayWrite()) {
        std::lock_guard g(mu_);
        return std::string(may_write_ == std::optional<bool>(false) ? "the token may not write to it" : "it can't be reached");
    }
    const std::string hex = ident::Hex(fingerprint);
    // Reported as upload <job> (ENGINE-006 rule 23); a failed one's line is
    // followed by the warning that names the reason, or else the warning
    // is printed on its own.
    auto end = work("upload", job);
    auto failed = [&](const std::string& why) {
        const std::string warning = std::format("warning: {}: uploading to the shared cache {} failed: {}", job, options_.url, why);
        if (end) end(false, &warning, false);
        else warn(warning);
        return why;
    };
    auto manifest = options_.local->Read(hex);
    if (auto* e = std::get_if<std::string>(&manifest)) return failed(*e);
    // From the local cache's own files, once they are checked (CACHE-001),
    // where they are laid out as placed; a copy where links can't be made,
    // whose copies of what links name the cache holds only in its manifest.
    const bool copy = LinksUnavailable();
    const std::string dir = copy ? scratch() : options_.local->FilesDir(hex);
    if (auto e = copy ? options_.local->Extract(hex, dir) : options_.local->Check(hex)) {
        if (copy) (void)gopp::os::RemoveAll(dir);
        return failed(*e);
    }
    const auto& a = std::get<Artifact>(manifest);
    CallError e = client_->UploadArtifact(build_, fingerprint, dir, a.files, a.output);
    if (copy) (void)gopp::os::RemoveAll(dir);
    record(e, true);
    if (e) return failed(e.String());
    if (debug) debug(std::format("uploaded {} to the shared cache: {}", job, hex));
    if (end) end(true, nullptr, false);
    return std::nullopt;
}

std::vector<SharedIncludeRecord> SharedCache::IncludeRecords(const Digest& base) {
    if (!available()) return {};
    auto r = client_->GetIncludeRecords(base);
    if (auto* e = std::get_if<CallError>(&r)) {
        record(*e, false);
        if (debug) debug(std::format("shared cache include records {}: {}", ident::Hex(base), e->String()));
        return {};
    }
    record({}, false);
    return std::get<std::vector<SharedIncludeRecord>>(r);
}

void SharedCache::Matched(const Digest& fingerprint, const Digest& base, const Digest& record_id) {
    std::lock_guard g(mu_);
    matched_[fingerprint] = IncludeMatch{base, record_id};
}

void SharedCache::UploadIncludeRecord(const std::string& job, const Digest& base, std::vector<ident::ReadHeader> headers) {
    if (!client_) return;
    {
        std::lock_guard g(mu_);
        if (finished_ || drop_ || may_write_ == std::optional<bool>(false)) return;
    }
    uploads_->Add(1);
    gopp::go([this, job, base, headers = std::move(headers)] {
        if (available() && MayWrite()) {
            CallError e = client_->AddIncludeRecords({NewIncludeRecord{base, headers}});
            record(e, true);
            if (e) warn(std::format("warning: {}: uploading its include record to the shared cache {} failed: {}", job, options_.url, e.String()));
        }
        uploads_->Done();
    });
}

void SharedCache::Finish() {
    {
        std::lock_guard g(mu_);
        if (finished_) return;
        finished_ = true;
    }
    // The client exits only once its uploads have finished, unless an
    // interrupt stops the waiting (CACHE-002, Drop).
    auto uploaded = gopp::make_chan<bool>();
    gopp::go([uploads = uploads_, uploaded] {
        uploads->Wait();
        uploaded.close();
    });
    gopp::select(gopp::recv(uploaded, [](bool) {}), gopp::recv(dropped_, [](bool) {}));
    stop_->store(true);
    renewer_->Wait();
    bool held;
    {
        std::lock_guard g(mu_);
        held = held_;
    }
    if (client_ && held && available()) record(client_->ReleaseHolds(build_, {}, true), false);
}

void SharedCache::Drop() {
    std::lock_guard g(mu_);
    if (drop_) return;
    drop_ = true;
    dropped_.close();
}

}  // namespace jolt::cache

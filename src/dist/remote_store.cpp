#include "dist/remote_store.hpp"

#include <algorithm>
#include <format>
#include <mutex>
#include <set>

namespace jolt::dist {

namespace {

namespace codes = gopp::grpc::codes;

// A tree object's size isn't in its parent's entry; batches count it as
// this much until it arrives.
constexpr std::uint64_t TreeEstimate = 64u << 10;

}  // namespace

void RemoteStore::failed(const cache::CallError& e) {
    std::lock_guard lock(mu_);
    last_ = e;
}

std::optional<cache::CallError> RemoteStore::LastError() const {
    std::lock_guard lock(mu_);
    return last_;
}

std::vector<bool> RemoteStore::Has(const std::vector<Digest>& digests) {
    std::vector<bool> out(digests.size(), true);
    for (std::size_t at = 0; at < digests.size(); at += cache::MaxFindMissingDigests) {
        std::vector<Digest> part(digests.begin() + static_cast<std::ptrdiff_t>(at),
                                 digests.begin() + static_cast<std::ptrdiff_t>(std::min(digests.size(), at + cache::MaxFindMissingDigests)));
        auto r = client_.FindMissing(build_, part);
        if (auto* e = std::get_if<cache::CallError>(&r)) {
            failed(*e);
            std::fill(out.begin() + static_cast<std::ptrdiff_t>(at), out.end(), false);
            return out;
        }
        std::set<Digest> missing(std::get<std::vector<Digest>>(r).begin(), std::get<std::vector<Digest>>(r).end());
        for (std::size_t k = 0; k < part.size(); ++k) {
            if (missing.contains(part[k])) out[at + k] = false;
        }
    }
    return out;
}

std::optional<std::string> RemoteStore::Put(const std::vector<std::pair<Digest, std::string>>& objects) {
    std::vector<std::pair<ObjectRef, std::string>> known;
    known.reserve(objects.size());
    for (const auto& [d, content] : objects) {
        const bool tree = Tree::Decode(content).has_value();
        known.emplace_back(ObjectRef{d, tree, content.size()}, content);
    }
    return PutKnown(known);
}

std::optional<std::string> RemoteStore::PutKnown(const std::vector<std::pair<ObjectRef, std::string>>& objects) {
    std::vector<std::pair<Digest, std::string>> plain;
    for (const auto& [r, content] : objects) plain.emplace_back(r.digest, content);
    if (auto e = CheckObjects(plain)) return e;  // none stored if one differs (DIST-001)
    auto fail = [&](const cache::CallError& e) -> std::optional<std::string> {
        failed(e);
        return std::format("the shared cache {}: {}", client_.Url(), e.String());
    };
    // Large files first, streamed; they are files, which tree objects in
    // the batches after them may list.
    for (const auto& [r, content] : objects) {
        if (r.tree || content.size() <= cache::MaxChunk) continue;
        std::size_t at = 0;
        auto w = client_.WriteObject(build_, r.digest, content.size(), [&]() -> std::variant<std::string, std::string> {
            std::string chunk = content.substr(at, cache::MaxChunk);
            at += chunk.size();
            return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(chunk));
        });
        if (auto* e = std::get_if<cache::CallError>(&w)) return fail(*e);
    }
    // The others in batches of at most 3 MiB of content and 4 MiB of message
    // (cache::BatchFits), in their order, so that a tree object comes after
    // what it lists.
    std::vector<cache::Object> batch;
    std::uint64_t bytes = 0;
    auto flush = [&]() -> std::optional<std::string> {
        if (batch.empty()) return std::nullopt;
        auto e = client_.PutObjects(build_, batch);
        batch.clear();
        bytes = 0;
        if (e) return fail(e);
        return std::nullopt;
    };
    for (const auto& [r, content] : objects) {
        if (!r.tree && content.size() > cache::MaxChunk) continue;
        if (!batch.empty() && !cache::BatchFits(bytes + content.size(), batch.size() + 1)) {
            if (auto e = flush()) return e;
        }
        bytes += content.size();
        batch.push_back(cache::Object{r.digest, r.tree ? cache::ObjectKind::tree : cache::ObjectKind::file, content});
    }
    return flush();
}

std::map<Digest, std::string> RemoteStore::Get(const std::vector<Digest>& digests) {
    std::vector<ObjectRef> refs;
    for (const auto& d : digests) refs.push_back(ObjectRef{d, true, 0});  // sizes unknown: small, as tree objects are
    return GetKnown(refs);
}

std::map<Digest, std::string> RemoteStore::GetKnown(const std::vector<ObjectRef>& refs) {
    std::map<Digest, std::string> out;
    auto readOne = [&](const Digest& d) {
        std::string content;
        if (auto e = client_.ReadObject(d, [&](std::string_view chunk) { content.append(chunk); })) {
            if (e.code != codes::NotFound) failed(e);
            return;
        }
        out[d] = std::move(content);
    };
    std::vector<Digest> batch;
    std::uint64_t bytes = 0;
    auto flush = [&] {
        if (batch.empty()) return;
        auto r = client_.GetObjects(batch);
        if (auto* e = std::get_if<cache::CallError>(&r)) {
            if (e->code == codes::InvalidArgument) {
                // Over the limit after all (a tree object larger than
                // estimated): each on its own.
                for (const auto& d : batch) readOne(d);
            } else {
                failed(*e);
            }
        } else {
            for (auto& o : std::get<cache::Client::GotObjects>(r).objects) out[o.digest] = std::move(o.content);
        }
        batch.clear();
        bytes = 0;
    };
    for (const auto& r : refs) {
        if (!r.tree && r.size > cache::MaxChunk) {
            readOne(r.digest);
            continue;
        }
        std::uint64_t size = r.tree ? TreeEstimate : r.size;
        if (!batch.empty() && !cache::BatchFits(bytes + size, batch.size() + 1)) flush();
        bytes += size;
        batch.push_back(r.digest);
    }
    flush();
    return out;
}

}  // namespace jolt::dist

#include "dist/cache_store.hpp"

#include "cache/shared_store.hpp"

#include <format>

namespace jolt::dist {

void CacheObjectStore::KnowTrees(const MerkleTree& tree) {
    std::lock_guard g(mu_);
    for (const auto& [d, t] : tree.trees) trees_.insert(d);
}

void CacheObjectStore::failed(const std::string& e) {
    std::lock_guard g(mu_);
    last_ = e;
}

std::string CacheObjectStore::LastError() {
    std::lock_guard g(mu_);
    return last_;
}

std::vector<bool> CacheObjectStore::Has(const std::vector<Digest>& digests) {
    std::vector<bool> out(digests.size(), false);
    auto r = client_.FindMissing(build_, digests);
    if (auto* e = std::get_if<cache::CallError>(&r)) {
        failed(e->String());
        return out;
    }
    std::set<Digest> missing(std::get<std::vector<Digest>>(r).begin(), std::get<std::vector<Digest>>(r).end());
    for (std::size_t i = 0; i < digests.size(); ++i) out[i] = !missing.contains(digests[i]);
    return out;
}

std::optional<std::string> CacheObjectStore::Put(const std::vector<std::pair<Digest, std::string>>& objects) {
    if (auto e = CheckObjects(objects)) return e;
    std::set<Digest> trees;
    {
        std::lock_guard g(mu_);
        trees = trees_;
    }
    // Large files first, streamed: what the batch's tree objects list.
    for (const auto& [d, content] : objects) {
        if (content.size() <= cache::MaxChunk || trees.contains(d)) continue;
        std::size_t at = 0;
        const std::string& c = content;
        auto r = client_.WriteObject(build_, d, c.size(), [&]() -> std::variant<std::string, std::string> {
            std::string chunk = c.substr(at, cache::MaxChunk);
            at += chunk.size();
            return std::variant<std::string, std::string>(std::in_place_index<0>, std::move(chunk));
        });
        if (auto* e = std::get_if<cache::CallError>(&r)) {
            failed(e->String());
            return std::format("pushing {}: {}", ident::Hex(d), e->String());
        }
    }
    std::vector<cache::Object> batch;
    std::uint64_t bytes = 0;
    auto flush = [&]() -> std::optional<std::string> {
        if (batch.empty()) return std::nullopt;
        cache::CallError e = client_.PutObjects(build_, batch);
        batch.clear();
        bytes = 0;
        if (e) {
            failed(e.String());
            return std::format("pushing to the workspace object store: {}", e.String());
        }
        return std::nullopt;
    };
    for (const auto& [d, content] : objects) {
        const bool tree = trees.contains(d);
        if (!tree && content.size() > cache::MaxChunk) continue;
        if (bytes + content.size() > cache::MaxBatchContent) {
            if (auto e = flush()) return e;
        }
        batch.push_back(cache::Object{d, tree ? cache::ObjectKind::tree : cache::ObjectKind::file, content});
        bytes += content.size();
    }
    return flush();
}

std::map<Digest, std::string> CacheObjectStore::Get(const std::vector<Digest>& digests) {
    std::map<Digest, std::string> out;
    std::set<Digest> absent;
    constexpr std::size_t batchSize = 32;
    for (std::size_t off = 0; off < digests.size(); off += batchSize) {
        std::vector<Digest> part(digests.begin() + static_cast<std::ptrdiff_t>(off),
                                 digests.begin() + static_cast<std::ptrdiff_t>(std::min(digests.size(), off + batchSize)));
        auto r = client_.GetObjects(part);
        if (auto* e = std::get_if<cache::CallError>(&r)) {
            // Perhaps over the batch's size: one at a time below.
            failed(e->String());
            continue;
        }
        auto& got = std::get<cache::Client::GotObjects>(r);
        for (auto& o : got.objects) {
            if (ObjectDigest(o.content) == o.digest) out[o.digest] = std::move(o.content);
        }
        absent.insert(got.missing.begin(), got.missing.end());
    }
    // What GetObjects didn't return, such as large objects, streamed.
    for (const auto& d : digests) {
        if (out.contains(d) || absent.contains(d)) continue;
        std::string content;
        cache::CallError e = client_.ReadObject(d, [&](std::string_view chunk) { content.append(chunk); });
        if (e) {
            failed(e.String());
            continue;
        }
        if (ObjectDigest(content) == d) out[d] = std::move(content);
    }
    return out;
}

}  // namespace jolt::dist

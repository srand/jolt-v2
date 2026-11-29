#include "dist/push.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

namespace jolt::dist {

PushResult Push(const std::vector<const MerkleTree*>& trees, ObjectStore& store, std::size_t batch) {
    PushResult res;
    if (batch == 0) batch = 1;
    // Which tree each tree object and file comes from.
    std::map<Digest, const MerkleTree*> treeOf;
    std::map<Digest, const MerkleTree::File*> fileOf;
    for (const MerkleTree* t : trees) {
        for (const auto& [d, _] : t->trees) treeOf.emplace(d, t);
        for (const auto& [d, f] : t->files) fileOf.emplace(d, &f);
    }

    // Top down: the roots, then the children of the trees the store lacks.
    std::set<Digest> asked;
    std::set<Digest> missingTrees, missingFiles;
    std::vector<Digest> level;
    for (const MerkleTree* t : trees) {
        if (asked.insert(t->root).second) level.push_back(t->root);
    }
    while (!level.empty()) {
        std::vector<Digest> next;
        for (std::size_t at = 0; at < level.size(); at += batch) {
            std::vector<Digest> part(level.begin() + static_cast<std::ptrdiff_t>(at),
                                     level.begin() + static_cast<std::ptrdiff_t>(std::min(level.size(), at + batch)));
            auto has = store.Has(part);
            ++res.queries;
            res.queried += part.size();
            for (std::size_t k = 0; k < part.size(); ++k) {
                if (k < has.size() && has[k]) continue;
                const Digest& d = part[k];
                if (auto it = treeOf.find(d); it != treeOf.end()) {
                    missingTrees.insert(d);
                    const Tree* tree = it->second->TreeOf(d);
                    if (!tree) {
                        res.error = std::format("the tree object {} can't be read", ident::Hex(d));
                        return res;
                    }
                    for (const auto& e : tree->entries) {
                        if (asked.insert(e.digest).second) next.push_back(e.digest);
                    }
                } else {
                    missingFiles.insert(d);
                }
            }
        }
        level = std::move(next);
    }

    // Bottom up, in batches.
    std::vector<std::pair<ObjectRef, std::string>> pending;
    std::uint64_t pendingBytes = 0;
    auto flush = [&]() -> bool {
        if (pending.empty()) return true;
        if (auto e = store.PutKnown(pending)) {
            res.error = *e;
            return false;
        }
        ++res.uploads;
        res.uploaded += pending.size();
        res.uploaded_bytes += pendingBytes;
        pending.clear();
        pendingBytes = 0;
        return true;
    };
    auto add = [&](const Digest& d, bool tree, std::string content) -> bool {
        pendingBytes += content.size();
        pending.emplace_back(ObjectRef{d, tree, content.size()}, std::move(content));
        return pending.size() < batch || flush();
    };
    for (const Digest& d : missingFiles) {
        auto it = fileOf.find(d);
        if (it == fileOf.end()) {
            res.error = std::format("the object {} is in no tree", ident::Hex(d));
            return res;
        }
        std::ifstream f(it->second->source, std::ios::binary);
        if (!f) {
            res.error = std::format("{}: can't read the file", it->second->source.string());
            return res;
        }
        std::stringstream ss;
        ss << f.rdbuf();
        if (!add(d, false, ss.str())) return res;
    }
    if (!flush()) return res;  // every file before any tree object
    // Each tree object after its subtrees: in order of height, so that
    // batches stay full and a store that applies them in order never holds
    // a tree without what's below it.
    std::map<Digest, int> height;
    std::function<int(const Digest&)> heightOf = [&](const Digest& d) -> int {
        if (auto it = height.find(d); it != height.end()) return it->second;
        int h = 0;
        for (const auto& e : treeOf.at(d)->TreeOf(d)->entries) {
            if (e.kind == EntryKind::directory && missingTrees.contains(e.digest)) h = std::max(h, heightOf(e.digest) + 1);
        }
        return height[d] = h;
    };
    std::vector<std::pair<int, Digest>> order;
    for (const Digest& d : missingTrees) order.emplace_back(heightOf(d), d);
    std::sort(order.begin(), order.end());
    for (const auto& [h, d] : order) {
        if (!add(d, true, treeOf.at(d)->trees.at(d))) return res;
    }
    flush();
    return res;
}

}  // namespace jolt::dist

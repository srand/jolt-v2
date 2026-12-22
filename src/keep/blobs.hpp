// Big lists and maps of kept evaluations, each kept once (ADR-0025,
// ENGINE-020): the header lists and the maps of staged files that a task
// instance gets of those it requires are those of every task instance
// above it too, each a little longer. One is kept under the hash of its
// content, as what it adds to one kept before (a base, as that of a task
// instance it requires), so that what the workspace keeps grows with what
// its task instances add, not with what each sees.
#pragma once

#include "keep/codec.hpp"
#include "keep/store.hpp"

#include <gopp/sync.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace jolt::keep {

// What a list is of a base: runs of the base's values, and values of its
// own between them. Nothing if the list holds too little of the base to be
// worth it.
struct ListDelta {
    struct Part {
        bool run = false;
        std::size_t start = 0, count = 0;  // a run of the base
        std::vector<dsl::Value> values;    // or its own
    };
    std::vector<Part> parts;
};
std::optional<ListDelta> DeltaOf(const ListStorage& list, const ListStorage& base);
// The list a delta gives of a base; nothing if it names values the base hasn't.
std::optional<ListStorage> Apply(const ListDelta& d, const ListStorage& base);

// What a map is of a base: the base's keys it doesn't have, and the
// entries that the base hasn't, or has with another value.
struct MapDelta {
    std::vector<std::string> removed;
    std::vector<std::pair<std::string, std::string>> added;
};
std::optional<MapDelta> DeltaOf(const MapStorage& map, const MapStorage& base);
MapStorage Apply(const MapDelta& d, const MapStorage& base);

// The storage kept apart, for one session: found by its hash, read once,
// and shared by every record that refers to it. From any thread.
class BlobStore {
public:
    // Storage with fewer elements stays in the record that holds it.
    static constexpr std::size_t Least = 32;
    // Storage with this many or more is kept one at a time.
    static constexpr std::size_t Big = 1024;

    explicit BlobStore(const Store* store, Memo* memo) : store_(store), memo_(memo) {}

    // Keeps storage, as what it adds to the best of bases (storage kept or
    // read before, in this session); nothing for storage below Least.
    std::optional<ident::Digest> Keep(const std::shared_ptr<const ListStorage>& list, const std::vector<std::shared_ptr<const ListStorage>>& bases);
    std::optional<ident::Digest> Keep(const std::shared_ptr<const MapStorage>& map, const std::vector<std::shared_ptr<const MapStorage>>& bases);
    std::shared_ptr<const ListStorage> List(const ident::Digest& d);
    std::shared_ptr<const MapStorage> Map(const ident::Digest& d);

private:
    template <class T>
    struct Known {
        // Of storage kept or read, which it holds: no other storage gets
        // its address while its digest is known by it.
        std::map<const T*, std::pair<ident::Digest, std::shared_ptr<const T>>> digest;
        std::map<ident::Digest, std::shared_ptr<const T>> storage;   // which holds it
        std::shared_ptr<const T> biggest;                            // of those kept in this session
    };
    template <class T>
    Known<T>& known();
    template <class T>
    std::optional<ident::Digest> keep(const std::shared_ptr<const T>& s, const std::vector<std::shared_ptr<const T>>& bases);
    template <class T>
    std::shared_ptr<const T> load(const ident::Digest& want);

    const Store* store_;
    Memo* memo_;
    gopp::sync::Mutex mu_;
    gopp::sync::Mutex bigMu_;  // held while one of Big is kept; before mu_
    Known<ListStorage> lists_;
    Known<MapStorage> maps_;
};

// The Blobs of one record's Writer or Reader: the store, with the bases
// that the record's storage may add to, which each of its own that is kept
// joins: the lists of a task instance's jobs differ in a value or two.
class RecordBlobs : public Blobs {
public:
    explicit RecordBlobs(BlobStore* store) : store_(store) {}
    std::vector<std::shared_ptr<const ListStorage>> lists;
    std::vector<std::shared_ptr<const MapStorage>> maps;

    std::optional<ident::Digest> Keep(const std::shared_ptr<const ListStorage>& list) override {
        auto d = store_->Keep(list, lists);
        if (d) lists.push_back(list);
        return d;
    }
    std::optional<ident::Digest> Keep(const std::shared_ptr<const MapStorage>& map) override {
        auto d = store_->Keep(map, maps);
        if (d) maps.push_back(map);
        return d;
    }
    std::shared_ptr<const ListStorage> List(const ident::Digest& d) override { return store_->List(d); }
    std::shared_ptr<const MapStorage> Map(const ident::Digest& d) override { return store_->Map(d); }

private:
    BlobStore* store_;
};

}  // namespace jolt::keep

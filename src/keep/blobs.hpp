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

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace jolt::keep {

// What a list is of a base: runs of the base's values, and values of its
// own between them. Nothing if the list holds too little of the base to be
// worth it, unless always is given.
struct ListDelta {
    struct Part {
        bool run = false;
        std::size_t start = 0, count = 0;  // a run of the base
        std::vector<dsl::Value> values;    // or its own
    };
    std::vector<Part> parts;
};
std::optional<ListDelta> DeltaOf(const ListStorage& list, const ListStorage& base, bool always = false);
// The list a delta gives of a base; nothing if it names values the base hasn't.
std::optional<ListStorage> Apply(const ListDelta& d, const ListStorage& base);

// A list as it is kept, whole or as what it adds to a base: in memory it
// stays that until it is read as a vector (dsl::LazyVector), and who reads
// it by its pieces, each a run of the base or values of its own, never
// makes it. A chain of them is as long as the chain of task instances that
// require each other. One whose values are told without being made (a
// list of files) is its file's bytes until its pieces or its vector are
// asked for: a build that runs none of a task instance's jobs asks for
// neither.
class KeptList final : public dsl::LazyVector<dsl::Value> {
public:
    // A list kept whole.
    KeptList(const ident::Digest& d, ListStorage whole);
    // The same, as its file's bytes: its count values are bytes from at
    // (Whole).
    KeptList(const ident::Digest& d, std::string bytes, std::size_t at, std::size_t count);
    // Storage that the session holds as a vector, as the base of others.
    KeptList(const ident::Digest& d, std::shared_ptr<const ListStorage> held);
    // What a delta gives of a base: count values (Sized).
    KeptList(const ident::Digest& d, std::shared_ptr<const KeptList> base, ListDelta delta, std::size_t count);
    // The same, the delta its file's bytes from at (Delta).
    KeptList(const ident::Digest& d, std::shared_ptr<const KeptList> base, std::string bytes, std::size_t at, std::size_t count);
    // The same of a list that isn't kept apart (BlobStore::Near): it has
    // no hash.
    KeptList(std::shared_ptr<const KeptList> base, ListDelta delta, std::size_t count);
    // How many values a delta gives of a base of n; nothing if it names
    // values that the base hasn't.
    static std::optional<std::size_t> Sized(const ListDelta& d, std::size_t n);

    // What bytes from at are, told without making a value: the count of a
    // list's values; or a delta's parts, each a run of the base or a
    // count of values of its own. Nothing if they aren't that and nothing
    // more, or hold a value that isn't told so (Codec<dsl::Value>::Skip):
    // making them tells which.
    static std::optional<std::size_t> Whole(std::string_view bytes, std::size_t at);
    struct Shape {
        bool run = false;
        std::size_t start = 0, count = 0;  // a run of the base; or count values of its own
    };
    static std::optional<std::vector<Shape>> Delta(std::string_view bytes, std::size_t at);
    static std::optional<std::size_t> Sized(const std::vector<Shape>& d, std::size_t n);

    const std::array<unsigned char, 32>* Digest() const override { return apart_ ? &digest_ : nullptr; }
    std::span<const Piece> Pieces() const override {
        if (!piecesMade_.load(std::memory_order_acquire)) makePieces();
        return pieces_;
    }
    // The values, made if they aren't.
    const ListStorage& Items() const;
    // The vector that holds them, made: the storage it was made around, or
    // self.
    static std::shared_ptr<const ListStorage> Storage(const std::shared_ptr<const KeptList>& self);
    bool Held() const { return held_ != nullptr; }

protected:
    void Fill(ListStorage& into) const override;

private:
    ident::Digest digest_{};
    bool apart_ = true;  // kept apart, under digest_
    std::shared_ptr<const KeptList> base_;
    std::shared_ptr<const ListStorage> held_;
    // Its file's bytes, until its values (one kept whole) or its delta are
    // made of them; under bytesMu_.
    mutable gopp::sync::Mutex bytesMu_;
    mutable std::string bytes_;
    std::size_t at_ = 0;
    // The delta of one with a base, made when first asked for.
    const ListDelta& delta() const;
    mutable std::atomic<bool> deltaMade_{false};
    mutable ListDelta delta_;
    // Its pieces, made when first asked for: of one kept whole, its
    // vector, which is made for them.
    void makePieces() const;
    void deltaPieces() const;
    mutable std::atomic<bool> piecesMade_{false};
    mutable gopp::sync::Mutex piecesMu_;
    mutable std::vector<Piece> pieces_;
};

// What a map is of a base: the base's keys it doesn't have, and the
// entries that the base hasn't, or has with another value.
struct MapDelta {
    std::vector<std::string> removed;
    std::vector<std::pair<std::string, std::string>> added;
};
std::optional<MapDelta> DeltaOf(const MapStorage& map, const MapStorage& base);
MapStorage Apply(const MapDelta& d, const MapStorage& base);

// A map as it is kept, whole or as what it adds to a base, which it stays
// in memory until it is read (engine::LazyMap): the bytes of its file,
// which hold its entries or its delta, and neither a map nor a delta
// before one is asked for. A build that runs none of a task instance's
// jobs asks for neither.
class KeptMap final : public engine::LazyMap<std::string, std::string> {
public:
    // A map kept whole: its entries are bytes from at (Whole).
    KeptMap(const ident::Digest& d, std::string bytes, std::size_t at) : digest_(d), bytes_(std::move(bytes)), at_(at) {}
    // Storage that the session holds as a map, as the base of others.
    KeptMap(const ident::Digest& d, std::shared_ptr<const MapStorage> held) : digest_(d), held_(std::move(held)) {}
    // What a delta gives of a base: the delta is bytes from at (Delta).
    KeptMap(const ident::Digest& d, std::shared_ptr<const KeptMap> base, std::string bytes, std::size_t at)
        : digest_(d), base_(std::move(base)), bytes_(std::move(bytes)), at_(at) {}
    // Whether bytes from at are a map's entries, or a delta, and nothing
    // after them: what reading them later finds, told without making
    // either.
    static bool Whole(std::string_view bytes, std::size_t at);
    static bool Delta(std::string_view bytes, std::size_t at);

    const std::array<unsigned char, 32>* Digest() const override { return &digest_; }
    bool MayHaveGroup(const std::string& group) const override;
    std::optional<bool> Has(const std::string& key) const override;
    // The entries, made if they aren't.
    const MapStorage& Items() const;
    // The map that holds them, made: the storage it was made around, or
    // self.
    static std::shared_ptr<const MapStorage> Storage(const std::shared_ptr<const KeptMap>& self);
    bool Held() const { return held_ != nullptr; }

protected:
    void Fill(MapStorage& into) const override;

private:
    ident::Digest digest_;
    std::shared_ptr<const KeptMap> base_;
    std::shared_ptr<const MapStorage> held_;
    // Its file's bytes, until its entries (one kept whole) or its delta are
    // made of them; under bytesMu_.
    mutable gopp::sync::Mutex bytesMu_;
    mutable std::string bytes_;
    std::size_t at_ = 0;
    // The delta of one with a base, made when first asked for.
    const MapDelta& delta() const;
    mutable std::atomic<bool> deltaMade_{false};
    mutable MapDelta delta_;
    // The hashes of its keys' groups, the text of each before its first
    // newline, sorted: those of its base and of what it adds, so one that
    // it removed may be among them. Made when first asked for.
    void makeGroups() const;
    mutable std::atomic<bool> groupsMade_{false};
    mutable gopp::sync::Mutex groupsMu_;
    mutable std::vector<std::size_t> groups_;
    // Where each key that it adds or removes is in its delta, by the key's
    // hash, sorted: Has looks a key up in what each map of the chain adds
    // and removes, the nearest first, without making any. Made when first
    // asked for.
    struct Indexed {
        std::size_t hash = 0;
        std::uint32_t at = 0;
        bool removed = false;
        bool operator<(const Indexed& o) const { return hash < o.hash; }
    };
    void makeIndex() const;
    mutable std::atomic<bool> indexMade_{false};
    mutable gopp::sync::Mutex indexMu_;
    mutable std::vector<Indexed> index_;
};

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
    // The same of a map whose storage may be lazy. One that is other maps
    // (engine::LazyMap::Leaves) is kept as it is read from them and stays
    // unmade: its storage is then known as that, and may be one of bases
    // unmade (engine::SharedMap::Hold). Any other lazy map is made.
    std::optional<ident::Digest> Keep(const engine::SharedMap<std::string, std::string>& map, const std::vector<std::shared_ptr<const MapStorage>>& bases);
    // The same of a list whose storage may be lazy. One in runs
    // (dsl::LazyVector::InRuns) is kept as its runs give it and stays
    // unmade: its storage is then known as that, and may be one of bases
    // unmade (dsl::CowVector::Hold). Any other lazy list is made.
    std::optional<ident::Digest> Keep(const dsl::CowVector<dsl::Value>& list, const std::vector<std::shared_ptr<const ListStorage>>& bases);
    std::shared_ptr<const ListStorage> List(const ident::Digest& d);
    std::shared_ptr<const MapStorage> Map(const ident::Digest& d);
    // The list as it is kept, which is made into a vector when it is first
    // read as one; empty if it can't be read.
    dsl::CowVector<dsl::Value> Lazy(const ident::Digest& d);
    // The same of a map; one without storage if it can't be read.
    engine::SharedMap<std::string, std::string> LazyMap(const ident::Digest& d);
    // A list of fewer values than this that differs from one of bases, kept
    // apart, in at most NearValues values is held by its record as that
    // (Blobs::Near), and not kept apart: a file for the command of each
    // job of a task instance is a file to read for each in every build.
    static constexpr std::size_t NearUnder = 1024, NearValues = 8;
    // runs is the list's own, if it is in runs and not made: it is read
    // by those then, and stays unmade.
    std::optional<std::string> Near(const std::shared_ptr<const ListStorage>& list, const std::vector<std::shared_ptr<const ListStorage>>& bases,
                                    const dsl::LazyVector<dsl::Value>* runs = nullptr);
    dsl::CowVector<dsl::Value> LazyNear(std::string_view bytes);

private:
    template <class T>
    struct Known {
        // Of storage kept or read, which it holds: no other storage gets
        // its address while its digest is known by it.
        std::map<const T*, std::pair<ident::Digest, std::shared_ptr<const T>>> digest;
        std::map<ident::Digest, std::shared_ptr<const T>> storage;   // which holds it
        std::shared_ptr<const T> biggest;                            // of those kept in this session
    };
    std::optional<ident::Digest> keepMap(const std::shared_ptr<const MapStorage>& s, const engine::LazyMap<std::string, std::string>* united,
                                         const std::vector<std::shared_ptr<const MapStorage>>& bases);
    std::optional<ident::Digest> keepList(const std::shared_ptr<const ListStorage>& s, const dsl::LazyVector<dsl::Value>* runs,
                                          const std::vector<std::shared_ptr<const ListStorage>>& bases);
    // The list in runs that storage is, if it was kept as one. With mu_.
    const dsl::LazyVector<dsl::Value>* runsOf(const ListStorage* storage) const;
    std::shared_ptr<const KeptList> loadList(const ident::Digest& want);
    std::shared_ptr<const KeptMap> loadMap(const ident::Digest& want);

    const Store* store_;
    Memo* memo_;
    gopp::sync::Mutex mu_;
    gopp::sync::Mutex bigMu_;  // held while one of Big is kept; before mu_
    Known<ListStorage> lists_;
    Known<MapStorage> maps_;
    // The storage of maps_ that is a map of other maps, which may not be
    // made, with the number of its entries: read from those maps, and made
    // before it is anything's map.
    struct United {
        const engine::LazyMap<std::string, std::string>* map = nullptr;
        std::size_t count = 0;
    };
    std::map<const MapStorage*, United> unitedMaps_;
    // The storage of lists_ that is a list in runs, which may not be made:
    // read by its runs, and made before it is anything's vector.
    std::map<const ListStorage*, const dsl::LazyVector<dsl::Value>*> runLists_;
    // The lists read, or held and the base of one read, as they are kept.
    std::map<ident::Digest, std::shared_ptr<const KeptList>> nodes_;
    std::map<ident::Digest, std::shared_ptr<const KeptMap>> mapNodes_;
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
    std::optional<ident::Digest> Keep(const engine::SharedMap<std::string, std::string>& map) override {
        auto d = store_->Keep(map, maps);
        if (!d) return d;
        // As the store keeps it: a map of other maps stays unmade.
        const auto* lazy = map.Kept();
        maps.push_back(lazy && lazy->Leaves() ? map.Hold() : map.Share());
        return d;
    }
    std::optional<ident::Digest> Keep(const dsl::CowVector<dsl::Value>& list) override {
        auto d = store_->Keep(list, lists);
        if (!d) return d;
        // As the store keeps it: a list in runs stays unmade.
        const auto* lazy = list.Pieces();
        lists.push_back(lazy && lazy->InRuns() ? list.Hold() : list.Share());
        return d;
    }
    std::optional<std::string> Near(const std::shared_ptr<const ListStorage>& list, const dsl::LazyVector<dsl::Value>* runs) override {
        return store_->Near(list, lists, runs);
    }
    dsl::CowVector<dsl::Value> LazyNear(std::string_view bytes) override { return store_->LazyNear(bytes); }
    std::shared_ptr<const ListStorage> List(const ident::Digest& d) override { return store_->List(d); }
    std::shared_ptr<const MapStorage> Map(const ident::Digest& d) override { return store_->Map(d); }
    dsl::CowVector<dsl::Value> Lazy(const ident::Digest& d) override { return store_->Lazy(d); }
    engine::SharedMap<std::string, std::string> LazyMap(const ident::Digest& d) override { return store_->LazyMap(d); }

private:
    BlobStore* store_;
};

}  // namespace jolt::keep

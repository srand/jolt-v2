#include "keep/blobs.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <string_view>
#include <mutex>
#include <unordered_map>

namespace jolt::keep {

namespace {

// A chain of bases longer than this isn't followed: files that name each
// other as their bases would never end.
constexpr std::size_t longest = 1000000;

template <class T>
struct IsList : std::is_same<T, ListStorage> {};

}  // namespace

namespace {

// A list's values, in order, in runs: those of a list in runs, which
// isn't made for them, or the one run that a vector is.
struct Seq {
    const ListStorage* made = nullptr;
    const dsl::LazyVector<dsl::Value>* runs = nullptr;  // if it is a list in runs

    std::size_t size() const { return runs ? runs->Count() : made->size(); }
    template <class F>
    void Runs(F&& fn) const {
        if (!runs) {
            if (!made->empty()) fn(std::span<const dsl::Value>(*made));
            return;
        }
        for (const auto& p : runs->Pieces()) {
            if (!p.own.empty()) fn(p.own);
        }
    }
    // As Put writes a vector of them: their count, then each.
    void Put(Writer& w) const {
        w.Uint(size());
        Runs([&](std::span<const dsl::Value> run) {
            for (const auto& v : run) keep::Put(w, v);
        });
    }
};

std::optional<ListDelta> deltaOf(const Seq& list, const Seq& base, bool always) {
    // Where the base holds each of its runs, by the run's address: a value
    // that the list has from the very place the base has it from, as the
    // lists of a task and of one that requires it have their headers, is
    // found there without a look at it.
    struct Place {
        const dsl::Value* first = nullptr;
        std::size_t count = 0, at = 0;
    };
    std::vector<Place> places;
    std::size_t n = 0;
    base.Runs([&](std::span<const dsl::Value> run) {
        places.push_back(Place{run.data(), run.size(), n});
        n += run.size();
    });
    const std::less<const dsl::Value*> before;
    std::sort(places.begin(), places.end(), [&](const Place& a, const Place& b) { return before(a.first, b.first); });
    // Where each value of the base is, for the others: its first place, as
    // a list of files holds each once. Made when one is looked for: the
    // values by their hashes, then by their places, in one block.
    struct Where {
        std::size_t hash = 0;
        const dsl::Value* value = nullptr;
        std::size_t at = 0;
    };
    std::vector<Where> where;
    bool whereMade = false;
    auto placeOf = [&](const dsl::Value& v) -> std::optional<std::size_t> {
        if (!whereMade) {
            where.reserve(n);
            std::size_t k = 0;
            base.Runs([&](std::span<const dsl::Value> run) {
                for (const auto& b : run) {
                    where.push_back(Where{dsl::ValueHash{}(b), &b, k});
                    ++k;
                }
            });
            std::sort(where.begin(), where.end(), [](const Where& a, const Where& b) { return a.hash != b.hash ? a.hash < b.hash : a.at < b.at; });
            whereMade = true;
        }
        const std::size_t hash = dsl::ValueHash{}(v);
        auto it = std::lower_bound(where.begin(), where.end(), hash, [](const Where& a, std::size_t h) { return a.hash < h; });
        // The first of the base's values that equals it, which is it only
        // if identical too.
        for (; it != where.end() && it->hash == hash; ++it) {
            if (!(*it->value == v)) continue;
            if (!dsl::Identical(*it->value, v)) return std::nullopt;
            return it->at;
        }
        return std::nullopt;
    };
    ListDelta d;
    std::size_t fromBase = 0, size = 0;
    auto run = [&](std::size_t at, std::size_t count) {
        if (!d.parts.empty() && d.parts.back().run && d.parts.back().start + d.parts.back().count == at) {
            d.parts.back().count += count;
        } else {
            ListDelta::Part part;
            part.run = true;
            part.start = at;
            part.count = count;
            d.parts.push_back(std::move(part));
        }
        fromBase += count;
    };
    const std::size_t total = list.size();
    std::size_t others = 0;  // the values that aren't the base's
    bool little = false;     // the list holds too little of the base
    list.Runs([&](std::span<const dsl::Value> values) {
        if (little) return;
        size += values.size();
        for (std::size_t i = 0; i < values.size();) {
            const dsl::Value* v = &values[i];
            auto it = std::upper_bound(places.begin(), places.end(), v, [&](const dsl::Value* x, const Place& p) { return before(x, p.first); });
            if (it != places.begin() && before(v, std::prev(it)->first + std::prev(it)->count)) {
                const Place& p = *std::prev(it);
                const std::size_t off = static_cast<std::size_t>(v - p.first);
                const std::size_t count = std::min(p.count - off, values.size() - i);
                run(p.at + off, count);
                i += count;
                continue;
            }
            if (auto at = placeOf(*v)) {
                run(*at, 1);
            } else {
                // Not worth it once more than half of the list isn't the
                // base's: no copies of the rest for a delta that isn't used.
                if (!always && ++others * 2 > total) {
                    little = true;
                    return;
                }
                if (d.parts.empty() || d.parts.back().run) d.parts.emplace_back();
                d.parts.back().values.push_back(*v);
            }
            ++i;
        }
    });
    if (little) return std::nullopt;
    // Not worth it for a list that holds little of the base, or holds it
    // in pieces.
    if (!always && (fromBase * 2 < size || d.parts.size() * 4 > size)) return std::nullopt;
    return d;
}

}  // namespace

std::optional<ListDelta> DeltaOf(const ListStorage& list, const ListStorage& base, bool always) {
    return deltaOf(Seq{&list}, Seq{&base}, always);
}

std::optional<ListStorage> Apply(const ListDelta& d, const ListStorage& base) {
    ListStorage out;
    for (const auto& part : d.parts) {
        if (!part.run) {
            out.insert(out.end(), part.values.begin(), part.values.end());
            continue;
        }
        if (part.start > base.size() || part.count > base.size() - part.start) return std::nullopt;
        out.insert(out.end(), base.begin() + part.start, base.begin() + part.start + part.count);
    }
    return out;
}

KeptList::KeptList(const ident::Digest& d, ListStorage whole) : dsl::LazyVector<dsl::Value>(std::move(whole)), digest_(d) {
    const ListStorage& items = *this;
    pieces_.push_back(Piece{nullptr, 0, 0, std::span<const dsl::Value>(items)});
    piecesMade_.store(true, std::memory_order_release);
}

KeptList::KeptList(const ident::Digest& d, std::string bytes, std::size_t at, std::size_t count)
    : dsl::LazyVector<dsl::Value>(count), digest_(d), bytes_(std::move(bytes)), at_(at) {}

KeptList::KeptList(const ident::Digest& d, std::shared_ptr<const ListStorage> held)
    : dsl::LazyVector<dsl::Value>(held->size()), digest_(d), held_(std::move(held)) {
    pieces_.push_back(Piece{nullptr, 0, 0, std::span<const dsl::Value>(*held_)});
    piecesMade_.store(true, std::memory_order_release);
}

KeptList::KeptList(const ident::Digest& d, std::shared_ptr<const KeptList> base, ListDelta delta, std::size_t count)
    : dsl::LazyVector<dsl::Value>(count), digest_(d), base_(std::move(base)), delta_(std::move(delta)) {
    deltaMade_.store(true, std::memory_order_release);
    deltaPieces();
    piecesMade_.store(true, std::memory_order_release);
}

KeptList::KeptList(const ident::Digest& d, std::shared_ptr<const KeptList> base, std::string bytes, std::size_t at, std::size_t count)
    : dsl::LazyVector<dsl::Value>(count), digest_(d), base_(std::move(base)), bytes_(std::move(bytes)), at_(at) {}

void KeptList::deltaPieces() const {
    pieces_.reserve(delta_.parts.size());
    for (const auto& part : delta_.parts) {
        if (part.run) pieces_.push_back(Piece{base_.get(), part.start, part.count, {}});
        else pieces_.push_back(Piece{nullptr, 0, 0, std::span<const dsl::Value>(part.values)});
    }
}

void KeptList::makePieces() const {
    std::lock_guard lock(piecesMu_);
    if (piecesMade_.load(std::memory_order_relaxed)) return;
    if (base_) {
        (void)delta();
        deltaPieces();
    } else {
        // Kept whole: its values are its vector's.
        Make();
        const ListStorage& items = *this;
        pieces_.push_back(Piece{nullptr, 0, 0, std::span<const dsl::Value>(items)});
    }
    piecesMade_.store(true, std::memory_order_release);
}

const ListDelta& KeptList::delta() const {
    if (deltaMade_.load(std::memory_order_acquire)) return delta_;
    std::lock_guard lock(bytesMu_);
    if (deltaMade_.load(std::memory_order_relaxed)) return delta_;
    Reader r(bytes_);
    r.at = at_;
    Get(r, delta_);  // whole: Delta
    std::string().swap(bytes_);
    deltaMade_.store(true, std::memory_order_release);
    return delta_;
}

std::optional<std::size_t> KeptList::Whole(std::string_view bytes, std::size_t at) {
    if (at > bytes.size()) return std::nullopt;
    Reader r(bytes);
    r.at = at;
    const std::size_t n = r.Count();
    for (std::size_t k = 0; k < n; ++k) {
        if (!r.ok || !Codec<dsl::Value>::Skip(r)) return std::nullopt;
    }
    if (!r.ok || r.at != bytes.size()) return std::nullopt;
    return n;
}

// As Put writes a ListDelta: its parts, each whether it is a run, the
// run's start and count, and its values.
std::optional<std::vector<KeptList::Shape>> KeptList::Delta(std::string_view bytes, std::size_t at) {
    if (at > bytes.size()) return std::nullopt;
    Reader r(bytes);
    r.at = at;
    const std::size_t parts = r.Count();
    std::vector<Shape> out;
    out.reserve(parts);
    for (std::size_t p = 0; p < parts; ++p) {
        const std::uint8_t run = r.Byte();
        const std::uint64_t start = r.Uint(), count = r.Uint();
        const std::size_t values = r.Count();
        if (!r.ok || run > 1) return std::nullopt;
        for (std::size_t k = 0; k < values; ++k) {
            if (!Codec<dsl::Value>::Skip(r)) return std::nullopt;
        }
        out.push_back(run ? Shape{true, start, count} : Shape{false, 0, values});
    }
    if (!r.ok || r.at != bytes.size()) return std::nullopt;
    return out;
}

std::optional<std::size_t> KeptList::Sized(const std::vector<Shape>& d, std::size_t n) {
    std::size_t count = 0;
    for (const auto& part : d) {
        if (part.run && (part.start > n || part.count > n - part.start)) return std::nullopt;
        count += part.count;
    }
    return count;
}

KeptList::KeptList(std::shared_ptr<const KeptList> base, ListDelta delta, std::size_t count)
    : KeptList(ident::Digest{}, std::move(base), std::move(delta), count) {
    apart_ = false;
}

std::optional<std::size_t> KeptList::Sized(const ListDelta& d, std::size_t n) {
    std::size_t count = 0;
    for (const auto& part : d.parts) {
        if (!part.run) {
            count += part.values.size();
            continue;
        }
        if (part.start > n || part.count > n - part.start) return std::nullopt;
        count += part.count;
    }
    return count;
}

const ListStorage& KeptList::Items() const {
    if (held_) return *held_;
    Make();
    return *this;
}

std::shared_ptr<const ListStorage> KeptList::Storage(const std::shared_ptr<const KeptList>& self) {
    if (!self) return nullptr;
    if (self->held_) return self->held_;
    self->Make();
    return self;
}

void KeptList::Fill(ListStorage& into) const {
    if (held_) {
        into = *held_;
        return;
    }
    if (!base_) {
        // Kept whole, as its bytes: they go once the vector holds them.
        std::lock_guard lock(bytesMu_);
        Reader r(bytes_);
        r.at = at_;
        Get(r, into);  // whole: Whole
        std::string().swap(bytes_);
        return;
    }
    // The bases below it first, the deepest first: each then finds its
    // own made, and none calls further down than that.
    std::vector<const KeptList*> below;
    for (const KeptList* b = base_.get(); b && !b->held_ && !b->Made(); b = b->base_.get()) below.push_back(b);
    for (std::size_t i = below.size(); i-- > 0;) below[i]->Make();
    const ListStorage& base = base_->Items();
    into.reserve(Count());
    for (const auto& part : delta().parts) {
        if (!part.run) into.insert(into.end(), part.values.begin(), part.values.end());
        else into.insert(into.end(), base.begin() + part.start, base.begin() + part.start + part.count);  // in the base: Sized
    }
}

const MapStorage& KeptMap::Items() const {
    if (held_) return *held_;
    Make();
    return *this;
}

std::shared_ptr<const MapStorage> KeptMap::Storage(const std::shared_ptr<const KeptMap>& self) {
    if (!self) return nullptr;
    if (self->held_) return self->held_;
    self->Make();
    return self;
}

namespace {

std::size_t groupOf(std::string_view key) { return std::hash<std::string_view>()(key.substr(0, key.find('\n'))); }

// A map's entries as they are written (Put of a std::map): their count,
// then each key and value. Calls each(key, value) for each; false if the
// bytes aren't that.
template <class F>
bool entriesOf(Reader& r, F&& each) {
    const std::size_t n = r.Count();
    for (std::size_t k = 0; k < n && r.ok; ++k) {
        const std::string_view key = r.Bytes();
        const std::string_view value = r.Bytes();
        if (r.ok) each(key, value);
    }
    return r.ok;
}

}  // namespace

bool KeptMap::Whole(std::string_view bytes, std::size_t at) {
    Reader r(bytes);
    r.at = at;
    return at <= bytes.size() && entriesOf(r, [](std::string_view, std::string_view) {}) && r.at == bytes.size();
}

// As Put writes a MapDelta: the keys removed, then the entries added.
bool KeptMap::Delta(std::string_view bytes, std::size_t at) {
    if (at > bytes.size()) return false;
    Reader r(bytes);
    r.at = at;
    const std::size_t n = r.Count();
    for (std::size_t k = 0; k < n && r.ok; ++k) (void)r.Bytes();
    return r.ok && entriesOf(r, [](std::string_view, std::string_view) {}) && r.at == bytes.size();
}

const MapDelta& KeptMap::delta() const {
    if (deltaMade_.load(std::memory_order_acquire)) return delta_;
    std::lock_guard lock(bytesMu_);
    if (deltaMade_.load(std::memory_order_relaxed)) return delta_;
    Reader r(bytes_);
    r.at = at_;
    Get(r, delta_);  // whole: Delta
    std::string().swap(bytes_);
    deltaMade_.store(true, std::memory_order_release);
    return delta_;
}

void KeptMap::makeGroups() const {
    std::lock_guard lock(groupsMu_);
    if (groupsMade_.load(std::memory_order_relaxed)) return;
    if (base_) groups_ = base_->groups_;  // made: MayHaveGroup
    const std::size_t had = groups_.size();
    if (base_) {
        for (const auto& [key, value] : delta().added) groups_.push_back(groupOf(key));
    } else if (held_) {
        for (const auto& [key, value] : *held_) groups_.push_back(groupOf(key));
    } else {
        // Of its bytes, if it isn't made: the map isn't made for it. Fill
        // lets go of the bytes once the map holds its entries.
        std::lock_guard bytes(bytesMu_);
        if (!bytes_.empty()) {
            Reader r(bytes_);
            r.at = at_;
            entriesOf(r, [&](std::string_view key, std::string_view) { groups_.push_back(groupOf(key)); });
        } else {
            for (const auto& [key, value] : static_cast<const MapStorage&>(*this)) groups_.push_back(groupOf(key));
        }
    }
    std::sort(groups_.begin() + had, groups_.end());
    std::inplace_merge(groups_.begin(), groups_.begin() + had, groups_.end());
    groups_.erase(std::unique(groups_.begin(), groups_.end()), groups_.end());
    groupsMade_.store(true, std::memory_order_release);
}

bool KeptMap::MayHaveGroup(const std::string& group) const {
    if (!groupsMade_.load(std::memory_order_acquire)) {
        // Those of the maps below it first, the deepest first.
        std::vector<const KeptMap*> below;
        for (const KeptMap* b = this; b && !b->groupsMade_.load(std::memory_order_acquire); b = b->base_.get()) below.push_back(b);
        for (std::size_t i = below.size(); i-- > 0;) below[i]->makeGroups();
    }
    return std::binary_search(groups_.begin(), groups_.end(), std::hash<std::string_view>()(group));
}

void KeptMap::makeIndex() const {
    std::lock_guard lock(indexMu_);
    if (indexMade_.load(std::memory_order_relaxed)) return;
    const MapDelta& d = delta();
    index_.reserve(d.added.size() + d.removed.size());
    for (std::size_t i = 0; i < d.added.size(); ++i) {
        index_.push_back(Indexed{std::hash<std::string_view>()(d.added[i].first), static_cast<std::uint32_t>(i), false});
    }
    for (std::size_t i = 0; i < d.removed.size(); ++i) {
        index_.push_back(Indexed{std::hash<std::string_view>()(d.removed[i]), static_cast<std::uint32_t>(i), true});
    }
    std::sort(index_.begin(), index_.end());
    indexMade_.store(true, std::memory_order_release);
}

// As Apply makes the map: a key that a map adds is there whatever the maps
// below it say, one that it removes and doesn't add isn't, and any other is
// there if it is in the map below.
std::optional<bool> KeptMap::Has(const std::string& key) const {
    const std::size_t hash = std::hash<std::string_view>()(key);
    for (const KeptMap* m = this; m; m = m->base_.get()) {
        if (m->held_) return m->held_->contains(key);
        // One kept whole is made for it: it has nothing else to look in.
        if (m->Made() || !m->base_) return m->Items().contains(key);
        const MapDelta& d = m->delta();
        if (d.added.size() + d.removed.size() > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
        if (!m->indexMade_.load(std::memory_order_acquire)) m->makeIndex();
        bool removed = false;
        for (auto it = std::lower_bound(m->index_.begin(), m->index_.end(), Indexed{hash, 0, false}); it != m->index_.end() && it->hash == hash; ++it) {
            if (!it->removed && d.added[it->at].first == key) return true;
            if (it->removed && d.removed[it->at] == key) removed = true;
        }
        if (removed) return false;
    }
    return false;
}

void KeptMap::Fill(MapStorage& into) const {
    if (held_) {
        into = *held_;
        return;
    }
    if (!base_) {
        // Kept whole: its entries, in the order they were written in, a
        // map's. The bytes go once the map holds them (makeGroups).
        std::lock_guard lock(bytesMu_);
        Reader r(bytes_);
        r.at = at_;
        entriesOf(r, [&](std::string_view key, std::string_view value) { into.emplace_hint(into.end(), std::string(key), std::string(value)); });
        std::string().swap(bytes_);
        return;
    }
    // The bases below it first, the deepest first, as a list's.
    std::vector<const KeptMap*> below;
    for (const KeptMap* b = base_.get(); b && !b->held_ && !b->Made(); b = b->base_.get()) below.push_back(b);
    for (std::size_t i = below.size(); i-- > 0;) below[i]->Make();
    into = Apply(delta(), base_->Items());
}

std::optional<MapDelta> DeltaOf(const MapStorage& map, const MapStorage& base) {
    MapDelta d;
    auto a = map.begin();
    auto b = base.begin();
    std::size_t same = 0;
    while (a != map.end() || b != base.end()) {
        const int c = a == map.end() ? 1 : b == base.end() ? -1 : a->first.compare(b->first);
        if (c < 0) {
            d.added.emplace_back(a->first, a->second);
            ++a;
        } else if (c > 0) {
            d.removed.push_back(b->first);
            ++b;
        } else {
            if (a->second == b->second) ++same;
            else d.added.emplace_back(a->first, a->second);
            ++a;
            ++b;
        }
    }
    if (same * 2 < map.size()) return std::nullopt;
    return d;
}

MapStorage Apply(const MapDelta& d, const MapStorage& base) {
    MapStorage out = base;
    for (const auto& k : d.removed) out.erase(k);
    for (const auto& [k, v] : d.added) out.insert_or_assign(k, v);
    return out;
}

namespace {

// A map's entries in key order: those of a map, or of the maps that one
// which isn't made is of.
class Entries {
public:
    Entries(const MapStorage* made, const engine::LazyMap<std::string, std::string>* united) {
        if (united) {
            united_.emplace(*united->Leaves());
        } else {
            it_ = made->begin();
            end_ = made->end();
        }
    }
    // Those read from the maps already.
    explicit Entries(const std::vector<UnionEntry>& read) : read_(&read) {}
    const MapStorage::value_type* Next() {
        if (read_) return at_ < read_->size() ? (*read_)[at_++] : nullptr;
        if (united_) return united_->Next();
        return it_ == end_ ? nullptr : &*it_++;
    }

private:
    const std::vector<UnionEntry>* read_ = nullptr;
    std::size_t at_ = 0;
    std::optional<engine::UnionCursor<std::string, std::string>> united_;
    MapStorage::const_iterator it_, end_;
};

// DeltaOf, of entries: count is how many map has.
std::optional<MapDelta> deltaOf(Entries map, std::size_t count, Entries base) {
    MapDelta d;
    const auto* a = map.Next();
    const auto* b = base.Next();
    std::size_t same = 0;
    while (a || b) {
        const int c = !a ? 1 : !b ? -1 : a->first.compare(b->first);
        if (c < 0) {
            d.added.emplace_back(a->first, a->second);
            a = map.Next();
        } else if (c > 0) {
            d.removed.push_back(b->first);
            b = base.Next();
        } else {
            if (a->second == b->second) ++same;
            else d.added.emplace_back(a->first, a->second);
            a = map.Next();
            b = base.Next();
        }
        // Not worth it once more than half of the map isn't the base's:
        // no copies of the rest for a delta that isn't used.
        if (d.added.size() * 2 > count) return std::nullopt;
    }
    if (same * 2 < count) return std::nullopt;
    return d;
}

}  // namespace

// A blob's bytes: 0 and the storage, or 1, the base's hash and the delta.
// A map that is other maps and isn't made (united) is read from those,
// here and as the base of another, and stays unmade.
std::optional<ident::Digest> BlobStore::keepMap(const std::shared_ptr<const MapStorage>& s, const engine::LazyMap<std::string, std::string>* united,
                                                const std::vector<std::shared_ptr<const MapStorage>>& bases) {
    if (!s) return std::nullopt;
    Known<MapStorage>& k = maps_;
    {
        std::lock_guard lock(mu_);
        if (auto it = k.digest.find(s.get()); it != k.digest.end()) return it->second.first;
    }
    UnionWritten written;
    if (united) {
        // Not one of less than Least without a look at its entries: maps
        // that share keys have fewer than their sizes say.
        std::size_t most = 0;
        for (const auto& leaf : *united->Leaves()) most += leaf->size();
        if (most < Least) return std::nullopt;
    } else if (s->size() < Least) {
        return std::nullopt;
    }
    // The big ones one at a time: task instances that require each other
    // are evaluated together and each keeps much the same big maps, and
    // the first of them is to be there as the base of the others.
    std::unique_lock big(bigMu_, std::defer_lock);
    {
        std::size_t most = 0;
        if (united) {
            for (const auto& leaf : *united->Leaves()) most += leaf->size();
        } else {
            most = s->size();
        }
        if (most >= Big) big.lock();
    }
    std::vector<UnionEntry> read;  // of one that isn't made: its entries, read from the maps once
    if (united) {
        read = UnionEntries(*united->Leaves());
        if (read.size() < Least) return std::nullopt;
        written = UnionDigest(read);
    } else {
        written.count = s->size();
        written.digest = DigestOf(*s, memo_);
    }
    const std::size_t size = written.count;
    const ident::Digest digest = written.digest;
    bool kept;
    {
        std::lock_guard lock(mu_);
        kept = k.storage.contains(digest);
    }
    if (!kept && !store_->TouchBlob(digest)) {
        // What it may add to: of the bases that are kept, the one nearest
        // it in size (the last of them: storage of the same record that
        // differs in a value or two) and the biggest, which most likely
        // holds the most of it; then the biggest kept in this session,
        // which does for task instances that require each other. A base
        // of less than half its size can't hold half of it.
        struct From {
            std::shared_ptr<const MapStorage> base;
            const engine::LazyMap<std::string, std::string>* united;
            ident::Digest digest;
        };
        std::vector<From> from;
        {
            std::lock_guard lock(mu_);
            // Of a base that is known: an unmade one isn't read as a map.
            auto sizeOf = [&](const std::shared_ptr<const MapStorage>& b) {
                auto it = unitedMaps_.find(b.get());
                return it != unitedMaps_.end() ? it->second.count : b->size();
            };
            auto away = [&](const std::shared_ptr<const MapStorage>& b) { return sizeOf(b) > size ? sizeOf(b) - size : size - sizeOf(b); };
            std::shared_ptr<const MapStorage> nearest, biggest;
            for (const auto& b : bases) {
                if (!b || b == s || !k.digest.contains(b.get()) || sizeOf(b) * 2 < size) continue;
                if (!nearest || away(b) <= away(nearest)) nearest = b;
                if (!biggest || sizeOf(b) > sizeOf(biggest)) biggest = b;
            }
            for (const auto& b : {nearest, biggest, k.biggest}) {
                if (!b || b == s || sizeOf(b) * 2 < size) continue;
                if (std::any_of(from.begin(), from.end(), [&](const auto& f) { return f.base == b; })) continue;
                auto it = unitedMaps_.find(b.get());
                from.push_back(From{b, it != unitedMaps_.end() ? it->second.map : nullptr, k.digest.at(b.get()).first});
            }
        }
        // Whole only if nothing it adds to makes it smaller: a map that
        // isn't made is then written from the maps it is of.
        std::string bytes;
        std::size_t whole = written.bytes + 1;
        if (!united) {
            Writer w;
            w.Byte(0);
            Put(w, *s);
            bytes = std::move(w.out);
            whole = bytes.size();
        }
        std::size_t least = whole;
        for (const auto& f : from) {
            auto delta = deltaOf(united ? Entries(read) : Entries(s.get(), nullptr), size, Entries(f.base.get(), f.united));
            if (!delta) continue;
            Writer w;
            w.Byte(1);
            Put(w, f.digest);
            Put(w, *delta);
            if (w.out.size() < least) {
                bytes = std::move(w.out);
                least = bytes.size();
            }
            if (least * 8 < whole) break;  // good enough
        }
        if (bytes.empty()) {
            Writer w;
            w.out.reserve(whole);
            w.Byte(0);
            PutUnion(w, read);
            bytes = std::move(w.out);
        }
        store_->WriteBlob(digest, bytes);
    }
    std::lock_guard lock(mu_);
    // Known as what it is from here on: the store holds it.
    if (united) unitedMaps_.emplace(s.get(), United{united, size});
    k.digest.emplace(s.get(), std::pair{digest, s});
    auto [it, added] = k.storage.emplace(digest, s);  // holds it: no other storage gets its address
    auto sizeOf = [&](const std::shared_ptr<const MapStorage>& b) {
        auto u = unitedMaps_.find(b.get());
        return u != unitedMaps_.end() ? u->second.count : b->size();
    };
    if (added && (!k.biggest || size > sizeOf(k.biggest))) k.biggest = s;
    return digest;
}

const dsl::LazyVector<dsl::Value>* BlobStore::runsOf(const ListStorage* storage) const {
    auto it = runLists_.find(storage);
    return it == runLists_.end() ? nullptr : it->second;
}

// As keep, of a list that may be in runs and not made: it and the bases
// are read by their runs.
std::optional<ident::Digest> BlobStore::keepList(const std::shared_ptr<const ListStorage>& s, const dsl::LazyVector<dsl::Value>* runs,
                                                 const std::vector<std::shared_ptr<const ListStorage>>& bases) {
    if (!s) return std::nullopt;
    const Seq list{s.get(), runs};
    if (list.size() < Least) return std::nullopt;
    Known<ListStorage>& k = lists_;
    {
        std::lock_guard lock(mu_);
        if (auto it = k.digest.find(s.get()); it != k.digest.end()) return it->second.first;
        // Known as what it is from here on: its storage is held below, or
        // by the caller until then.
        if (runs) runLists_.emplace(s.get(), runs);
    }
    std::unique_lock big(bigMu_, std::defer_lock);
    if (list.size() >= Big) big.lock();
    ident::Digest digest;
    {
        Writer w;
        w.digests = true;
        w.memo = memo_;
        list.Put(w);
        digest = ident::HashBytes(w.out);
    }
    bool kept;
    {
        std::lock_guard lock(mu_);
        kept = k.storage.contains(digest);
    }
    if (!kept && !store_->TouchBlob(digest)) {
        // What it may add to: as keep chooses them.
        struct From {
            std::shared_ptr<const ListStorage> held;
            Seq list;
            ident::Digest digest;
        };
        std::vector<From> from;
        {
            std::lock_guard lock(mu_);
            auto seqOf = [&](const std::shared_ptr<const ListStorage>& b) { return Seq{b.get(), runsOf(b.get())}; };
            std::shared_ptr<const ListStorage> nearest, biggest;
            std::size_t nearestAway = 0, biggestSize = 0;
            auto away = [&](std::size_t size) { return size > list.size() ? size - list.size() : list.size() - size; };
            for (const auto& b : bases) {
                if (!b || b == s || !k.digest.contains(b.get())) continue;
                const std::size_t size = seqOf(b).size();
                if (size * 2 < list.size()) continue;
                if (!nearest || away(size) <= nearestAway) {
                    nearest = b;
                    nearestAway = away(size);
                }
                if (!biggest || size > biggestSize) {
                    biggest = b;
                    biggestSize = size;
                }
            }
            for (const auto& b : {nearest, biggest, k.biggest}) {
                if (!b || b == s || seqOf(b).size() * 2 < list.size()) continue;
                if (std::any_of(from.begin(), from.end(), [&](const auto& f) { return f.held == b; })) continue;
                from.push_back(From{b, seqOf(b), k.digest.at(b.get()).first});
            }
        }
        std::string bytes;
        {
            Writer w;
            w.Byte(0);
            list.Put(w);
            bytes = std::move(w.out);
        }
        const std::size_t whole = bytes.size();
        for (const auto& f : from) {
            auto delta = deltaOf(list, f.list, /*always=*/false);
            if (!delta) continue;
            Writer w;
            w.Byte(1);
            Put(w, f.digest);
            Put(w, *delta);
            if (w.out.size() < bytes.size()) bytes = std::move(w.out);
            if (bytes.size() * 8 < whole) break;  // good enough
        }
        store_->WriteBlob(digest, bytes);
    }
    std::lock_guard lock(mu_);
    k.digest.emplace(s.get(), std::pair{digest, s});
    auto [it, added] = k.storage.emplace(digest, s);  // holds it: no other storage gets its address
    if (added && (!k.biggest || list.size() > Seq{k.biggest.get(), runsOf(k.biggest.get())}.size())) k.biggest = s;
    return digest;
}

// Follows the bases down to storage that is known, or kept whole, then
// makes each one above it: not by calling itself, as a chain of bases is
// as long as the chain of task instances that require each other.
std::optional<ident::Digest> BlobStore::Keep(const std::shared_ptr<const ListStorage>& list, const std::vector<std::shared_ptr<const ListStorage>>& bases) {
    return keepList(list, nullptr, bases);
}
std::optional<ident::Digest> BlobStore::Keep(const dsl::CowVector<dsl::Value>& list, const std::vector<std::shared_ptr<const ListStorage>>& bases) {
    const auto* lazy = list.Pieces();
    if (lazy && lazy->InRuns()) return keepList(list.Hold(), lazy, bases);
    return keepList(list.Share(), nullptr, bases);
}
std::optional<ident::Digest> BlobStore::Keep(const std::shared_ptr<const MapStorage>& map, const std::vector<std::shared_ptr<const MapStorage>>& bases) {
    return keepMap(map, nullptr, bases);
}
std::optional<ident::Digest> BlobStore::Keep(const engine::SharedMap<std::string, std::string>& map,
                                             const std::vector<std::shared_ptr<const MapStorage>>& bases) {
    const auto* lazy = map.Kept();
    if (lazy && lazy->Leaves() && !lazy->Made()) return keepMap(map.Hold(), lazy, bases);
    return keepMap(map.Share(), nullptr, bases);
}
// A list is read as it is kept: follows the bases down to one that is
// known, or kept whole, as load does, and makes a KeptList of each above
// it, none of them a vector yet.
std::shared_ptr<const KeptList> BlobStore::loadList(const ident::Digest& want) {
    Known<ListStorage>& k = lists_;
    auto add = [&](std::shared_ptr<const KeptList> made) {
        std::lock_guard lock(mu_);
        auto [it, added] = nodes_.emplace(*made->Digest(), std::move(made));
        if (added && !it->second->Held()) {
            // Known by its hash and by the address of its vector, as
            // storage that is kept is: a record that holds it again finds
            // its hash without it being made.
            std::shared_ptr<const ListStorage> storage = it->second;
            k.storage.emplace(it->first, storage);
            k.digest.emplace(storage.get(), std::pair{it->first, storage});
        }
        return it->second;
    };
    struct Above {
        ident::Digest digest;
        ListDelta delta;  // made, if it isn't told of its bytes
        std::optional<std::vector<KeptList::Shape>> shape;
        std::string bytes;  // its file's
        std::size_t at = 0;  // where its delta is in them
    };
    std::vector<Above> above;  // want first
    std::shared_ptr<const KeptList> base;
    ident::Digest d = want;
    for (;;) {
        std::shared_ptr<const ListStorage> held;
        const dsl::LazyVector<dsl::Value>* heldRuns = nullptr;
        {
            std::lock_guard lock(mu_);
            if (auto it = nodes_.find(d); it != nodes_.end()) {
                base = it->second;
                break;
            }
            // Kept by this session, as a vector, or as a list in runs.
            if (auto it = k.storage.find(d); it != k.storage.end()) {
                held = it->second;
                heldRuns = runsOf(held.get());
            }
        }
        if (held) {
            // A list in runs is a vector from here on: a kept list's base
            // is read as one.
            if (heldRuns) heldRuns->Make();
            base = add(std::make_shared<KeptList>(d, std::move(held)));
            break;
        }
        bool read = false;
        ident::Digest next{};
        if (auto bytes = above.size() < longest ? store_->ReadBlob(d) : std::nullopt) {
            Reader r(*bytes);
            const std::uint8_t kind = r.Byte();
            // A list whose values are told without being made, as a
            // list of files is, stays its bytes; any other is made here.
            if (kind == 0) {
                if (auto count = r.ok ? KeptList::Whole(*bytes, r.at) : std::nullopt) {
                    if (*count > 0) base = add(std::make_shared<KeptList>(d, std::move(*bytes), r.at, *count));
                } else {
                    ListStorage whole;
                    Get(r, whole);
                    if (r.ok && r.at == bytes->size() && !whole.empty()) base = add(std::make_shared<KeptList>(d, std::move(whole)));
                }
            } else if (kind == 1) {
                Get(r, next);
                if (auto shape = r.ok ? KeptList::Delta(*bytes, r.at) : std::nullopt) {
                    above.push_back(Above{d, {}, std::move(shape), std::move(*bytes), r.at});
                    read = true;
                } else {
                    ListDelta delta;
                    Get(r, delta);
                    if (r.ok && r.at == bytes->size()) {
                        above.push_back(Above{d, std::move(delta), std::nullopt, {}, 0});
                        read = true;
                    }
                }
            }
        }
        if (base) break;
        if (!read) {
            // One that can't be read is in the way of keeping it again, and
            // so are those made of it.
            if (store_->HasBlob(d)) store_->DropBlob(d);
            for (const auto& a : above) store_->DropBlob(a.digest);
            return nullptr;
        }
        d = next;
    }
    for (std::size_t i = above.size(); i-- > 0;) {
        Above& a = above[i];
        auto count = a.shape ? KeptList::Sized(*a.shape, base->Count()) : KeptList::Sized(a.delta, base->Count());
        if (!count || *count == 0) {
            for (std::size_t j = 0; j <= i; ++j) store_->DropBlob(above[j].digest);
            return nullptr;
        }
        base = add(a.shape ? std::make_shared<KeptList>(a.digest, base, std::move(a.bytes), a.at, *count)
                           : std::make_shared<KeptList>(a.digest, base, std::move(a.delta), *count));
    }
    return base;
}

std::optional<std::string> BlobStore::Near(const std::shared_ptr<const ListStorage>& s, const std::vector<std::shared_ptr<const ListStorage>>& bases,
                                           const dsl::LazyVector<dsl::Value>* runs) {
    if (!s) return std::nullopt;
    const Seq list{s.get(), runs};
    if (list.size() < Least || list.size() >= NearUnder) return std::nullopt;
    // Of the bases that are kept apart, the last few of about its size:
    // the list of the job before it, or of the first of its task instance.
    constexpr std::size_t tries = 4;
    struct From {
        std::shared_ptr<const ListStorage> held;
        Seq list;
        ident::Digest digest;
    };
    std::vector<From> from;
    {
        std::lock_guard lock(mu_);
        // Kept apart itself, as the base of others: by its hash then.
        if (lists_.digest.contains(s.get())) return std::nullopt;
        for (std::size_t i = bases.size(); i-- > 0 && from.size() < tries;) {
            const auto& b = bases[i];
            if (!b || b == s) continue;
            // Only one that is kept apart is read: as the vector it is, or
            // by its runs.
            auto it = lists_.digest.find(b.get());
            if (it == lists_.digest.end()) continue;
            const Seq base{b.get(), runsOf(b.get())};
            const std::size_t away = base.size() > list.size() ? base.size() - list.size() : list.size() - base.size();
            if (away > NearValues) continue;
            from.push_back(From{b, base, it->second.first});
        }
    }
    for (const auto& [held, base, baseDigest] : from) {
        auto delta = deltaOf(list, base, /*always=*/true);
        if (!delta) continue;
        std::size_t own = 0;
        for (const auto& part : delta->parts) own += part.values.size();
        if (own > NearValues) continue;
        Writer w;
        Put(w, baseDigest);
        Put(w, *delta);
        return std::move(w.out);
    }
    return std::nullopt;
}

dsl::CowVector<dsl::Value> BlobStore::LazyNear(std::string_view bytes) {
    Reader r(bytes);
    ident::Digest baseDigest{};
    ListDelta delta;
    Get(r, baseDigest);
    Get(r, delta);
    if (!r.ok || r.at != bytes.size()) return {};
    auto base = loadList(baseDigest);
    if (!base) return {};
    auto count = KeptList::Sized(delta, base->Count());
    if (!count || *count == 0) return {};
    return dsl::CowVector<dsl::Value>::Lazy(std::make_shared<KeptList>(std::move(base), std::move(delta), *count));
}

std::shared_ptr<const ListStorage> BlobStore::List(const ident::Digest& d) { return KeptList::Storage(loadList(d)); }
dsl::CowVector<dsl::Value> BlobStore::Lazy(const ident::Digest& d) {
    auto node = loadList(d);
    if (!node) return {};
    // Storage that the session holds as a vector is that vector.
    if (node->Held()) return dsl::CowVector<dsl::Value>(KeptList::Storage(node));
    return dsl::CowVector<dsl::Value>::Lazy(std::move(node));
}
// A map is read as it is kept, as a list is (loadList).
std::shared_ptr<const KeptMap> BlobStore::loadMap(const ident::Digest& want) {
    Known<MapStorage>& k = maps_;
    auto add = [&](std::shared_ptr<const KeptMap> made) {
        std::lock_guard lock(mu_);
        auto [it, added] = mapNodes_.emplace(*made->Digest(), std::move(made));
        if (added && !it->second->Held()) {
            std::shared_ptr<const MapStorage> storage = it->second;
            k.storage.emplace(it->first, storage);
            k.digest.emplace(storage.get(), std::pair{it->first, storage});
        }
        return it->second;
    };
    struct Above {
        ident::Digest digest;
        std::string bytes;  // its file's
        std::size_t at;     // where its delta is in them
    };
    std::vector<Above> above;  // want first
    std::shared_ptr<const KeptMap> base;
    ident::Digest d = want;
    for (;;) {
        std::shared_ptr<const MapStorage> held;
        const engine::LazyMap<std::string, std::string>* heldUnited = nullptr;
        {
            std::lock_guard lock(mu_);
            if (auto it = mapNodes_.find(d); it != mapNodes_.end()) {
                base = it->second;
                break;
            }
            // Kept by this session, as a map, or as the maps it is of.
            if (auto it = k.storage.find(d); it != k.storage.end()) {
                held = it->second;
                if (auto u = unitedMaps_.find(held.get()); u != unitedMaps_.end()) heldUnited = u->second.map;
            }
        }
        if (held) {
            // One that isn't made is a map from here on: a kept map's base
            // is read as one.
            if (heldUnited) heldUnited->Make();
            base = add(std::make_shared<KeptMap>(d, std::move(held)));
            break;
        }
        bool read = false;
        ident::Digest next{};
        if (auto bytes = above.size() < longest ? store_->ReadBlob(d) : std::nullopt) {
            Reader r(*bytes);
            const std::uint8_t kind = r.Byte();
            // Neither is made of the bytes here: only told to be whole.
            if (kind == 0) {
                if (r.ok && KeptMap::Whole(*bytes, r.at)) base = add(std::make_shared<KeptMap>(d, std::move(*bytes), r.at));
            } else if (kind == 1) {
                Get(r, next);
                if (r.ok && KeptMap::Delta(*bytes, r.at)) {
                    above.push_back(Above{d, std::move(*bytes), r.at});
                    read = true;
                }
            }
        }
        if (base) break;
        if (!read) {
            // One that can't be read is in the way of keeping it again, and
            // so are those made of it.
            if (store_->HasBlob(d)) store_->DropBlob(d);
            for (const auto& a : above) store_->DropBlob(a.digest);
            return nullptr;
        }
        d = next;
    }
    for (std::size_t i = above.size(); i-- > 0;) base = add(std::make_shared<KeptMap>(above[i].digest, base, std::move(above[i].bytes), above[i].at));
    return base;
}

std::shared_ptr<const MapStorage> BlobStore::Map(const ident::Digest& d) { return KeptMap::Storage(loadMap(d)); }
engine::SharedMap<std::string, std::string> BlobStore::LazyMap(const ident::Digest& d) {
    {
        // One this session kept from the maps it is of is that, unmade.
        std::lock_guard lock(mu_);
        if (auto it = maps_.storage.find(d); it != maps_.storage.end()) {
            if (auto u = unitedMaps_.find(it->second.get()); u != unitedMaps_.end()) {
                return engine::SharedMap<std::string, std::string>::Lazy(
                    std::shared_ptr<const engine::LazyMap<std::string, std::string>>(it->second, u->second.map));
            }
        }
    }
    auto node = loadMap(d);
    if (!node) return {};
    // Storage that the session holds as a map is that map.
    if (node->Held()) return engine::SharedMap<std::string, std::string>::Sharing(KeptMap::Storage(node));
    return engine::SharedMap<std::string, std::string>::Lazy(std::move(node));
}

}  // namespace jolt::keep

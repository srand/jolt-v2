// A std::map that copies share until one of them changes (copy on write).
#pragma once

#include <gopp/sync.hpp>

#include <array>
#include <atomic>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace jolt::engine {

// A map that isn't made until it is read: the map of where a task
// instance's dependencies' files are staged, kept as what it adds to that
// of a task instance it requires (ENGINE-020, ADR-0025), which a build
// that runs none of its jobs never reads. It is the map that a SharedMap
// shares, empty until Make fills it.
template <class K, class V>
class LazyMap : public std::map<K, V> {
public:
    LazyMap() = default;
    // A map that is made from the start.
    explicit LazyMap(std::map<K, V> made) : std::map<K, V>(std::move(made)), made_(true) {}
    LazyMap(const LazyMap&) = delete;
    LazyMap& operator=(const LazyMap&) = delete;
    virtual ~LazyMap() = default;

    bool Made() const { return made_.load(std::memory_order_acquire); }
    // Fills the map, once; from any thread.
    void Make() const {
        if (Made()) return;
        std::lock_guard lock(mu_);
        if (made_.load(std::memory_order_relaxed)) return;
        // The map isn't a const object, and nothing reads it before made_
        // says so.
        Fill(const_cast<std::map<K, V>&>(static_cast<const std::map<K, V>&>(*this)));
        made_.store(true, std::memory_order_release);
    }
    // The hash that its content is kept under, if it is kept.
    virtual const std::array<unsigned char, 32>* Digest() const { return nullptr; }
    // False only if no key starts with group and a newline, as the keys
    // of the files of one producer do (StagedKey): answered without
    // making the map, by one that can.
    virtual bool MayHaveGroup(const K&) const { return true; }
    // Whether it has the key, as the made map would say: answered without
    // making the map, by one that can.
    virtual std::optional<bool> Has(const K&) const { return std::nullopt; }
    // The value of the key, null if it has none, as the made map would
    // say: answered without making the map, by one that can.
    virtual std::optional<const V*> Value(const K&) const { return std::nullopt; }
    // The maps it is, one over another, if that is how it knows its
    // entries (UnionMap): every entry of the first, then those of each
    // next whose keys the ones before it don't have. They are made maps,
    // each once, which the map holds; who reads its entries from them
    // (UnionCursor) needn't make it. Null for any other map.
    virtual const std::vector<std::shared_ptr<const std::map<K, V>>>* Leaves() const { return nullptr; }

protected:
    // Puts its entries into the map. Called once.
    virtual void Fill(std::map<K, V>& into) const = 0;

private:
    mutable std::atomic<bool> made_{false};
    mutable gopp::sync::Mutex mu_;
};

template <class K, class V>
class MapWalk;

// Reads like a const std::map<K, V>; copying it copies a pointer. Changing
// it (operator[], emplace, insert, insert_or_assign, erase, clear) copies
// the map first if another SharedMap shares it. Every job of a task
// instance is given the same map of where its dependencies' artifacts are
// staged (RunRequest::staged, CXX-001), which has an entry for each of
// their files: a copy each would make memory grow with jobs times files.
template <class K, class V>
class SharedMap {
public:
    using map_type = std::map<K, V>;
    using key_type = K;
    using mapped_type = V;
    using value_type = typename map_type::value_type;
    using size_type = typename map_type::size_type;
    using const_iterator = typename map_type::const_iterator;
    using iterator = const_iterator;

    SharedMap() = default;
    SharedMap(map_type m) : m_(std::make_shared<map_type>(std::move(m))) {}
    SharedMap(std::initializer_list<value_type> il) : m_(std::make_shared<map_type>(il)) {}

    const_iterator begin() const { return get().begin(); }
    const_iterator end() const { return get().end(); }
    const_iterator find(const K& k) const { return get().find(k); }
    const_iterator lower_bound(const K& k) const { return get().lower_bound(k); }
    // A lazy map that isn't made yet and can tell without isn't made for it.
    bool contains(const K& k) const {
        if (const auto* kept = Kept(); kept && !kept->Made()) {
            if (auto has = kept->Has(k)) return *has;
        }
        return get().contains(k);
    }
    size_type count(const K& k) const { return get().count(k); }
    // The value of the key, null if it has none. A lazy map that isn't
    // made yet and can tell without isn't made for it: a job that runs
    // asks where the files it names are staged, a few of the many its
    // task instance's dependencies have.
    const V* Find(const K& k) const {
        if (const auto* kept = Kept(); kept && !kept->Made()) {
            if (auto v = kept->Value(k)) return *v;
        }
        const map_type& m = get();
        auto it = m.find(k);
        return it == m.end() ? nullptr : &it->second;
    }
    const V& at(const K& k) const {
        if (const V* v = Find(k)) return *v;
        return get().at(k);  // throws
    }
    // Its entries in key order, to go through with a range-based for. A
    // lazy map that is other maps and isn't made yet is read from those
    // (UnionCursor), and isn't made for it. The map must outlive the walk.
    MapWalk<K, V> Each() const;
    size_type size() const { return get().size(); }
    // A map that is other maps (LazyMap::Leaves), none of them empty,
    // isn't made for it.
    bool empty() const {
        if (const auto* kept = Kept(); kept && !kept->Made()) {
            if (const auto* leaves = kept->Leaves()) return leaves->empty();
        }
        return get().empty();
    }
    // The map itself, to read.
    const map_type& Map() const { return get(); }

    V& operator[](const K& k) { return own()[k]; }
    template <class... A>
    std::pair<typename map_type::iterator, bool> emplace(A&&... a) {
        return own().emplace(std::forward<A>(a)...);
    }
    template <class... A>
    auto insert(A&&... a) {
        return own().insert(std::forward<A>(a)...);
    }
    template <class M>
    std::pair<typename map_type::iterator, bool> insert_or_assign(const K& k, M&& v) {
        return own().insert_or_assign(k, std::forward<M>(v));
    }
    size_type erase(const K& k) { return own().erase(k); }
    void clear() {
        m_.reset();
        lazy_ = false;
    }

    // Whether the two share one map (for tests).
    bool SharesWith(const SharedMap& o) const { return m_ && m_ == o.m_; }

    // The storage, to share read-only, and a map that shares a storage:
    // what a kept record writes once for the maps that share it (ADR-0025).
    // A lazy map is made first.
    std::shared_ptr<const map_type> Share() const {
        make();
        return m_;
    }
    static SharedMap Sharing(std::shared_ptr<const map_type> shared) {
        SharedMap m;
        m.m_ = std::const_pointer_cast<map_type>(std::move(shared));
        return m;
    }
    // Shares a map that is made when it is first read.
    static SharedMap Lazy(std::shared_ptr<const LazyMap<K, V>> lazy) {
        SharedMap m;
        m.lazy_ = lazy != nullptr;
        m.m_ = std::const_pointer_cast<LazyMap<K, V>>(std::move(lazy));
        return m;
    }
    // The storage as it is, a lazy map not made: for who holds it, or
    // knows it by its address.
    std::shared_ptr<const map_type> Hold() const { return m_; }
    // The lazy map it shares, made or not; null if it shares none.
    const LazyMap<K, V>* Kept() const { return m_ && lazy_ ? static_cast<const LazyMap<K, V>*>(m_.get()) : nullptr; }
    // Whether it shares a map at all, made or not.
    bool HasStorage() const { return m_ != nullptr; }
    // False only if no key starts with group and a newline. A lazy map
    // that isn't made yet isn't made for it.
    bool MayHaveGroup(const K& group) const {
        if (!m_) return false;
        if (const auto* kept = Kept(); kept && !kept->Made()) return kept->MayHaveGroup(group);
        return true;
    }

    friend bool operator==(const SharedMap& a, const SharedMap& b) { return a.m_ == b.m_ || a.get() == b.get(); }

private:
    void make() const {
        if (m_ && lazy_) static_cast<const LazyMap<K, V>*>(m_.get())->Make();
    }
    const map_type& get() const {
        static const map_type none;
        if (!m_) return none;
        make();
        return *m_;
    }
    // The map, its own: copied first if shared. Only this SharedMap holds
    // it when use_count() is 1, so no other can be copying it meanwhile. A
    // lazy map is another's: made, and copied.
    map_type& own() {
        if (!m_) {
            m_ = std::make_shared<map_type>();
        } else if (lazy_ || m_.use_count() > 1) {
            make();
            m_ = std::make_shared<map_type>(*m_);
        }
        lazy_ = false;
        return *m_;
    }

    std::shared_ptr<map_type> m_;
    bool lazy_ = false;  // m_ is a LazyMap
};

// The entries of maps one over another (LazyMap::Leaves), in key order,
// each key once, from the first of the maps that has it: read from the
// maps as they are, without a map of them all. The maps must outlive it.
template <class K, class V>
class UnionCursor {
public:
    using Map = std::map<K, V>;
    using Entry = typename Map::value_type;

    explicit UnionCursor(const std::vector<std::shared_ptr<const Map>>& maps) {
        heap_.reserve(maps.size());
        for (std::size_t k = 0; k < maps.size(); ++k) {
            if (maps[k] && !maps[k]->empty()) heap_.push_back(At{maps[k]->begin(), maps[k]->end(), k});
        }
        std::make_heap(heap_.begin(), heap_.end(), after);
        take();
    }
    // The next entry; null after the last.
    const Entry* Next() {
        while (has_) {
            const Entry* e = &*cur_.it;
            // The first of its map since the map was taken up may be a key
            // that a map before it had: not again. The others come after
            // the last, as a map's keys do.
            const bool again = first_ && last_ && !(last_->first < e->first);
            first_ = false;
            if (++cur_.it == cur_.end) {
                take();
            } else if (!alone_ && !(cur_.it->first < heap_.front().it->first)) {
                heap_.push_back(cur_);
                std::push_heap(heap_.begin(), heap_.end(), after);
                take();
            }
            if (again) continue;
            last_ = e;
            return e;
        }
        return nullptr;
    }

private:
    struct At {
        typename Map::const_iterator it, end;
        std::size_t map = 0;  // its place among the maps
    };
    // Whether a's first key comes after b's, or is b's and a is the later
    // map: the heap's first is the one to read next.
    static bool after(const At& a, const At& b) {
        if (b.it->first < a.it->first) return true;
        if (a.it->first < b.it->first) return false;
        return a.map > b.map;
    }
    // Takes up the map whose first key is the least, the earliest map of
    // those with that key.
    void take() {
        has_ = !heap_.empty();
        if (!has_) return;
        std::pop_heap(heap_.begin(), heap_.end(), after);
        cur_ = heap_.back();
        heap_.pop_back();
        first_ = true;
        // All of it comes before every other map's first key, as the files
        // of one task come before those of the next: read without a look
        // at the others.
        alone_ = heap_.empty() || std::prev(cur_.end)->first < heap_.front().it->first;
    }

    std::vector<At> heap_;
    At cur_{};
    bool has_ = false, first_ = false, alone_ = false;
    const Entry* last_ = nullptr;
};

// A map's entries in key order, for a range-based for (SharedMap::Each):
// those of a map, or of maps one over another.
template <class K, class V>
class MapWalk {
public:
    using Map = std::map<K, V>;
    using Entry = typename Map::value_type;
    struct End {};
    class Iter {
    public:
        explicit Iter(const Map& made) : it_(made.begin()), end_(made.end()) { cur_ = it_ == end_ ? nullptr : &*it_; }
        explicit Iter(const std::vector<std::shared_ptr<const Map>>& maps) : united_(std::in_place, maps) { cur_ = united_->Next(); }
        const Entry& operator*() const { return *cur_; }
        Iter& operator++() {
            if (united_) cur_ = united_->Next();
            else cur_ = ++it_ == end_ ? nullptr : &*it_;
            return *this;
        }
        bool operator!=(End) const { return cur_ != nullptr; }

    private:
        const Entry* cur_ = nullptr;
        std::optional<UnionCursor<K, V>> united_;
        typename Map::const_iterator it_, end_;
    };

    explicit MapWalk(const Map* made) : made_(made) {}
    explicit MapWalk(const std::vector<std::shared_ptr<const Map>>* maps) : maps_(maps) {}
    Iter begin() const { return maps_ ? Iter(*maps_) : Iter(*made_); }
    End end() const { return {}; }

private:
    const Map* made_ = nullptr;
    const std::vector<std::shared_ptr<const Map>>* maps_ = nullptr;
};

template <class K, class V>
MapWalk<K, V> SharedMap<K, V>::Each() const {
    if (const auto* kept = Kept(); kept && !kept->Made()) {
        if (const auto* leaves = kept->Leaves()) return MapWalk<K, V>(leaves);
    }
    return MapWalk<K, V>(&get());
}

// A map that is other maps, one over another: every entry of the first,
// then those of each next whose keys the ones before it don't have. The
// map of where a task instance's dependencies' files are staged is each
// dependency's own map over the one that dependency passes up (CXX-001):
// held as that, it is as big as the number of task instances below, not
// as the number of their files, which every task instance would hold a
// copy of. It is made into a map only when it is read as one, as a job
// that runs does; what is kept of it is read from the maps (UnionCursor).
template <class K, class V>
class UnionMap final : public LazyMap<K, V> {
public:
    using Map = std::map<K, V>;

    // The maps, in order. One that is such a map itself, and not made, is
    // the maps it is of; any other is made, if it isn't, and held.
    explicit UnionMap(const std::vector<SharedMap<K, V>>& maps) {
        std::vector<const Map*> seen;  // sorted
        auto add = [&](std::shared_ptr<const Map> leaf) {
            if (!leaf || leaf->empty()) return;
            auto at = std::lower_bound(seen.begin(), seen.end(), leaf.get(), std::less<const Map*>());
            if (at != seen.end() && *at == leaf.get()) return;
            seen.insert(at, leaf.get());
            leaves_.push_back(std::move(leaf));
        };
        for (const auto& m : maps) {
            if (!m.HasStorage()) continue;
            const auto* lazy = m.Kept();
            if (const auto* below = lazy && !lazy->Made() ? lazy->Leaves() : nullptr) {
                for (const auto& leaf : *below) add(leaf);
                continue;
            }
            add(m.Share());
        }
    }

    const std::vector<std::shared_ptr<const Map>>* Leaves() const override { return &leaves_; }
    // Both look only at the maps whose keys may be about the one asked
    // for (ranges): a task instance's map holds the files of its own
    // task, group by group, and the keys of a group come one after
    // another.
    std::optional<bool> Has(const K& k) const override {
        const auto& r = ranges();
        // Those whose first key isn't after k, from the last of them down
        // while one of them or of those before it ends at k or later.
        auto at = std::upper_bound(r.begin(), r.end(), k, [](const K& key, const Range& x) { return key < *x.first; });
        while (at != r.begin()) {
            --at;
            if (*at->lastBefore < k) break;
            if (!(*at->last < k) && at->leaf->contains(k)) return true;
        }
        return false;
    }
    // The first of the maps with the key gives its value.
    std::optional<const V*> Value(const K& k) const override {
        const auto& r = ranges();
        const V* found = nullptr;
        std::size_t order = leaves_.size();
        auto at = std::upper_bound(r.begin(), r.end(), k, [](const K& key, const Range& x) { return key < *x.first; });
        while (at != r.begin()) {
            --at;
            if (*at->lastBefore < k) break;
            if (at->order >= order || *at->last < k) continue;
            if (auto it = at->leaf->find(k); it != at->leaf->end()) {
                found = &it->second;
                order = at->order;
            }
        }
        return found;
    }
    bool MayHaveGroup(const K& group) const override {
        if constexpr (std::is_same_v<K, std::string>) {
            const std::string first = group + "\n";
            const auto& r = ranges();
            // One that starts with a key of the group, or one that starts
            // before the group and has a key of it further on.
            auto at = std::lower_bound(r.begin(), r.end(), first, [](const Range& x, const K& key) { return *x.first < key; });
            if (at != r.end() && at->first->starts_with(first)) return true;
            while (at != r.begin()) {
                --at;
                if (*at->lastBefore < first) break;
                auto it = at->leaf->lower_bound(first);
                if (it != at->leaf->end() && it->first.starts_with(first)) return true;
            }
            return false;
        } else {
            (void)group;
            return true;
        }
    }

protected:
    void Fill(Map& into) const override {
        UnionCursor<K, V> entries(leaves_);
        while (const auto* e = entries.Next()) into.emplace_hint(into.end(), *e);
    }

private:
    std::vector<std::shared_ptr<const Map>> leaves_;
    // The runs of keys of its maps, by their first keys, each with the
    // greatest last key of it and the runs before it: a key is in none of
    // the runs from where that one is less than it, on down. A run is a
    // map's keys of one group, those with the same text before their
    // first newline (a map of other keys is one run): a map of a task's
    // files has the workspace's among them, far from the ones its jobs
    // make, and as one run it would be about nearly every key. Made when
    // first asked for.
    struct Range {
        const Map* leaf = nullptr;
        std::size_t order = 0;  // the map's place among the maps
        const K* first = nullptr;
        const K* last = nullptr;
        const K* lastBefore = nullptr;
    };
    const std::vector<Range>& ranges() const {
        if (rangesMade_.load(std::memory_order_acquire)) return ranges_;
        std::lock_guard lock(rangesMu_);
        if (rangesMade_.load(std::memory_order_relaxed)) return ranges_;
        ranges_.reserve(leaves_.size() * 2);
        for (std::size_t order = 0; order < leaves_.size(); ++order) {
            const auto& leaf = leaves_[order];  // none is empty
            if constexpr (std::is_same_v<K, std::string>) {
                for (auto it = leaf->begin(); it != leaf->end();) {
                    // Its group's keys end before the one that has the
                    // character after a newline where they have the newline.
                    const auto nl = it->first.find('\n');
                    auto next = leaf->end();
                    if (nl != std::string::npos) {
                        std::string after = it->first.substr(0, nl);
                        after.push_back(static_cast<char>('\n' + 1));
                        next = leaf->lower_bound(after);
                        if (next == it) next = std::next(it);  // never: its own key is before that one
                    }
                    ranges_.push_back(Range{leaf.get(), order, &it->first, &std::prev(next)->first, nullptr});
                    it = next;
                }
            } else {
                ranges_.push_back(Range{leaf.get(), order, &leaf->begin()->first, &std::prev(leaf->end())->first, nullptr});
            }
        }
        std::sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return *a.first < *b.first; });
        const K* last = nullptr;
        for (auto& r : ranges_) {
            if (!last || *last < *r.last) last = r.last;
            r.lastBefore = last;
        }
        rangesMade_.store(true, std::memory_order_release);
        return ranges_;
    }
    mutable std::atomic<bool> rangesMade_{false};
    mutable gopp::sync::Mutex rangesMu_;
    mutable std::vector<Range> ranges_;
};

// The maps one over another, as one map: none is no map, one is itself,
// and more are a UnionMap, which isn't made until it is read as a map.
template <class K, class V>
SharedMap<K, V> UnionOf(const std::vector<SharedMap<K, V>>& maps) {
    const SharedMap<K, V>* only = nullptr;
    std::size_t held = 0;
    for (const auto& m : maps) {
        if (!m.HasStorage()) continue;
        only = &m;
        ++held;
    }
    if (held == 0) return {};
    if (held == 1) return *only;  // as it is: a lazy one isn't made
    auto all = std::make_shared<UnionMap<K, V>>(maps);
    if (all->Leaves()->empty()) return {};
    if (all->Leaves()->size() == 1) return SharedMap<K, V>::Sharing(all->Leaves()->front());
    return SharedMap<K, V>::Lazy(std::move(all));
}

}  // namespace jolt::engine

// A std::map that copies share until one of them changes (copy on write).
#pragma once

#include <gopp/sync.hpp>

#include <array>
#include <atomic>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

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

protected:
    // Puts its entries into the map. Called once.
    virtual void Fill(std::map<K, V>& into) const = 0;

private:
    mutable std::atomic<bool> made_{false};
    mutable gopp::sync::Mutex mu_;
};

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
    const V& at(const K& k) const { return get().at(k); }
    size_type size() const { return get().size(); }
    bool empty() const { return get().empty(); }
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

}  // namespace jolt::engine

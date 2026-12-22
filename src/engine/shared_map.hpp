// A std::map that copies share until one of them changes (copy on write).
#pragma once

#include <initializer_list>
#include <map>
#include <memory>
#include <utility>

namespace jolt::engine {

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
    bool contains(const K& k) const { return get().contains(k); }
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
    void clear() { m_.reset(); }

    // Whether the two share one map (for tests).
    bool SharesWith(const SharedMap& o) const { return m_ && m_ == o.m_; }

    // The storage, to share read-only, and a map that shares a storage:
    // what a kept record writes once for the maps that share it (ADR-0025).
    std::shared_ptr<const map_type> Share() const { return m_; }
    static SharedMap Sharing(std::shared_ptr<const map_type> shared) {
        SharedMap m;
        m.m_ = std::const_pointer_cast<map_type>(std::move(shared));
        return m;
    }

    friend bool operator==(const SharedMap& a, const SharedMap& b) { return a.m_ == b.m_ || a.get() == b.get(); }

private:
    const map_type& get() const {
        static const map_type none;
        return m_ ? *m_ : none;
    }
    // The map, its own: copied first if shared. Only this SharedMap holds
    // it when use_count() is 1, so no other can be copying it meanwhile.
    map_type& own() {
        if (!m_) m_ = std::make_shared<map_type>();
        else if (m_.use_count() > 1) m_ = std::make_shared<map_type>(*m_);
        return *m_;
    }

    std::shared_ptr<map_type> m_;
};

}  // namespace jolt::engine

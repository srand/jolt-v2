// Values and types of the recipe language (DSL-002).
#pragma once

#include <gopp/sync.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace jolt::dsl {

// string, bool, int, size, duration, path, list<T> and map<string, T>.
// tool is the type of a rule's params whose value is a program for its
// jobs' commands (DSL-008), and of nothing else. A type that isn't a list
// or a map may be optional, T? (DSL-033): its values are those of T and
// none, the one value that stands for no value. task is the element type
// of list<task>, the type of a class's params that hold task references
// (DSL-038), and of nothing else. layout is the type of a rule's params
// whose value places files (DSL-039): a list<path> whose elements may each
// carry a place. enum { a, b, ... } is a type whose values are the names it
// lists (DSL-041).
struct ValueType {
    enum class Kind { string, boolean, integer, size, duration, path, list, map, tool, task, layout, enum_ };
    Kind kind = Kind::string;
    std::shared_ptr<const ValueType> elem;  // for list and map
    bool optional = false;                  // T? (DSL-033)
    std::shared_ptr<const std::vector<std::string>> names{};  // for enum_: its names, in the order written (DSL-041)

    static ValueType Of(Kind k) { return ValueType{k, nullptr}; }
    static ValueType ListOf(ValueType e) { return ValueType{Kind::list, std::make_shared<ValueType>(std::move(e))}; }
    static ValueType MapOf(ValueType e) { return ValueType{Kind::map, std::make_shared<ValueType>(std::move(e))}; }
    // T? of a type T (DSL-033).
    static ValueType Optional(ValueType t) {
        t.optional = true;
        return t;
    }
    // enum { names... } (DSL-041).
    static ValueType EnumOf(std::vector<std::string> names) {
        ValueType t{Kind::enum_, nullptr};
        t.names = std::make_shared<const std::vector<std::string>>(std::move(names));
        return t;
    }
    // Whether name is one of an enum type's names.
    bool HasName(std::string_view name) const;
    // Whether the two are one type where two declarations of a param must
    // agree: enum types with the same names, in any order (DSL-041 rule 6).
    bool Same(const ValueType& o) const;
    // A text that two types have in common exactly when they are Same.
    std::string Key() const;

    // As written in recipes: list<path>, map<string, int>, path?.
    std::string String() const;
};

// A piece of a string. A string can hold placeholders for machine-specific
// values, such as ${out} or a tool's executable, which stay symbolic until
// the machine that runs the job substitutes them (DSL-008), and paths, which
// are staged inputs.
struct Segment {
    enum class Kind { text, placeholder, path };
    Segment() = default;
    Segment(Kind k, std::string t, std::string p = {}) : kind(k), text(std::move(t)), producer(std::move(p)) {}
    Kind kind = Kind::text;
    std::string text;  // the text, the placeholder's name, or the workspace path
    std::string producer;  // for the path of a generated file: the job that generates it

    bool operator==(const Segment&) const = default;
};

// The storage of a list's items or a map's entries: a vector that copies of
// a value share until one of them is changed (copy on write). Values are
// immutable in the recipe language (DSL-002, DSL-003): every operation makes
// a new value, so a copy is never changed through another; sharing makes
// copying a value O(1) instead of a copy of every item, as when a task's
// rules read deps (DSL-009) or a field is read from a map.
//
// It reads like a const std::vector<T>. Changing it (push_back, insert,
// erase, ..., or Mut() for anything else) first gives it a vector of its
// own when another holds the same one, so the others don't see the change.
// A reference from Mut() is valid until the next copy of this storage:
// don't keep one across a copy.
// Storage that is made when it is first read: a list that is kept as what
// it adds to another (ENGINE-020) stays that until something walks it. It
// is the vector that a CowVector shares, empty until Make fills it, and its
// size is known before. Whoever reads the list by its pieces, as the hash
// of a list of candidate headers does (IDENT-004), never makes it.
template <class T>
class LazyVector : public std::vector<T> {
public:
    // What the list is made of, in order: a run of another lazy list's
    // items, or items of its own.
    struct Piece {
        const LazyVector* base = nullptr;  // null for items of its own
        std::size_t start = 0, count = 0;  // of base's items
        std::span<const T> own;
    };

    explicit LazyVector(std::size_t count) : count_(count) {}
    // Storage that is made from the start.
    explicit LazyVector(std::vector<T> made) : std::vector<T>(std::move(made)), count_(this->size()), made_(true) {}
    LazyVector(const LazyVector&) = delete;
    LazyVector& operator=(const LazyVector&) = delete;
    virtual ~LazyVector() = default;

    // The number of items it has once made.
    std::size_t Count() const { return count_; }
    bool Made() const { return made_.load(std::memory_order_acquire); }
    // Fills the vector, once; from any thread.
    void Make() const {
        if (Made()) return;
        std::lock_guard lock(mu_);
        if (made_.load(std::memory_order_relaxed)) return;
        // The vector isn't a const object, and nothing reads it before
        // made_ says so.
        Fill(const_cast<std::vector<T>&>(static_cast<const std::vector<T>&>(*this)));
        made_.store(true, std::memory_order_release);
    }
    virtual std::span<const Piece> Pieces() const = 0;
    // Whether its pieces are all runs of items that other lists hold,
    // known without making it: who reads it by Pieces() then reads every
    // item of it where those lists have it, and the list stays what it is.
    // False for a list with pieces of other lazy lists, or whose pieces
    // are its own vector's. The runs are valid as long as the list is,
    // made or not.
    virtual bool InRuns() const { return false; }
    // The hash that its content is kept under, if it is kept (ENGINE-020):
    // who needs that hash needn't make the list for it.
    virtual const std::array<unsigned char, 32>* Digest() const { return nullptr; }

    // The items that aren't plain (Plain(item) is false), each with its
    // place in the list, in order: found from the pieces, once, so that
    // who looks only for them, as a job's declaration looks for the
    // generated files among its inputs, reads a list of thousands of
    // workspace headers without making it or walking it.
    struct Other {
        std::size_t at = 0;
        const T* item = nullptr;
    };
    std::span<const Other> Others() const {
        if (!othersMade_.load(std::memory_order_acquire)) {
            // Those of the lists below it first, the deepest first.
            std::vector<const LazyVector*> todo{this};
            while (!todo.empty()) {
                const LazyVector* n = todo.back();
                if (!n->othersMade_.load(std::memory_order_acquire)) {
                    const LazyVector* below = nullptr;
                    for (const Piece& p : n->Pieces()) {
                        if (p.base && !p.base->othersMade_.load(std::memory_order_acquire)) {
                            below = p.base;
                            break;
                        }
                    }
                    if (below) {
                        todo.push_back(below);
                        continue;
                    }
                    n->makeOthers();
                }
                todo.pop_back();
            }
        }
        return others_;
    }

protected:
    // Puts the Count() items into the vector. Called once.
    virtual void Fill(std::vector<T>& into) const = 0;

private:
    // With the others of its pieces' bases made.
    void makeOthers() const {
        std::lock_guard lock(othersMu_);
        if (othersMade_.load(std::memory_order_relaxed)) return;
        std::size_t at = 0;
        for (const Piece& p : Pieces()) {
            if (!p.base) {
                for (const T& item : p.own) {
                    if (!Plain(item)) others_.push_back(Other{at, &item});
                    ++at;
                }
                continue;
            }
            const std::vector<Other>& of = p.base->others_;
            auto it = std::lower_bound(of.begin(), of.end(), p.start, [](const Other& o, std::size_t start) { return o.at < start; });
            for (; it != of.end() && it->at - p.start < p.count; ++it) others_.push_back(Other{at + (it->at - p.start), it->item});
            at += p.count;
        }
        othersMade_.store(true, std::memory_order_release);
    }

    std::size_t count_;
    mutable std::atomic<bool> made_{false};
    mutable gopp::sync::Mutex mu_;
    mutable std::atomic<bool> othersMade_{false};
    mutable gopp::sync::Mutex othersMu_;
    mutable std::vector<Other> others_;
};

// Which CowVectors may share lazy storage: lists of values. The others
// are as small as a shared_ptr.
struct Value;
template <class T>
inline constexpr bool CowMayBeLazy = false;
template <>
inline constexpr bool CowMayBeLazy<Value> = true;

namespace detail {
template <bool>
struct CowLazyFlag {
    static constexpr bool lazy_ = false;
    void setLazy(bool) {}
};
template <>
struct CowLazyFlag<true> {
    bool lazy_ = false;
    void setLazy(bool on) { lazy_ = on; }
};
}  // namespace detail

template <class T>
class CowVector : private detail::CowLazyFlag<CowMayBeLazy<T>> {
public:
    using vector_type = std::vector<T>;
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = const T&;
    using const_reference = const T&;
    using const_iterator = typename vector_type::const_iterator;
    using iterator = const_iterator;
    using const_reverse_iterator = typename vector_type::const_reverse_iterator;
    using reverse_iterator = const_reverse_iterator;

    CowVector() = default;
    CowVector(vector_type v) {
        if (!v.empty()) p_ = std::make_shared<vector_type>(std::move(v));
    }
    CowVector(std::initializer_list<T> l) : CowVector(vector_type(l)) {}
    // Shares storage that others hold, read-only, until it is changed. The
    // vector must not be a const object: this one changes it in place once
    // it is the only one that holds it.
    explicit CowVector(std::shared_ptr<const vector_type> shared) {
        if (shared && !shared->empty()) p_ = std::move(shared);
    }
    template <std::input_iterator It>
    CowVector(It first, It last) : CowVector(vector_type(first, last)) {}
    // Shares storage that is made when first read. An empty one is none.
    static CowVector Lazy(std::shared_ptr<const LazyVector<T>> lazy)
        requires CowMayBeLazy<T>
    {
        CowVector v;
        if (lazy && lazy->Count() != 0) {
            v.p_ = std::move(lazy);
            v.setLazy(true);
        }
        return v;
    }
    CowVector(const CowVector&) = default;
    CowVector& operator=(const CowVector&) = default;
    CowVector(CowVector&& o) noexcept : detail::CowLazyFlag<CowMayBeLazy<T>>(o), p_(std::move(o.p_)) { o.setLazy(false); }
    CowVector& operator=(CowVector&& o) noexcept {
        p_ = std::move(o.p_);
        this->setLazy(o.lazy_);
        o.setLazy(false);
        return *this;
    }
    CowVector& operator=(vector_type v) {
        this->setLazy(false);
        if (v.empty()) p_.reset();
        else p_ = std::make_shared<vector_type>(std::move(v));
        return *this;
    }
    // Builds the vector in its shared storage: no temporary vector, whose
    // inlined destruction GCC 16 for MinGW warns about (free-nonheap-object).
    CowVector& operator=(std::initializer_list<T> l) {
        this->setLazy(false);
        if (l.size() == 0) p_.reset();
        else p_ = std::make_shared<vector_type>(l);
        return *this;
    }

    // The items, read-only. Lazy storage is made first.
    const vector_type& Get() const {
        if (this->lazy_) [[unlikely]] lazy()->Make();
        return p_ ? *p_ : Empty();
    }
    operator const vector_type&() const { return Get(); }

    // Lazy storage isn't made for its size.
    size_type size() const {
        if (this->lazy_) [[unlikely]] return lazy()->Count();
        return p_ ? p_->size() : 0;
    }
    bool empty() const { return size() == 0; }
    const T& operator[](size_type k) const { return Get()[k]; }
    const T& at(size_type k) const { return Get().at(k); }
    const T& front() const { return Get().front(); }
    const T& back() const { return Get().back(); }
    const_iterator begin() const { return Get().begin(); }
    const_iterator end() const { return Get().end(); }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }
    const_reverse_iterator rbegin() const { return Get().rbegin(); }
    const_reverse_iterator rend() const { return Get().rend(); }

    // The vector, to change: its own copy first if it shares one.
    vector_type& Mut() {
        if (this->lazy_) {
            // A vector of its own, as lazy storage stays what it is.
            lazy()->Make();
            p_ = std::make_shared<vector_type>(*p_);
            this->setLazy(false);
            return const_cast<vector_type&>(*p_);
        }
        if (!p_) p_ = std::make_shared<vector_type>();
        else if (p_.use_count() > 1) p_ = std::make_shared<vector_type>(*p_);
        // Held by this one only: what another thread read of it before it
        // dropped its copy happens before the change. Every storage is
        // made as a vector that isn't const (make_shared<vector_type> here,
        // or by whoever shared it), so it may be changed.
        else std::atomic_thread_fence(std::memory_order_acquire);
        return const_cast<vector_type&>(*p_);
    }
    void push_back(T v) { Mut().push_back(std::move(v)); }
    template <class... A>
    T& emplace_back(A&&... a) {
        return Mut().emplace_back(std::forward<A>(a)...);
    }
    template <class... A>
    const_iterator insert(const_iterator pos, A&&... a) {
        auto at = pos - begin();
        auto& v = Mut();
        return v.insert(v.cbegin() + at, std::forward<A>(a)...);
    }
    const_iterator erase(const_iterator pos) { return erase(pos, pos + 1); }
    const_iterator erase(const_iterator first, const_iterator last) {
        auto a = first - begin(), b = last - begin();
        auto& v = Mut();
        return v.erase(v.cbegin() + a, v.cbegin() + b);
    }
    void pop_back() { Mut().pop_back(); }
    void reserve(size_type n) { Mut().reserve(n); }
    void clear() {
        p_.reset();
        this->setLazy(false);
    }
    // Appends o's items; to an empty one, by sharing o's storage.
    void Append(const CowVector& o) {
        if (o.empty()) return;
        if (empty()) {
            *this = o;
            return;
        }
        auto& v = Mut();
        v.insert(v.end(), o.begin(), o.end());
    }

    // The storage, to share read-only, as a ValueList's tail does. Lazy
    // storage is made first: who gets it reads it as a vector.
    std::shared_ptr<const vector_type> Share() const {
        if (this->lazy_) [[unlikely]] lazy()->Make();
        return p_;
    }
    // The storage as it is, lazy storage not made: for who holds it, or
    // knows it by its address, and reads it by Pieces() if it isn't made.
    std::shared_ptr<const vector_type> Hold() const { return p_; }
    // The lazy storage it shares, made or not; null if its storage isn't
    // lazy. What identifies the storage without making it is Id().
    const LazyVector<T>* Pieces() const { return this->lazy_ ? lazy() : nullptr; }
    // The storage's address, which no other storage has while this one
    // holds it; null for none. The same as Share().get().
    const void* Id() const { return p_.get(); }

    // Whether the two share their storage, for tests.
    bool SharesWith(const CowVector& o) const { return p_ && p_ == o.p_; }
    // Whether another holds its storage too: what Mut would copy first.
    bool IsShared() const { return p_ && (this->lazy_ || p_.use_count() > 1); }

    friend bool operator==(const CowVector& a, const CowVector& b) { return a.p_ == b.p_ || a.Get() == b.Get(); }

private:
    static const vector_type& Empty() {
        static const vector_type empty;
        return empty;
    }
    // The storage as what it is when lazy_ says so.
    const LazyVector<T>* lazy() const { return static_cast<const LazyVector<T>*>(p_.get()); }
    std::shared_ptr<const vector_type> p_;  // null when empty
};

// Where a file or directory that a job produces is placed in a named
// artifact, by DSL-037's placement operators in an export block: strip,
// what outputs(..., strip = N) gives before "/" places it; under, "<dir>" /
// <source>, each file at <dir>/<its path without its first strip parts>;
// as, <source> as "<dest>". strip is -1 for "all".
struct Placement {
    enum class Kind { strip, under, as };
    Kind kind = Kind::under;
    std::string dest;  // under: the directory ("." for the root); as: the destination
    int strip = 0;
    // The path is outputs(<pattern>) with * or **: the files of its job
    // that match it, which the artifact.layout job finds (DSL-037 rule 3).
    bool pattern = false;
    bool operator==(const Placement&) const = default;
};

// What a value carries about names (DSL-041).
//
// A value of an enum type is a string whose text is its name, with names,
// the names of its type: it counts in fingerprints and is carried to
// workers as that string, and evaluation tells it from a string by names.
//
// bare is set on the value of a single identifier written where the type
// expected isn't known yet, as in a task-scope assignment or a binding of
// a requires entry, whose param's type is known only when the value is
// converted to it: the identifier, which an enum type that lists it takes
// as its value, even when a param or local has that name (rule 3). The
// value itself is what the name reads, which any other type takes; if
// nothing has that name, unknown is the error of reading it, raised at
// file, line and col when the value is converted to a type that doesn't
// list the name.
struct NameTag {
    std::shared_ptr<const std::vector<std::string>> names;
    std::string bare;
    std::string unknown;
    std::string file;
    int line = 0;
    int col = 0;
    bool operator==(const NameTag& o) const {
        return bare == o.bare && unknown == o.unknown && file == o.file && line == o.line && col == o.col &&
               (names == o.names || (names && o.names && *names == *o.names));
    }
};

struct Value {
    // tool: a program for a rule's tool param (DSL-008), host.<name> or
    // task <task>[@<config>]: text is the host program's or the task's
    // name, b is true for a host program, and producer holds the task's
    // configuration, "exec" for @exec, or "" for none.
    // none: the literal none, the value of an optional type that stands for
    // no value (DSL-033).
    // task: an element of a list<task> (DSL-038), a requires entry: text is
    // the task's name as written, producer the configuration after @
    // ("exec" for @exec, "" for none), b whether it is private, entries the
    // values its binding block binds, in the order written, and segments one
    // path segment whose text is the file the entry is written in and whose
    // producer is "<line>:<col>" (TaskSite reads them).
    enum class Kind { string, boolean, integer, size, duration, path, list, map, placeholder, tool, none, task };
    Kind kind = Kind::string;
    CowVector<Segment> segments;    // string: plain text is one text segment (or none, for "")
    std::string text;               // path: the workspace path; placeholder: its name
    // For a path to a file that a job generates: the job (as named by the
    // evaluation that declared it), and text is relative to its ${out}.
    // For a list of type list<task>, "list<task>", which it keeps also when
    // empty (DSL-038). For a layout value (DSL-039), "layout": the value of
    // the placement operators outside an export block and of a layout param.
    std::string producer;
    bool b = false;
    std::int64_t i = 0;             // integer; size in bytes; duration in seconds
    CowVector<Value> items;         // list
    CowVector<std::pair<std::string, Value>> entries;  // map; a literal's and a comprehension's ordered by key (DSL-003)
    // A path's place in a named artifact (DSL-037), if a placement operator
    // gave it one.
    std::shared_ptr<const Placement> place;
    // An enum value's type, or the identifier the value was written as
    // (DSL-041); see NameTag. Not part of operator==: an enum value equals
    // one of another enum type with the same name.
    std::shared_ptr<const NameTag> tag;

    static Value String(std::string s);
    // The value name of an enum type with these names (DSL-041).
    static Value Enum(std::string name, std::shared_ptr<const std::vector<std::string>> names);
    static Value Bool(bool b);
    static Value Int(std::int64_t i);
    static Value Size(std::int64_t bytes);
    static Value Duration(std::int64_t seconds);
    static Value Path(std::string workspace_path);
    static Value Generated(std::string producer, std::string relative);
    static Value List(std::vector<Value> items);
    static Value Map(std::vector<std::pair<std::string, Value>> entries);
    static Value Placeholder(std::string name);
    static Value HostTool(std::string host);
    static Value TaskTool(std::string task, std::string config);
    static Value None();  // DSL-033
    // A task reference (DSL-038), written in file at line and col.
    static Value Task(std::string task, std::string config, bool private_, std::vector<std::pair<std::string, Value>> bindings,
                      const std::string& file, int line, int col);

    bool IsNone() const { return kind == Kind::none; }
    // A value of an enum type (DSL-041).
    bool IsEnum() const { return tag && tag->names; }
    // Written as a single identifier where its type wasn't known (NameTag).
    bool IsBare() const { return tag && !tag->bare.empty(); }

    // A string without placeholders or paths.
    bool IsPlainString() const;
    // The text of a plain string.
    std::string Plain() const;

    // The value's type, for error messages: list<path>; an empty list is "list".
    std::string TypeName() const;

    // A compact rendering, for tests and messages: "a", 12, ["x", "y"], path:lib/a.cpp.
    std::string String() const;

    bool operator==(const Value& o) const;
};

// Whether a value is a path of the workspace and nothing more: no job
// generates it, and it holds no other value. Most of a compile's candidate
// headers are (LazyVector::Others).
inline bool Plain(const Value& v) {
    return v.kind == Value::Kind::path && v.producer.empty() && v.segments.empty() && v.items.empty() && v.entries.empty();
}

// A hash of a value that agrees with operator==: equal values hash alike.
// For sets of values, as when duplicates are removed from long lists of
// headers (DSL-009, IDENT-002).
struct ValueHash {
    std::size_t operator()(const Value& v) const;
};

// Removes each value that the list holds again later, keeping its last
// occurrence and the order of the rest: [a, b, a, c] becomes [b, a, c], the
// order static libraries link in (DSL-009). Linear in the list's length.
void KeepLast(std::vector<Value>& values);
// The same for a value's items: a list without duplicates stays as it is,
// shared with the values it is shared with.
void KeepLast(CowVector<Value>& values);

// Appends more to values, a list without duplicates, so that the result is
// KeepLast of the two lists one after the other: values that more holds
// leave their place in values for theirs in more. Linear in the lengths;
// the list never holds a duplicate, however many lists are appended to it.
// Appended to an empty list, more is shared, not copied, when it has no
// duplicates.
void AppendKeepLast(CowVector<Value>& values, const CowVector<Value>& more);
// KeepLast of the lists one after the other: the same as appending each in
// turn with AppendKeepLast, but linear in their lengths together, however
// many there are. One list without duplicates is shared, not copied.
// A long result isn't made until something reads it as a vector: it holds
// the lists and is the runs of their values that it keeps
// (LazyVector::InRuns), and a list in runs that it is given isn't made
// either. The headers of a task's dependencies are such lists: each of
// them, and each list made of them further up, is then as big as the
// number of runs it has, a few for each task below it, and not as the
// number of headers, which every task instance would hold a copy of.
CowVector<Value> KeepLastOf(const std::vector<const CowVector<Value>*>& lists);
// The least number of values of a result that isn't made at once.
inline constexpr std::size_t KeepLastLater = 64;
// The lists one after another, every value of them: as KeepLastOf, a
// result of KeepLastLater values or more holds the lists and isn't made
// until it is read as a vector. One list is itself.
CowVector<Value> JoinLater(const std::vector<CowVector<Value>>& lists);
// Calls fn(std::span<const Value>) with the list's values, in order, in
// runs: those of a list in runs (LazyVector::InRuns), which isn't made
// for it, and any other list as one run.
template <class F>
void ForEachRun(const CowVector<Value>& list, F&& fn) {
    if (const auto* lazy = list.Pieces(); lazy && lazy->InRuns()) {
        for (const auto& p : lazy->Pieces()) fn(p.own);
        return;
    }
    if (!list.empty()) fn(std::span<const Value>(list.Get()));
}
// A list's values, in order, read by its runs (ForEachRun): a list in
// runs isn't made for it, as it is for the list's own iterators and
// operator[]. For who reads a list that may be in runs, as a job's
// arguments are. The list must outlive it, unchanged.
class ValuesView {
public:
    ValuesView() = default;
    explicit ValuesView(const CowVector<Value>& list) {
        ForEachRun(list, [&](std::span<const Value> run) {
            if (run.empty()) return;
            runs_.push_back(run);
            size_ += run.size();
        });
    }
    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Value;
        using difference_type = std::ptrdiff_t;
        using pointer = const Value*;
        using reference = const Value&;
        const_iterator() = default;
        reference operator*() const { return (*runs_)[run_][at_]; }
        pointer operator->() const { return &**this; }
        const_iterator& operator++() {
            if (++at_ == (*runs_)[run_].size()) {
                ++run_;
                at_ = 0;
            }
            return *this;
        }
        const_iterator operator++(int) {
            const_iterator was = *this;
            ++*this;
            return was;
        }
        friend bool operator==(const const_iterator& a, const const_iterator& b) { return a.run_ == b.run_ && a.at_ == b.at_; }

    private:
        friend class ValuesView;
        const_iterator(const std::vector<std::span<const Value>>* runs, std::size_t run) : runs_(runs), run_(run) {}
        const std::vector<std::span<const Value>>* runs_ = nullptr;
        std::size_t run_ = 0, at_ = 0;
    };
    using iterator = const_iterator;
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const_iterator begin() const { return const_iterator(&runs_, 0); }
    const_iterator end() const { return const_iterator(&runs_, runs_.size()); }
    // The k'th value: k is less than size().
    const Value& operator[](std::size_t k) const {
        for (const auto& run : runs_) {
            if (k < run.size()) return run[k];
            k -= run.size();
        }
        return runs_.back().back();
    }

private:
    std::vector<std::span<const Value>> runs_;
    std::size_t size_ = 0;
};
// Whether a's values are those of b, in order, each identical (Identical):
// lists in runs aren't made for it, and values that the two have in the
// same place in memory aren't compared.
bool IdenticalLists(const std::vector<const CowVector<Value>*>& a, const CowVector<Value>& b);

// Whether the two have the same place in an artifact, or neither has one
// (DSL-037).
bool SamePlace(const Value& a, const Value& b);

// Whether a and b are the same in every field, also those their kind
// doesn't compare: one can stand for the other wherever it is read.
bool Identical(const Value& a, const Value& b);

// Makes values that are made again and again the same value, sharing their
// storage: the arguments and fields of a task's compiles, which differ in
// their source only, as -I<dir> for each include directory and the list of
// include directories. A value is replaced only by one Identical to it.
class ValueInterner {
public:
    void Intern(Value& v);

private:
    struct Same {
        bool operator()(const Value& a, const Value& b) const { return Identical(a, b); }
    };
    std::unordered_set<Value, ValueHash, Same> values_;
};

// The lists that joining two lists gave (the operator +), by the storage of
// the two: joining the same two again gives the list made the first time,
// sharing its storage, rather than a copy of both. A rule's for each joins
// the same lists once for each element, as a task's defines and include
// paths with its dependencies' for each of its sources, which would
// otherwise copy every element of them once for each source.
//
// It holds the two lists it joined, so that their storage stays theirs. Used
// by one evaluation at a time.
class JoinedLists {
public:
    // a followed by b.
    CowVector<Value> Of(const CowVector<Value>& a, const CowVector<Value>& b);

private:
    struct Made {
        CowVector<Value> a, b, joined;
    };
    std::map<std::pair<const void*, const void*>, Made> made_;
};

// A list of values whose tail can be shared, read-only, with other lists.
// The inputs of a task's compiles are each its source followed by the
// task's candidate headers (IDENT-002), the same for every compile: they
// share one list of those headers rather than a copy each, which would make
// memory grow with compiles times candidates.
//
// It reads like a std::vector<Value>, in the same order. Changing it makes
// the whole list its own first (copy on write); iterating it never changes
// it, so mutable access is explicit: Own().
class ValueList {
public:
    using value_type = Value;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = const Value&;
    using const_reference = const Value&;
    using pointer = const Value*;
    using const_pointer = const Value*;

    class const_iterator {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using iterator_concept = std::random_access_iterator_tag;
        using value_type = Value;
        using difference_type = std::ptrdiff_t;
        using pointer = const Value*;
        using reference = const Value&;

        const_iterator() = default;
        reference operator*() const { return (*list_)[k_]; }
        pointer operator->() const { return &(*list_)[k_]; }
        reference operator[](difference_type n) const { return (*list_)[k_ + n]; }
        const_iterator& operator++() {
            ++k_;
            return *this;
        }
        const_iterator operator++(int) {
            const_iterator t = *this;
            ++k_;
            return t;
        }
        const_iterator& operator--() {
            --k_;
            return *this;
        }
        const_iterator operator--(int) {
            const_iterator t = *this;
            --k_;
            return t;
        }
        const_iterator& operator+=(difference_type n) {
            k_ += n;
            return *this;
        }
        const_iterator& operator-=(difference_type n) {
            k_ -= n;
            return *this;
        }
        friend const_iterator operator+(const_iterator it, difference_type n) { return it += n; }
        friend const_iterator operator+(difference_type n, const_iterator it) { return it += n; }
        friend const_iterator operator-(const_iterator it, difference_type n) { return it -= n; }
        friend difference_type operator-(const const_iterator& a, const const_iterator& b) {
            return static_cast<difference_type>(a.k_) - static_cast<difference_type>(b.k_);
        }
        friend bool operator==(const const_iterator& a, const const_iterator& b) { return a.k_ == b.k_; }
        friend auto operator<=>(const const_iterator& a, const const_iterator& b) { return a.k_ <=> b.k_; }

    private:
        friend class ValueList;
        const_iterator(const ValueList* l, std::size_t k) : list_(l), k_(k) {}
        const ValueList* list_ = nullptr;
        std::size_t k_ = 0;
    };
    using iterator = const_iterator;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    using reverse_iterator = const_reverse_iterator;

    ValueList() = default;
    ValueList(std::vector<Value> own) : own_(std::move(own)) {}
    ValueList(std::initializer_list<Value> values) : own_(values) {}
    template <std::input_iterator It>
    ValueList(It first, It last) : own_(first, last) {}
    // head, then the values of a shared list.
    ValueList(std::vector<Value> head, std::shared_ptr<const std::vector<Value>> shared);
    // The same, of a list whose storage may be lazy: it is made when a
    // value of the tail is first read, not for the list's size.
    ValueList(std::vector<Value> head, CowVector<Value> tail);

    size_type size() const { return own_.size() + tail_.size(); }
    bool empty() const { return size() == 0; }
    const Value& operator[](size_type k) const { return k < own_.size() ? own_[k] : tail_.Get()[k - own_.size()]; }
    const Value& at(size_type k) const;
    const Value& front() const { return (*this)[0]; }
    const Value& back() const { return (*this)[size() - 1]; }
    const_iterator begin() const { return const_iterator(this, 0); }
    const_iterator end() const { return const_iterator(this, size()); }
    const_iterator cbegin() const { return begin(); }
    const_iterator cend() const { return end(); }
    const_reverse_iterator rbegin() const { return const_reverse_iterator(end()); }
    const_reverse_iterator rend() const { return const_reverse_iterator(begin()); }

    // The list as a vector of its own, which can be changed: a shared tail
    // is copied into it first.
    std::vector<Value>& Own();
    void push_back(Value v) { Own().push_back(std::move(v)); }
    template <class... A>
    Value& emplace_back(A&&... a) {
        return Own().emplace_back(std::forward<A>(a)...);
    }
    void clear() {
        own_.clear();
        tail_.clear();
    }

    // A copy as a vector.
    std::vector<Value> Vector() const;
    operator std::vector<Value>() const { return Vector(); }

    // Calls fn with every value that isn't a plain workspace path (Plain),
    // in order. A lazy tail isn't made for it (LazyVector::Others).
    template <class F>
    void ForEachOther(F&& fn) const {
        for (const auto& v : own_) {
            if (!Plain(v)) fn(v);
        }
        if (const auto* lazy = tail_.Pieces()) {
            for (const auto& o : lazy->Others()) fn(*o.item);
            return;
        }
        for (const auto& v : tail_) {
            if (!Plain(v)) fn(v);
        }
    }

    // Calls fn(std::span<const Value>) with every value, in order, in
    // runs: those before the tail, then the tail's as ForEachRun gives
    // them. A tail in runs isn't made for it, as it is for operator[] and
    // the iterators.
    template <class F>
    void EachRun(F&& fn) const {
        if (!own_.empty()) fn(std::span<const Value>(own_));
        if (!tail_.empty()) ForEachRun(tail_, fn);
    }

    // The shared tail, if the list has one. Lazy storage is made first:
    // Tail() is for who reads only its size or its pieces.
    std::shared_ptr<const std::vector<Value>> Shared() const { return tail_.Share(); }
    const CowVector<Value>& Tail() const { return tail_; }
    // The values before the shared tail: all of them if it has none.
    std::span<const Value> Head() const { return own_; }

    friend bool operator==(const ValueList& a, const ValueList& b);

private:
    std::vector<Value> own_;
    CowVector<Value> tail_;  // follows own_: storage that others share
};

}  // namespace jolt::dsl

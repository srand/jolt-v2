// Values and types of the recipe language (DSL-002).
#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace jolt::dsl {

// string, bool, int, size, duration, path, list<T> and map<string, T>.
// There is no null. tool is the type of a rule's params whose value is a
// program for its jobs' commands (DSL-008), and of nothing else.
struct ValueType {
    enum class Kind { string, boolean, integer, size, duration, path, list, map, tool };
    Kind kind = Kind::string;
    std::shared_ptr<const ValueType> elem;  // for list and map

    static ValueType Of(Kind k) { return ValueType{k, nullptr}; }
    static ValueType ListOf(ValueType e) { return ValueType{Kind::list, std::make_shared<ValueType>(std::move(e))}; }
    static ValueType MapOf(ValueType e) { return ValueType{Kind::map, std::make_shared<ValueType>(std::move(e))}; }

    // As written in recipes: list<path>, map<string, int>.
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

struct Value {
    // tool: a program for a rule's tool param (DSL-008), host.<name> or
    // task <task>[@<config>]: text is the host program's or the task's
    // name, b is true for a host program, and producer holds the task's
    // configuration, "exec" for @exec, or "" for none.
    enum class Kind { string, boolean, integer, size, duration, path, list, map, placeholder, tool };
    Kind kind = Kind::string;
    std::vector<Segment> segments;  // string: plain text is one text segment (or none, for "")
    std::string text;               // path: the workspace path; placeholder: its name
    // For a path to a file that a job generates: the job (as named by the
    // evaluation that declared it), and text is relative to its ${out}.
    std::string producer;
    bool b = false;
    std::int64_t i = 0;             // integer; size in bytes; duration in seconds
    std::vector<Value> items;       // list
    std::vector<std::pair<std::string, Value>> entries;  // map, in the order written

    static Value String(std::string s);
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

// Appends more to values, a list without duplicates, so that the result is
// KeepLast of the two lists one after the other: values that more holds
// leave their place in values for theirs in more. Linear in the lengths;
// the list never holds a duplicate, however many lists are appended to it.
void AppendKeepLast(std::vector<Value>& values, const std::vector<Value>& more);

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

    size_type size() const { return own_.size() + (shared_ ? shared_->size() : 0); }
    bool empty() const { return size() == 0; }
    const Value& operator[](size_type k) const { return k < own_.size() ? own_[k] : (*shared_)[k - own_.size()]; }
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
        shared_.reset();
    }

    // A copy as a vector.
    std::vector<Value> Vector() const;
    operator std::vector<Value>() const { return Vector(); }

    // The shared tail, if the list has one.
    const std::shared_ptr<const std::vector<Value>>& Shared() const { return shared_; }

    friend bool operator==(const ValueList& a, const ValueList& b);

private:
    std::vector<Value> own_;
    std::shared_ptr<const std::vector<Value>> shared_;  // follows own_; never empty
};

}  // namespace jolt::dsl

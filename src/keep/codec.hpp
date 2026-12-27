// The written form of what Jolt keeps between builds (ADR-0025,
// ENGINE-020): bytes that hold a value of any type built from numbers,
// strings, the standard containers, the DSL's values and structs of those.
//
// A struct is written member by member, found with static reflection, so a
// member added later is written without anyone remembering to: one that
// can't be written (a function, a plain pointer) fails the compile until it
// carries [[=keep::skip]]. A struct with members that aren't public, or
// with bases, needs a Codec of its own.
//
// Storage that values share (a std::shared_ptr, the storage of a CowVector
// or a SharedMap) is written once, and each later use refers to it, so what
// is read back shares what the original shared. A Writer of digests writes
// the hash of the storage's own digest bytes at each use instead: its bytes
// depend only on the values, not on which of them share storage, and are
// short however much the values share, which is what a hash of them or a
// comparison of two of them needs. Such bytes can't be read back.
//
// The bytes are for the build of Jolt that wrote them: there is no version
// in them, and no promise between builds (ENGINE-020 rule 6). Reading
// checks every length against the bytes that are left, and fails rather
// than read past them.
#pragma once

#include "dsl/value.hpp"
#include "engine/shared_map.hpp"
#include "ident/hash.hpp"
#include "keep/tag.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <meta>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace jolt::keep {

template <class T>
struct TypeTag {
    static inline const char tag = 0;
};

// The digests of storage hashed before, for a Writer of digests: storage
// that many values share is then hashed once. It holds the storage, so that
// no other gets its address meanwhile.
class Memo {
public:
    virtual ~Memo() = default;
    virtual std::optional<ident::Digest> Find(const void* storage, const char* type) = 0;
    virtual void Add(std::shared_ptr<const void> storage, const char* type, const ident::Digest& d) = 0;
};

// Big lists and maps kept apart from the records that hold them (ADR-0025:
// what many task instances share is kept once and referred to): a record
// then holds the storage's hash, and reading it gives the one storage that
// every record with that hash shares.
using ListStorage = std::vector<dsl::Value>;
using MapStorage = std::map<std::string, std::string>;
class Blobs {
public:
    virtual ~Blobs() = default;
    // The hash that storage is kept under, once it is kept; nothing for
    // storage that isn't kept apart, which the record then holds itself.
    virtual std::optional<ident::Digest> Keep(const std::shared_ptr<const ListStorage>& list) = 0;
    virtual std::optional<ident::Digest> Keep(const std::shared_ptr<const MapStorage>& map) = 0;
    // The same of a map whose storage may be lazy: one that is other maps
    // (engine::LazyMap::Leaves) is kept as it is read from them, where the
    // store can, and not made for it.
    virtual std::optional<ident::Digest> Keep(const engine::SharedMap<std::string, std::string>& map) { return Keep(map.Share()); }
    // The same of a list whose storage may be lazy: one in runs
    // (dsl::LazyVector::InRuns) is kept as it is read from its runs, where
    // the store can, and not made for it.
    virtual std::optional<ident::Digest> Keep(const dsl::CowVector<dsl::Value>& list) { return Keep(list.Share()); }
    // The storage kept under a hash; null if it can't be read.
    virtual std::shared_ptr<const ListStorage> List(const ident::Digest& d) = 0;
    virtual std::shared_ptr<const MapStorage> Map(const ident::Digest& d) = 0;
    // The list kept under a hash, not made into a vector until it is read
    // as one (dsl::LazyVector) where the store can; empty if it can't be
    // read: a list kept apart is never empty.
    virtual dsl::CowVector<dsl::Value> Lazy(const ident::Digest& d) { return dsl::CowVector<dsl::Value>(List(d)); }
    // The same of a map (engine::LazyMap); one without storage if it
    // can't be read.
    virtual engine::SharedMap<std::string, std::string> LazyMap(const ident::Digest& d) {
        return engine::SharedMap<std::string, std::string>::Sharing(Map(d));
    }
    // What a list is of storage kept apart, when it differs from it in a
    // value or two, as the command of a task instance's job differs from
    // that of the job before it: the record holds those bytes then, and
    // the list isn't kept apart itself. Nothing for any other list.
    virtual std::optional<std::string> Near(const std::shared_ptr<const ListStorage>&, const dsl::LazyVector<dsl::Value>* = nullptr) { return std::nullopt; }
    // The list that such bytes give, not made into a vector until it is
    // read as one; empty if it can't be read.
    virtual dsl::CowVector<dsl::Value> LazyNear(std::string_view) { return {}; }
};

struct Writer {
    std::string out;
    bool digests = false;
    Memo* memo = nullptr;  // with digests, if any
    Blobs* blobs = nullptr;  // without digests: where big storage is kept apart, if anywhere
    bool beside = false;     // the storage written next is of a member with [[=keep::beside]]

    void Byte(std::uint8_t b) { out.push_back(static_cast<char>(b)); }
    void Uint(std::uint64_t v) {
        while (v >= 0x80) {
            out.push_back(static_cast<char>(v | 0x80));
            v >>= 7;
        }
        out.push_back(static_cast<char>(v));
    }
    void Int(std::int64_t v) { Uint((static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63)); }
    void Bytes(std::string_view s) {
        Uint(s.size());
        out.append(s);
    }

    // Whether storage at p of type T was written before: then its number.
    // Otherwise it gets the next number.
    template <class T>
    std::optional<std::uint64_t> Seen(const T* p) {
        auto [it, added] = seen_.try_emplace(Key{p, &TypeTag<T>::tag}, seen_.size());
        if (added) return std::nullopt;
        return it->second;
    }

private:
    struct Key {
        const void* p;
        const char* type;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const {
            return std::hash<const void*>()(k.p) ^ (std::hash<const void*>()(k.type) * 0x9e3779b97f4a7c15ull);
        }
    };
    std::unordered_map<Key, std::uint64_t, KeyHash> seen_;
};

struct Reader {
    explicit Reader(std::string_view bytes) : in(bytes) {}

    std::string_view in;
    std::size_t at = 0;
    bool ok = true;
    Blobs* blobs = nullptr;  // where storage kept apart is read from

    bool Fail() {
        ok = false;
        return false;
    }
    std::size_t Left() const { return in.size() - at; }
    std::uint8_t Byte() {
        if (!ok || at >= in.size()) {
            ok = false;
            return 0;
        }
        return static_cast<std::uint8_t>(in[at++]);
    }
    std::uint64_t Uint() {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            std::uint8_t b = Byte();
            if (!ok) return 0;
            v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    std::int64_t Int() {
        std::uint64_t v = Uint();
        return static_cast<std::int64_t>((v >> 1) ^ (~(v & 1) + 1));
    }
    std::string_view Bytes() {
        std::uint64_t n = Uint();
        if (!ok || n > Left()) {
            ok = false;
            return {};
        }
        std::string_view s = in.substr(at, n);
        at += n;
        return s;
    }
    // A count of elements that each take at least one byte: more than the
    // bytes left is a fault, caught before anything is reserved for them.
    std::size_t Count() {
        std::uint64_t n = Uint();
        if (!ok || n > Left()) {
            ok = false;
            return 0;
        }
        return n;
    }

    // Shared storage read so far, by number.
    std::size_t Reserve() {
        shared_.emplace_back();
        return shared_.size() - 1;
    }
    void Fill(std::size_t k, std::shared_ptr<const void> p, const char* type) { shared_[k] = {std::move(p), type}; }
    template <class T>
    std::shared_ptr<const T> Shared(std::uint64_t k) {
        if (k >= shared_.size() || shared_[k].second != &TypeTag<T>::tag || !shared_[k].first) {
            ok = false;
            return nullptr;
        }
        return std::static_pointer_cast<const T>(shared_[k].first);
    }

private:
    std::vector<std::pair<std::shared_ptr<const void>, const char*>> shared_;
};

// A type's own written form: specialize it for a class that reflection
// can't take apart.
template <class T>
struct Codec;

template <class T>
void Put(Writer& w, const T& v);
template <class T>
void Get(Reader& r, T& v);

namespace detail {

template <class T>
concept HasCodec = requires(Writer& w, Reader& r, const T& c, T& m) {
    Codec<T>::Put(w, c);
    Codec<T>::Get(r, m);
};

template <class T> struct IsVector : std::false_type {};
template <class T, class A> struct IsVector<std::vector<T, A>> : std::true_type {};
template <class T> struct IsSet : std::false_type {};
template <class T, class C, class A> struct IsSet<std::set<T, C, A>> : std::true_type {};
template <class T> struct IsMap : std::false_type {};
template <class K, class V, class C, class A> struct IsMap<std::map<K, V, C, A>> : std::true_type {};
template <class T> struct IsPair : std::false_type {};
template <class A, class B> struct IsPair<std::pair<A, B>> : std::true_type {};
template <class T> struct IsOptional : std::false_type {};
template <class T> struct IsOptional<std::optional<T>> : std::true_type {};
template <class T> struct IsVariant : std::false_type {};
template <class... T> struct IsVariant<std::variant<T...>> : std::true_type {};
template <class T> struct IsShared : std::false_type {};
template <class T> struct IsShared<std::shared_ptr<T>> : std::true_type {};
template <class T> struct IsArray : std::false_type {};
template <class T, std::size_t N> struct IsArray<std::array<T, N>> : std::true_type {};

template <class T>
consteval auto Members() {
    return std::define_static_array(std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unprivileged()));
}
template <class T>
consteval bool Plain() {
    return std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()).size() ==
               std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unprivileged()).size() &&
           std::meta::bases_of(^^T, std::meta::access_context::unchecked()).empty();
}
template <std::meta::info M>
consteval bool Skipped() {
    return !std::meta::annotations_of_with_type(M, ^^Skip).empty();
}

template <std::meta::info M>
consteval bool IsBeside() {
    return !std::meta::annotations_of_with_type(M, ^^Beside).empty();
}

template <class U>
concept Blobbed = std::is_same_v<U, ListStorage> || std::is_same_v<U, MapStorage>;

// Shared storage: 0 for none, 1 and its content the first time, 2 and its
// number after that; 3 and its hash for storage kept apart; 4 and what a
// list is of storage kept apart (Blobs::Near).
template <class T>
void PutShared(Writer& w, const std::shared_ptr<T>& p) {
    using U = std::remove_const_t<T>;
    const bool beside = std::exchange(w.beside, false);
    if (!p) return w.Byte(0);
    if (w.digests) {
        w.Byte(1);
        // Only storage that is shared is worth remembering.
        const bool remember = w.memo && p.use_count() > 1;
        std::optional<ident::Digest> d;
        if (remember) d = w.memo->Find(p.get(), &TypeTag<U>::tag);
        if (!d) {
            Writer sub;
            sub.digests = true;
            sub.memo = w.memo;
            Put(sub, static_cast<const U&>(*p));
            d = ident::HashBytes(sub.out);
            if (remember) w.memo->Add(p, &TypeTag<U>::tag, *d);
        }
        w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
        return;
    }
    if constexpr (Blobbed<U>) {
        if (w.blobs) {
            if constexpr (std::is_same_v<U, ListStorage>) {
                if (auto bytes = beside ? w.blobs->Near(std::shared_ptr<const U>(p)) : std::nullopt) {
                    w.Byte(4);
                    w.Bytes(*bytes);
                    return;
                }
            }
            if (auto d = w.blobs->Keep(std::shared_ptr<const U>(p))) {
                w.Byte(3);
                w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
                return;
            }
        }
    }
    if (auto k = w.Seen<U>(p.get())) {
        w.Byte(2);
        w.Uint(*k);
        return;
    }
    w.Byte(1);
    Put(w, static_cast<const U&>(*p));
}
template <class T>
void GetShared(Reader& r, std::shared_ptr<T>& p) {
    using U = std::remove_const_t<T>;
    switch (r.Byte()) {
    case 0:
        p.reset();
        return;
    case 1: {
        std::size_t k = r.Reserve();
        auto made = std::make_shared<U>();
        Get(r, *made);
        if (!r.ok) return;
        r.Fill(k, made, &TypeTag<U>::tag);
        p = std::move(made);
        return;
    }
    case 2: {
        auto got = r.Shared<U>(r.Uint());
        if (!r.ok) return;
        p = std::const_pointer_cast<U>(std::move(got));
        return;
    }
    case 3: {
        if constexpr (Blobbed<U>) {
            ident::Digest d{};
            if (!r.blobs || r.Left() < d.size()) {
                r.Fail();
                return;
            }
            std::memcpy(d.data(), r.in.data() + r.at, d.size());
            r.at += d.size();
            std::shared_ptr<const U> got;
            if constexpr (std::is_same_v<U, ListStorage>) got = r.blobs->List(d);
            else got = r.blobs->Map(d);
            if (!got) {
                r.Fail();
                return;
            }
            p = std::const_pointer_cast<U>(std::move(got));
        } else {
            r.Fail();
        }
        return;
    }
    case 4: {
        if constexpr (std::is_same_v<U, ListStorage>) {
            const std::string_view bytes = r.Bytes();
            if (!r.ok || !r.blobs) {
                r.Fail();
                return;
            }
            std::shared_ptr<const U> got = r.blobs->LazyNear(bytes).Share();
            if (!got || got->empty()) {
                r.Fail();
                return;
            }
            p = std::const_pointer_cast<U>(std::move(got));
        } else {
            r.Fail();
        }
        return;
    }
    default:
        r.Fail();
    }
}

}  // namespace detail

template <class T>
void Put(Writer& w, const T& v) {
    if constexpr (detail::HasCodec<T>) {
        Codec<T>::Put(w, v);
    } else if constexpr (std::is_same_v<T, bool>) {
        w.Byte(v ? 1 : 0);
    } else if constexpr (std::is_enum_v<T>) {
        w.Int(static_cast<std::int64_t>(v));
    } else if constexpr (std::is_floating_point_v<T>) {
        w.Uint(std::bit_cast<std::uint64_t>(static_cast<double>(v)));
    } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        w.Int(v);
    } else if constexpr (std::is_integral_v<T>) {
        w.Uint(v);
    } else if constexpr (std::is_same_v<T, std::string>) {
        w.Bytes(v);
    } else if constexpr (detail::IsVector<T>::value || detail::IsSet<T>::value || detail::IsMap<T>::value) {
        w.Uint(v.size());
        for (const auto& e : v) Put(w, e);
    } else if constexpr (detail::IsArray<T>::value) {
        for (const auto& e : v) Put(w, e);
    } else if constexpr (detail::IsPair<T>::value) {
        Put(w, v.first);
        Put(w, v.second);
    } else if constexpr (detail::IsOptional<T>::value) {
        w.Byte(v ? 1 : 0);
        if (v) Put(w, *v);
    } else if constexpr (detail::IsVariant<T>::value) {
        w.Uint(v.index());
        std::visit([&](const auto& a) { Put(w, a); }, v);
    } else if constexpr (detail::IsShared<T>::value) {
        detail::PutShared(w, v);
    } else if constexpr (std::is_class_v<T>) {
        static_assert(detail::Plain<T>(), "a class with members that aren't public, or with bases, needs a keep::Codec");
        template for (constexpr std::meta::info m : detail::Members<T>()) {
            if constexpr (detail::Skipped<m>()) {
            } else if constexpr (detail::IsBeside<m>()) {
                w.beside = true;
                Put(w, v.[:m:]);
                w.beside = false;
            } else {
                Put(w, v.[:m:]);
            }
        }
    } else {
        static_assert(false, "a member of this type can't be kept: give it [[=keep::skip]]");
    }
}

template <class T>
void Get(Reader& r, T& v) {
    if (!r.ok) return;
    if constexpr (detail::HasCodec<T>) {
        Codec<T>::Get(r, v);
    } else if constexpr (std::is_same_v<T, bool>) {
        std::uint8_t b = r.Byte();
        if (b > 1) r.Fail();
        v = b == 1;
    } else if constexpr (std::is_enum_v<T>) {
        v = static_cast<T>(r.Int());
    } else if constexpr (std::is_floating_point_v<T>) {
        v = static_cast<T>(std::bit_cast<double>(r.Uint()));
    } else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        v = static_cast<T>(r.Int());
    } else if constexpr (std::is_integral_v<T>) {
        v = static_cast<T>(r.Uint());
    } else if constexpr (std::is_same_v<T, std::string>) {
        v = std::string(r.Bytes());
    } else if constexpr (detail::IsVector<T>::value) {
        std::size_t n = r.Count();
        v.clear();
        v.reserve(n);
        for (std::size_t k = 0; k < n && r.ok; ++k) Get(r, v.emplace_back());
    } else if constexpr (detail::IsSet<T>::value) {
        std::size_t n = r.Count();
        v.clear();
        for (std::size_t k = 0; k < n && r.ok; ++k) {
            typename T::value_type e;
            Get(r, e);
            v.insert(v.end(), std::move(e));
        }
    } else if constexpr (detail::IsMap<T>::value) {
        std::size_t n = r.Count();
        v.clear();
        for (std::size_t k = 0; k < n && r.ok; ++k) {
            std::pair<typename T::key_type, typename T::mapped_type> e;
            Get(r, e.first);
            Get(r, e.second);
            v.insert(v.end(), std::move(e));
        }
    } else if constexpr (detail::IsArray<T>::value) {
        for (auto& e : v) Get(r, e);
    } else if constexpr (detail::IsPair<T>::value) {
        Get(r, v.first);
        Get(r, v.second);
    } else if constexpr (detail::IsOptional<T>::value) {
        std::uint8_t b = r.Byte();
        if (b > 1) r.Fail();
        if (b == 1) Get(r, v.emplace());
        else v.reset();
    } else if constexpr (detail::IsVariant<T>::value) {
        std::uint64_t k = r.Uint();
        if (k >= std::variant_size_v<T>) {
            r.Fail();
            return;
        }
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            ((k == I ? (Get(r, v.template emplace<I>()), 0) : 0), ...);
        }(std::make_index_sequence<std::variant_size_v<T>>());
    } else if constexpr (detail::IsShared<T>::value) {
        detail::GetShared(r, v);
    } else if constexpr (std::is_class_v<T>) {
        static_assert(detail::Plain<T>(), "a class with members that aren't public, or with bases, needs a keep::Codec");
        template for (constexpr std::meta::info m : detail::Members<T>()) {
            if constexpr (!detail::Skipped<m>()) Get(r, v.[:m:]);
        }
    } else {
        static_assert(false, "a member of this type can't be kept: give it [[=keep::skip]]");
    }
}

// The storage of a CowVector, shared as a std::shared_ptr is.
template <class T>
struct Codec<dsl::CowVector<T>> {
    // Empty storage is none, as a CowVector made of it has none.
    static void Put(Writer& w, const dsl::CowVector<T>& v) {
        if constexpr (std::is_same_v<T, dsl::Value>) {
            // A list that is kept, and not made yet: its hash is what a
            // digest counts of it and what a record holds of it, as
            // PutShared would find by making it (BlobStore keeps a list
            // under the hash of its digest bytes).
            if (const auto* lazy = v.Pieces(); lazy && lazy->Digest() && (w.digests || w.blobs)) {
                w.Byte(w.digests ? 1 : 3);
                w.out.append(reinterpret_cast<const char*>(lazy->Digest()->data()), lazy->Digest()->size());
                return;
            }
            // A list in runs of other lists' values, not made: its hash is
            // of its values as its runs give them, the bytes that a vector
            // of them has, and it is kept from its runs. One of a member
            // beside another, which is small, is kept as what it is of
            // storage kept apart if it can be (Blobs::Near), as a vector
            // of them is: a job's arguments, which begin as those of its
            // task's other jobs do.
            if (const auto* lazy = v.Pieces(); lazy && lazy->InRuns() && !lazy->Made() && (w.digests || w.blobs)) {
                const bool beside = std::exchange(w.beside, false);
                if (!w.digests && beside) {
                    if (auto bytes = w.blobs->Near(v.Hold(), lazy)) {
                        w.Byte(4);
                        w.Bytes(*bytes);
                        return;
                    }
                }
                if (w.digests) {
                    const auto p = v.Hold();
                    std::optional<ident::Digest> d;
                    if (w.memo) d = w.memo->Find(p.get(), &TypeTag<ListStorage>::tag);
                    if (!d) {
                        Writer sub;
                        sub.digests = true;
                        sub.memo = w.memo;
                        sub.Uint(lazy->Count());
                        for (const auto& piece : lazy->Pieces()) {
                            for (const auto& e : piece.own) keep::Put(sub, e);
                        }
                        d = ident::HashBytes(sub.out);
                        if (w.memo) w.memo->Add(p, &TypeTag<ListStorage>::tag, *d);
                    }
                    w.Byte(1);
                    w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
                    return;
                }
                if (auto d = w.blobs->Keep(v)) {
                    w.Byte(3);
                    w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
                    return;
                }
                w.beside = beside;  // as a vector then, below
            }
        }
        auto p = v.Share();
        if (p && p->empty()) p = nullptr;
        detail::PutShared(w, p);
    }
    static void Get(Reader& r, dsl::CowVector<T>& v) {
        if constexpr (std::is_same_v<T, dsl::Value>) {
            // Storage kept apart stays as it is kept until it is read.
            if (r.blobs && r.ok && r.Left() > 0 && static_cast<std::uint8_t>(r.in[r.at]) == 3) {
                ident::Digest d{};
                if (r.Left() < 1 + d.size()) {
                    r.Fail();
                    return;
                }
                std::memcpy(d.data(), r.in.data() + r.at + 1, d.size());
                r.at += 1 + d.size();
                v = r.blobs->Lazy(d);
                if (v.empty()) r.Fail();
                return;
            }
            // And so does what a list is of such storage.
            if (r.blobs && r.ok && r.Left() > 0 && static_cast<std::uint8_t>(r.in[r.at]) == 4) {
                ++r.at;
                const std::string_view bytes = r.Bytes();
                if (!r.ok) return;
                v = r.blobs->LazyNear(bytes);
                if (v.empty()) r.Fail();
                return;
            }
        }
        std::shared_ptr<const std::vector<T>> p;
        detail::GetShared(r, p);
        if (r.ok) v = dsl::CowVector<T>(std::move(p));
    }
};

// The entries of maps one over another (engine::UnionCursor), as Put
// writes a map of them, whether for a digest or not: their count, then
// each.
struct UnionWritten {
    std::size_t count = 0;  // of entries
    std::size_t bytes = 0;  // of the map as it is written
    ident::Digest digest{};  // of those bytes: what DigestOf gives of the map
};
// The entries, in key order: where each is in the map that has it.
using UnionEntry = const MapStorage::value_type*;
inline std::vector<UnionEntry> UnionEntries(const std::vector<std::shared_ptr<const MapStorage>>& maps) {
    std::vector<UnionEntry> out;
    std::size_t most = 0;
    for (const auto& m : maps) most += m ? m->size() : 0;
    out.reserve(most);
    engine::UnionCursor<std::string, std::string> entries(maps);
    while (const auto* e = entries.Next()) out.push_back(e);
    return out;
}
// What the map of them is written as, without the bytes: hashed a piece
// at a time.
inline UnionWritten UnionDigest(const std::vector<UnionEntry>& entries) {
    UnionWritten out;
    out.count = entries.size();
    ident::Hasher h;
    Writer w;
    w.Uint(out.count);
    for (UnionEntry e : entries) {
        w.Bytes(e->first);
        w.Bytes(e->second);
        if (w.out.size() >= (std::size_t{1} << 16)) {
            h.Update(w.out);
            out.bytes += w.out.size();
            w.out.clear();
        }
    }
    h.Update(w.out);
    out.bytes += w.out.size();
    out.digest = h.Final();
    return out;
}
// The bytes themselves.
inline void PutUnion(Writer& w, const std::vector<UnionEntry>& entries) {
    w.Uint(entries.size());
    for (UnionEntry e : entries) {
        w.Bytes(e->first);
        w.Bytes(e->second);
    }
}

template <class K, class V>
struct Codec<engine::SharedMap<K, V>> {
    static void Put(Writer& w, const engine::SharedMap<K, V>& v) {
        // A map that is kept, and not made yet, by its hash: as the codec
        // of CowVector writes a kept list.
        if (const auto* lazy = v.Kept(); lazy && lazy->Digest() && (w.digests || w.blobs)) {
            w.Byte(w.digests ? 1 : 3);
            w.out.append(reinterpret_cast<const char*>(lazy->Digest()->data()), lazy->Digest()->size());
            return;
        }
        if constexpr (std::is_same_v<std::map<K, V>, MapStorage>) {
            // A map that is other maps, not made: its hash is of its
            // entries as they are read from those, the bytes that a map of
            // them has, and it is kept from them.
            if (const auto* lazy = v.Kept(); lazy && lazy->Leaves() && !lazy->Made() && (w.digests || w.blobs)) {
                if (w.digests) {
                    const auto p = v.Hold();
                    std::optional<ident::Digest> d;
                    if (w.memo) d = w.memo->Find(p.get(), &TypeTag<MapStorage>::tag);
                    if (!d) {
                        d = UnionDigest(UnionEntries(*lazy->Leaves())).digest;
                        if (w.memo) w.memo->Add(p, &TypeTag<MapStorage>::tag, *d);
                    }
                    w.Byte(1);
                    w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
                    return;
                }
                if (auto d = w.blobs->Keep(v)) {
                    w.Byte(3);
                    w.out.append(reinterpret_cast<const char*>(d->data()), d->size());
                    return;
                }
            }
        }
        detail::PutShared(w, v.Share());
    }
    static void Get(Reader& r, engine::SharedMap<K, V>& v) {
        if constexpr (std::is_same_v<std::map<K, V>, MapStorage>) {
            // Storage kept apart stays as it is kept until it is read.
            if (r.blobs && r.ok && r.Left() > 0 && static_cast<std::uint8_t>(r.in[r.at]) == 3) {
                ident::Digest d{};
                if (r.Left() < 1 + d.size()) {
                    r.Fail();
                    return;
                }
                std::memcpy(d.data(), r.in.data() + r.at + 1, d.size());
                r.at += 1 + d.size();
                v = r.blobs->LazyMap(d);
                if (!v.HasStorage()) r.Fail();
                return;
            }
        }
        std::shared_ptr<const std::map<K, V>> p;
        detail::GetShared(r, p);
        if (r.ok) v = engine::SharedMap<K, V>::Sharing(std::move(p));
    }
};

template <>
struct Codec<dsl::ValueList> {
    static void Put(Writer& w, const dsl::ValueList& v);
    static void Get(Reader& r, dsl::ValueList& v);
};

// A value by its kind: a path is a byte and its text, a string without
// placeholders a byte and its text. The members of Value, Segment and
// Placement are counted in codec.cpp, so that a new one isn't left out.
template <>
struct Codec<dsl::Value> {
    static void Put(Writer& w, const dsl::Value& v);
    static void Get(Reader& r, dsl::Value& v);
    // Passes a written value without making it, if it is one whose parts
    // are bytes alone: a path, a string without placeholders, a number and
    // the like, as the files of a list are. False for any other, and for
    // bytes that aren't a value: Get tells which.
    static bool Skip(Reader& r);
};

template <class T>
std::string Encode(const T& v) {
    Writer w;
    Put(w, v);
    return std::move(w.out);
}

// The bytes of a Writer of digests: the same for values that are the same,
// whatever storage they share.
template <class T>
std::string DigestBytes(const T& v, Memo* memo = nullptr) {
    Writer w;
    w.digests = true;
    w.memo = memo;
    Put(w, v);
    return std::move(w.out);
}

template <class T>
ident::Digest DigestOf(const T& v, Memo* memo = nullptr) {
    return ident::HashBytes(DigestBytes(v, memo));
}

// False if bytes isn't a whole written T.
template <class T>
bool Decode(std::string_view bytes, T& v) {
    Reader r(bytes);
    Get(r, v);
    return r.ok && r.at == bytes.size();
}

}  // namespace jolt::keep

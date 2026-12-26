#include "keep/codec.hpp"

namespace jolt::keep {

namespace {

template <class T>
consteval std::size_t memberCount() {
    return std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()).size();
}

// What the codec of a value writes by hand: a member added to one of these
// has to be added below.
static_assert(memberCount<dsl::Value>() == 10);
static_assert(memberCount<dsl::NameTag>() == 6);
static_assert(memberCount<dsl::Segment>() == 3);

// The first byte of a value: its kind in the low four bits, then which of
// its parts follow.
constexpr std::uint8_t kindMask = 0x0f;
constexpr std::uint8_t hasProducer = 0x10;
constexpr std::uint8_t hasPlace = 0x20;
constexpr std::uint8_t plainText = 0x40;  // a string: one text segment, written as its text
constexpr std::uint8_t hasMore = 0x80;    // parts its kind doesn't use, written in full

// The parts a value of its kind uses are written; any other part that is
// set, which no value should have, goes after them so that nothing is lost.
bool usesText(dsl::Value::Kind k) {
    using K = dsl::Value::Kind;
    return k == K::path || k == K::placeholder || k == K::tool || k == K::task;
}

}  // namespace

void Codec<dsl::Value>::Put(Writer& w, const dsl::Value& v) {
    using K = dsl::Value::Kind;
    std::uint8_t head = static_cast<std::uint8_t>(v.kind);
    const bool plain = v.kind == K::string && v.segments.size() == 1 && v.segments[0].kind == dsl::Segment::Kind::text && v.segments[0].producer.empty();
    const bool segments = v.kind == K::string && !plain;
    const bool items = v.kind == K::list;
    const bool entries = v.kind == K::map;
    const bool number = v.kind == K::integer || v.kind == K::size || v.kind == K::duration;
    const bool boolean = v.kind == K::boolean;
    const bool text = usesText(v.kind);
    const bool more = (!segments && !plain && !v.segments.empty()) || (!items && !v.items.empty()) || (!entries && !v.entries.empty()) ||
                      (!number && v.i != 0) || (!boolean && v.b) || (!text && !v.text.empty()) || v.tag;
    if (!v.producer.empty()) head |= hasProducer;
    if (v.place) head |= hasPlace;
    if (plain) head |= plainText;
    if (more) head |= hasMore;
    w.Byte(head);
    if (plain) w.Bytes(v.segments[0].text);
    if (segments) keep::Put(w, v.segments);
    if (items) keep::Put(w, v.items);
    if (entries) keep::Put(w, v.entries);
    if (number) w.Int(v.i);
    if (boolean) w.Byte(v.b ? 1 : 0);
    if (text) w.Bytes(v.text);
    if (!v.producer.empty()) w.Bytes(v.producer);
    if (v.place) keep::Put(w, v.place);
    if (more) {
        keep::Put(w, v.segments);
        keep::Put(w, v.items);
        keep::Put(w, v.entries);
        w.Int(v.i);
        w.Byte(v.b ? 1 : 0);
        w.Bytes(v.text);
        // An enum value's type, or the name a value was written as (DSL-041).
        w.Byte(v.tag ? (v.tag->names ? 2 : 1) : 0);
        if (v.tag) {
            if (v.tag->names) {
                w.Uint(v.tag->names->size());
                for (const auto& n : *v.tag->names) w.Bytes(n);
            }
            w.Bytes(v.tag->bare);
            w.Bytes(v.tag->unknown);
            w.Bytes(v.tag->file);
            w.Int(v.tag->line);
            w.Int(v.tag->col);
        }
    }
}

void Codec<dsl::Value>::Get(Reader& r, dsl::Value& v) {
    using K = dsl::Value::Kind;
    const std::uint8_t head = r.Byte();
    if (!r.ok) return;
    if ((head & kindMask) > static_cast<std::uint8_t>(K::task)) {
        r.Fail();
        return;
    }
    v = dsl::Value();
    v.kind = static_cast<K>(head & kindMask);
    const bool plain = head & plainText;
    if (plain && v.kind != K::string) {
        r.Fail();
        return;
    }
    if (plain) v.segments = {dsl::Segment(dsl::Segment::Kind::text, std::string(r.Bytes()))};
    if (v.kind == K::string && !plain) keep::Get(r, v.segments);
    if (v.kind == K::list) keep::Get(r, v.items);
    if (v.kind == K::map) keep::Get(r, v.entries);
    if (v.kind == K::integer || v.kind == K::size || v.kind == K::duration) v.i = r.Int();
    if (v.kind == K::boolean) {
        std::uint8_t b = r.Byte();
        if (b > 1) r.Fail();
        v.b = b == 1;
    }
    if (usesText(v.kind)) v.text = std::string(r.Bytes());
    if (head & hasProducer) v.producer = std::string(r.Bytes());
    if (head & hasPlace) keep::Get(r, v.place);
    if (head & hasMore) {
        keep::Get(r, v.segments);
        keep::Get(r, v.items);
        keep::Get(r, v.entries);
        v.i = r.Int();
        std::uint8_t b = r.Byte();
        if (b > 1) r.Fail();
        v.b = b == 1;
        v.text = std::string(r.Bytes());
        const std::uint8_t tagged = r.Byte();
        if (tagged > 2) r.Fail();
        if (r.ok && tagged) {
            auto tag = std::make_shared<dsl::NameTag>();
            if (tagged == 2) {
                std::vector<std::string> names;
                const std::size_t n = r.Count();
                for (std::size_t k = 0; k < n && r.ok; ++k) names.emplace_back(r.Bytes());
                tag->names = std::make_shared<const std::vector<std::string>>(std::move(names));
            }
            tag->bare = std::string(r.Bytes());
            tag->unknown = std::string(r.Bytes());
            tag->file = std::string(r.Bytes());
            tag->line = static_cast<int>(r.Int());
            tag->col = static_cast<int>(r.Int());
            v.tag = std::move(tag);
        }
    }
}

// As Get reads it.
bool Codec<dsl::Value>::Skip(Reader& r) {
    using K = dsl::Value::Kind;
    const std::uint8_t head = r.Byte();
    if (!r.ok || (head & kindMask) > static_cast<std::uint8_t>(K::task)) return false;
    const K kind = static_cast<K>(head & kindMask);
    const bool plain = head & plainText;
    if (plain && kind != K::string) return false;
    // Segments, items, entries, a place and the parts a kind doesn't use
    // are made of more than bytes.
    if ((kind == K::string && !plain) || kind == K::list || kind == K::map || (head & (hasPlace | hasMore))) return false;
    if (plain) (void)r.Bytes();
    if (kind == K::integer || kind == K::size || kind == K::duration) (void)r.Int();
    if (kind == K::boolean && r.Byte() > 1) return false;
    if (usesText(kind)) (void)r.Bytes();
    if (head & hasProducer) (void)r.Bytes();
    return r.ok;
}

void Codec<dsl::ValueList>::Put(Writer& w, const dsl::ValueList& v) {
    w.Uint(v.Head().size());
    for (const auto& e : v.Head()) keep::Put(w, e);
    Codec<dsl::CowVector<dsl::Value>>::Put(w, v.Tail());
}

void Codec<dsl::ValueList>::Get(Reader& r, dsl::ValueList& v) {
    std::size_t n = r.Count();
    std::vector<dsl::Value> head;
    head.reserve(n);
    for (std::size_t k = 0; k < n && r.ok; ++k) keep::Get(r, head.emplace_back());
    // A list's shared tail is never empty; one kept apart isn't made
    // into a vector until it is read (Codec<CowVector>).
    dsl::CowVector<dsl::Value> tail;
    Codec<dsl::CowVector<dsl::Value>>::Get(r, tail);
    if (!r.ok) return;
    v = tail.empty() ? dsl::ValueList(std::move(head)) : dsl::ValueList(std::move(head), std::move(tail));
}

}  // namespace jolt::keep

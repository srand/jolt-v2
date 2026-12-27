#include "dsl/value.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <optional>
#include <vector>

namespace jolt::dsl {

std::string ValueType::String() const {
    if (optional) {
        ValueType t = *this;
        t.optional = false;
        return t.String() + "?";
    }
    switch (kind) {
    case Kind::string: return "string";
    case Kind::boolean: return "bool";
    case Kind::integer: return "int";
    case Kind::size: return "size";
    case Kind::duration: return "duration";
    case Kind::path: return "path";
    case Kind::list: return "list<" + elem->String() + ">";
    case Kind::map: return "map<string, " + elem->String() + ">";
    case Kind::tool: return "tool";
    case Kind::task: return "task";
    case Kind::layout: return "layout";
    case Kind::enum_: {
        // As jolt fmt writes it (DSL-041 rule 12).
        std::string s = "enum {";
        for (std::size_t k = 0; names && k < names->size(); ++k) s += (k ? ", " : " ") + (*names)[k];
        return s + (names && !names->empty() ? " }" : "}");
    }
    }
    return "?";
}

bool ValueType::HasName(std::string_view name) const {
    if (!names) return false;
    for (const auto& n : *names) {
        if (n == name) return true;
    }
    return false;
}

bool ValueType::Same(const ValueType& o) const {
    if (kind != o.kind || optional != o.optional) return false;
    if (kind == Kind::enum_) {
        if (!names || !o.names || names->size() != o.names->size()) return false;
        for (const auto& n : *names) {
            if (!o.HasName(n)) return false;
        }
        return true;
    }
    if (static_cast<bool>(elem) != static_cast<bool>(o.elem)) return false;
    return !elem || elem->Same(*o.elem);
}

std::string ValueType::Key() const {
    if (kind == Kind::enum_ && names) {
        std::vector<std::string> sorted = *names;
        std::sort(sorted.begin(), sorted.end());
        return ValueType::EnumOf(std::move(sorted)).String() + (optional ? "?" : "");
    }
    if (kind == Kind::list) return "list<" + elem->Key() + ">";
    if (kind == Kind::map) return "map<string, " + elem->Key() + ">";
    return String();
}

Value Value::Enum(std::string name, std::shared_ptr<const std::vector<std::string>> names) {
    Value v = String(std::move(name));
    auto tag = std::make_shared<NameTag>();
    tag->names = std::move(names);
    v.tag = std::move(tag);
    return v;
}

Value Value::String(std::string s) {
    Value v;
    v.kind = Kind::string;
    if (!s.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(s)});
    return v;
}
Value Value::Bool(bool b) {
    Value v;
    v.kind = Kind::boolean;
    v.b = b;
    return v;
}
Value Value::Int(std::int64_t i) {
    Value v;
    v.kind = Kind::integer;
    v.i = i;
    return v;
}
Value Value::Size(std::int64_t bytes) {
    Value v;
    v.kind = Kind::size;
    v.i = bytes;
    return v;
}
Value Value::Duration(std::int64_t seconds) {
    Value v;
    v.kind = Kind::duration;
    v.i = seconds;
    return v;
}
Value Value::Path(std::string p) {
    Value v;
    v.kind = Kind::path;
    v.text = std::move(p);
    return v;
}
Value Value::Generated(std::string producer, std::string relative) {
    Value v = Path(std::move(relative));
    v.producer = std::move(producer);
    return v;
}
Value Value::List(std::vector<Value> items) {
    Value v;
    v.kind = Kind::list;
    v.items = std::move(items);
    return v;
}
Value Value::Map(std::vector<std::pair<std::string, Value>> entries) {
    Value v;
    v.kind = Kind::map;
    v.entries = std::move(entries);
    return v;
}
Value Value::Placeholder(std::string name) {
    Value v;
    v.kind = Kind::placeholder;
    v.text = std::move(name);
    return v;
}
Value Value::HostTool(std::string host) {
    Value v;
    v.kind = Kind::tool;
    v.text = std::move(host);
    v.b = true;
    return v;
}
Value Value::TaskTool(std::string task, std::string config) {
    Value v;
    v.kind = Kind::tool;
    v.text = std::move(task);
    v.producer = std::move(config);
    return v;
}
Value Value::None() {
    Value v;
    v.kind = Kind::none;
    return v;
}
Value Value::Task(std::string task, std::string config, bool private_, std::vector<std::pair<std::string, Value>> bindings,
                  const std::string& file, int line, int col) {
    Value v;
    v.kind = Kind::task;
    v.text = std::move(task);
    v.producer = std::move(config);
    v.b = private_;
    v.entries = std::move(bindings);
    v.segments = {Segment{Segment::Kind::path, file, std::to_string(line) + ":" + std::to_string(col)}};
    return v;
}

bool Value::IsPlainString() const {
    if (kind != Kind::string) return false;
    for (const auto& s : segments) {
        if (s.kind != Segment::Kind::text) return false;
    }
    return true;
}

std::string Value::Plain() const {
    std::string out;
    for (const auto& s : segments) out += s.text;
    return out;
}

std::string Value::TypeName() const {
    switch (kind) {
    case Kind::string:
        if (IsEnum()) {
            ValueType t = ValueType::Of(ValueType::Kind::enum_);
            t.names = tag->names;
            return t.String();
        }
        return "string";
    case Kind::boolean: return "bool";
    case Kind::integer: return "int";
    case Kind::size: return "size";
    case Kind::duration: return "duration";
    case Kind::path: return "path";
    case Kind::list: return items.empty() ? (producer.empty() ? "list" : producer) : "list<" + items.front().TypeName() + ">";
    case Kind::map: return entries.empty() ? "map" : "map<string, " + entries.front().second.TypeName() + ">";
    case Kind::placeholder: return "placeholder";
    case Kind::tool: return "tool";
    case Kind::none: return "none";
    case Kind::task: return "task";
    }
    return "?";
}

std::string Value::String() const {
    switch (kind) {
    case Kind::string: {
        if (IsEnum()) return Plain();  // an enum value is written bare (DSL-041)
        std::string s = "\"";
        for (const auto& seg : segments) {
            switch (seg.kind) {
            case Segment::Kind::text: s += seg.text; break;
            case Segment::Kind::placeholder: s += "${" + seg.text + "}"; break;
            case Segment::Kind::path: s += "${path:" + seg.text + "}"; break;
            }
        }
        return s + "\"";
    }
    case Kind::boolean: return b ? "true" : "false";
    case Kind::integer: return std::to_string(i);
    case Kind::size: return std::format("{} B", i);
    case Kind::duration: return std::format("{} s", i);
    case Kind::path: {
        std::string p = producer.empty() ? "path:" + text : "out:" + producer + "/" + text;
        if (!place) return p;
        // Its place in an artifact (DSL-037).
        const std::string strip = place->strip < 0 ? std::string("\"all\"") : std::to_string(place->strip);
        if (place->kind == Placement::Kind::as) return p + " as \"" + place->dest + "\"";
        if (place->kind == Placement::Kind::strip) return p + " strip " + strip;
        return "\"" + place->dest + "\" / " + p + (place->strip ? " strip " + strip : std::string());
    }
    case Kind::placeholder: return "${" + text + "}";
    case Kind::tool: return b ? "host." + text : "task " + text + (producer.empty() ? "" : "@" + producer);
    case Kind::none: return "none";
    case Kind::task: {
        // As a requires entry is written (DSL-038).
        std::string s = (b ? "private " : "") + text + (producer.empty() ? "" : "@" + producer);
        if (!entries.empty()) {
            s += " {";
            for (std::size_t k = 0; k < entries.size(); ++k) s += (k ? ", " : " ") + entries[k].first + " = " + entries[k].second.String();
            s += " }";
        }
        return s;
    }
    case Kind::list: {
        std::string s = "[";
        for (std::size_t k = 0; k < items.size(); ++k) {
            if (k) s += ", ";
            s += items[k].String();
        }
        return s + "]";
    }
    case Kind::map: {
        std::string s = "{";
        for (std::size_t k = 0; k < entries.size(); ++k) {
            s += k ? ", " : " ";
            s += entries[k].first + " = " + entries[k].second.String();
        }
        return s + (entries.empty() ? "}" : " }");
    }
    }
    return "?";
}

bool Value::operator==(const Value& o) const {
    if (kind != o.kind) return false;
    switch (kind) {
    case Kind::string: return segments == o.segments;
    case Kind::boolean: return b == o.b;
    case Kind::integer:
    case Kind::size:
    case Kind::duration: return i == o.i;
    case Kind::path: return text == o.text && producer == o.producer && SamePlace(*this, o);
    case Kind::placeholder: return text == o.text;
    case Kind::tool: return b == o.b && text == o.text && producer == o.producer;
    case Kind::list: return items == o.items;
    case Kind::map: return entries == o.entries;
    case Kind::none: return true;
    case Kind::task: return b == o.b && text == o.text && producer == o.producer && entries == o.entries;
    }
    return false;
}

namespace {

std::size_t combine(std::size_t seed, std::size_t h) { return seed ^ (h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2)); }

std::size_t hashText(std::string_view s) { return std::hash<std::string_view>{}(s); }

}  // namespace

// The fields operator== compares, for each kind.
std::size_t ValueHash::operator()(const Value& v) const {
    std::size_t h = static_cast<std::size_t>(v.kind);
    switch (v.kind) {
    case Value::Kind::string:
        for (const auto& s : v.segments) h = combine(combine(combine(h, static_cast<std::size_t>(s.kind)), hashText(s.text)), hashText(s.producer));
        return h;
    case Value::Kind::boolean: return combine(h, v.b);
    case Value::Kind::integer:
    case Value::Kind::size:
    case Value::Kind::duration: return combine(h, std::hash<std::int64_t>{}(v.i));
    case Value::Kind::path: return combine(combine(h, hashText(v.text)), hashText(v.producer));
    case Value::Kind::placeholder: return combine(h, hashText(v.text));
    case Value::Kind::tool: return combine(combine(combine(h, v.b), hashText(v.text)), hashText(v.producer));
    case Value::Kind::list:
        for (const auto& item : v.items) h = combine(h, (*this)(item));
        return h;
    case Value::Kind::map:
        for (const auto& [k, e] : v.entries) h = combine(combine(h, hashText(k)), (*this)(e));
        return h;
    case Value::Kind::none: return h;
    case Value::Kind::task:
        h = combine(combine(combine(h, v.b), hashText(v.text)), hashText(v.producer));
        for (const auto& [k, e] : v.entries) h = combine(combine(h, hashText(k)), (*this)(e));
        return h;
    }
    return h;
}

bool SamePlace(const Value& a, const Value& b) { return a.place == b.place || (a.place && b.place && *a.place == *b.place); }

bool Identical(const Value& a, const Value& b) {
    if (a.kind != b.kind || a.b != b.b || a.i != b.i || a.text != b.text || a.producer != b.producer || !SamePlace(a, b)) return false;
    if (a.tag != b.tag && !(a.tag && b.tag && *a.tag == *b.tag)) return false;
    if (!(a.segments == b.segments) || a.items.size() != b.items.size() || a.entries.size() != b.entries.size()) return false;
    if (!a.items.SharesWith(b.items)) {
        for (std::size_t k = 0; k < a.items.size(); ++k) {
            if (!Identical(a.items[k], b.items[k])) return false;
        }
    }
    if (!a.entries.SharesWith(b.entries)) {
        for (std::size_t k = 0; k < a.entries.size(); ++k) {
            if (a.entries[k].first != b.entries[k].first || !Identical(a.entries[k].second, b.entries[k].second)) return false;
        }
    }
    return true;
}

CowVector<Value> JoinedLists::Of(const CowVector<Value>& a, const CowVector<Value>& b) {
    CowVector<Value> joined = a;
    if (a.empty() || b.empty()) {
        joined.Append(b);  // shares the storage of the one that isn't empty
        return joined;
    }
    // By the storage's address, which a list in runs has without being
    // made: it stays in runs, and so does the two joined (JoinLater).
    const std::pair<const void*, const void*> key{a.Id(), b.Id()};
    if (auto it = made_.find(key); it != made_.end()) return it->second.joined;
    const auto inRuns = [](const CowVector<Value>& list) {
        const auto* lazy = list.Pieces();
        return lazy && lazy->InRuns() && !lazy->Made();
    };
    if (inRuns(a) || inRuns(b)) joined = JoinLater({a, b});
    else joined.Append(b);
    // Not without end: an evaluation that joins lists it makes anew each
    // time finds none of them again.
    if (made_.size() < 256) made_.emplace(key, Made{a, b, joined});
    return joined;
}

void ValueInterner::Intern(Value& v) {
    auto [it, added] = values_.insert(v);
    if (!added) v = *it;
}

namespace {

// A set of values, by pointer, whose values compare and hash as the values
// do (ValueHash, operator==): open addressing over one array, each slot
// with its value's hash, so that a value is hashed once and nothing is
// allocated per value. The values must outlive it, unchanged. It is made
// for n values, with no array to grow when it gets no more than those,
// and grows when it gets more: for the values of lists that mostly hold
// the same ones, n is how many one of them has, not all of them together.
class ValueSet {
public:
    explicit ValueSet(std::size_t n) {
        std::size_t cap = 16;
        while (cap < 2 * n) cap *= 2;
        slots_.resize(cap);
        mask_ = cap - 1;
    }
    // Adds v: false if the set holds an equal value already.
    bool Insert(const Value& v) {
        const std::size_t h = ValueHash{}(v);
        for (std::size_t k = h & mask_;; k = (k + 1) & mask_) {
            Slot& s = slots_[k];
            if (!s.v) {
                s = Slot{h, &v};
                if (++count_ * 2 > slots_.size()) grow();
                return true;
            }
            if (s.h == h && *s.v == v) return false;
        }
    }
    bool Contains(const Value& v) const {
        const std::size_t h = ValueHash{}(v);
        for (std::size_t k = h & mask_;; k = (k + 1) & mask_) {
            const Slot& s = slots_[k];
            if (!s.v) return false;
            if (s.h == h && *s.v == v) return true;
        }
    }

private:
    struct Slot {
        std::size_t h = 0;
        const Value* v = nullptr;
    };
    // Twice the slots: no more than half of them are ever taken.
    void grow() {
        std::vector<Slot> old(slots_.size() * 2);
        old.swap(slots_);
        mask_ = slots_.size() - 1;
        for (const Slot& s : old) {
            if (!s.v) continue;
            std::size_t k = s.h & mask_;
            while (slots_[k].v) k = (k + 1) & mask_;
            slots_[k] = s;
        }
    }
    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    std::size_t count_ = 0;
};

// Which values of the list KeepLast keeps: the last of each, which seen
// holds when given. Returns how many.
std::size_t lastOfEach(const std::vector<Value>& values, std::vector<bool>& keep, ValueSet* seen = nullptr) {
    keep.assign(values.size(), true);
    if (values.size() < 2 && !seen) return values.size();
    std::optional<ValueSet> own;
    if (!seen) seen = &own.emplace(values.size());
    std::size_t kept = 0;
    for (std::size_t k = values.size(); k-- > 0;) {
        keep[k] = seen->Insert(values[k]);
        kept += keep[k];
    }
    return kept;
}

// A list that is runs of other lists' values, in order: what KeepLastOf
// keeps of some lists, or the lists one after another. It holds the lists,
// whose storage doesn't change while another holds it, and is made into a
// vector only when something reads it as one.
class RunList final : public LazyVector<Value> {
public:
    RunList(std::vector<CowVector<Value>> lists, std::vector<Piece> runs, std::size_t count)
        : LazyVector<Value>(count), lists_(std::move(lists)), runs_(std::move(runs)) {}

    std::span<const Piece> Pieces() const override { return runs_; }
    bool InRuns() const override { return true; }

protected:
    void Fill(std::vector<Value>& into) const override {
        into.reserve(Count());
        for (const Piece& p : runs_) into.insert(into.end(), p.own.begin(), p.own.end());
    }

private:
    const std::vector<CowVector<Value>> lists_;
    const std::vector<Piece> runs_;
};

// Whether the list is in runs and not made: read by its runs then.
bool inRuns(const CowVector<Value>& list) {
    const auto* lazy = list.Pieces();
    return lazy && lazy->InRuns() && !lazy->Made();
}

}  // namespace

void KeepLast(std::vector<Value>& values) {
    std::vector<bool> keep;
    std::size_t kept = lastOfEach(values, keep);
    if (kept == values.size()) return;
    std::vector<Value> out;
    out.reserve(kept);
    for (std::size_t k = 0; k < values.size(); ++k) {
        if (keep[k]) out.push_back(std::move(values[k]));
    }
    values = std::move(out);
}

void KeepLast(CowVector<Value>& values) {
    if (inRuns(values)) {
        values = KeepLastOf({&values});
        return;
    }
    std::vector<bool> keep;
    std::size_t kept = lastOfEach(values.Get(), keep);
    if (kept == values.size()) return;  // shared or not, unchanged
    std::vector<Value> out;
    out.reserve(kept);
    for (std::size_t k = 0; k < values.size(); ++k) {
        if (keep[k]) out.push_back(values[k]);
    }
    values = std::move(out);
}

CowVector<Value> KeepLastOf(const std::vector<const CowVector<Value>*>& lists) {
    std::size_t n = 0;
    for (const auto* l : lists) n += l->size();
    if (n == 0) return {};
    // The last of each, from the end: the values stay where the lists hold
    // them, and what is kept of a list is runs of them.
    using Run = LazyVector<Value>::Piece;
    // As many as the longest of them to begin with: lists that are merged
    // mostly hold the same values (the headers of dependencies that share
    // theirs), and a set for all of them together is hundreds of
    // megabytes that are touched and never used.
    std::size_t longest = 0;
    for (const auto* l : lists) longest = std::max(longest, l->size());
    ValueSet seen(longest);
    std::vector<Run> kept;                // the last first
    std::vector<CowVector<Value>> held;   // the lists it keeps a value of
    std::vector<std::span<const Value>> runs;
    std::size_t count = 0;
    for (auto l = lists.rbegin(); l != lists.rend(); ++l) {
        if ((*l)->empty()) continue;
        runs.clear();
        ForEachRun(**l, [&](std::span<const Value> r) { runs.push_back(r); });
        const std::size_t before = count;
        for (auto r = runs.rbegin(); r != runs.rend(); ++r) {
            // Whether the run kept last begins with the value after this
            // one: runs are joined within a run of the list only, as two
            // of them needn't be of one vector.
            bool open = false;
            for (std::size_t k = r->size(); k-- > 0;) {
                const Value& v = (*r)[k];
                if (!seen.Insert(v)) {
                    open = false;
                    continue;
                }
                if (open) kept.back().own = std::span<const Value>(&v, kept.back().own.size() + 1);
                else kept.push_back(Run{nullptr, 0, 0, std::span<const Value>(&v, 1)});
                open = true;
                ++count;
            }
        }
        if (count != before) held.push_back(**l);
    }
    // One list, all of it: itself, shared.
    if (held.size() == 1 && count == held.front().size()) return held.front();
    std::reverse(kept.begin(), kept.end());
    if (count >= KeepLastLater) {
        std::reverse(held.begin(), held.end());
        return CowVector<Value>::Lazy(std::make_shared<const RunList>(std::move(held), std::move(kept), count));
    }
    std::vector<Value> out;
    out.reserve(count);
    for (const Run& r : kept) out.insert(out.end(), r.own.begin(), r.own.end());
    return CowVector<Value>(std::move(out));
}

CowVector<Value> JoinLater(const std::vector<CowVector<Value>>& lists) {
    using Run = LazyVector<Value>::Piece;
    std::vector<Run> runs;
    std::vector<CowVector<Value>> held;
    std::size_t count = 0;
    for (const auto& l : lists) {
        if (l.empty()) continue;
        held.push_back(l);
        count += l.size();
    }
    if (held.empty()) return {};
    if (held.size() == 1) return held.front();
    if (count < KeepLastLater) {
        std::vector<Value> out;
        out.reserve(count);
        for (const auto& l : held) {
            ForEachRun(l, [&](std::span<const Value> r) { out.insert(out.end(), r.begin(), r.end()); });
        }
        return CowVector<Value>(std::move(out));
    }
    for (const auto& l : held) {
        ForEachRun(l, [&](std::span<const Value> r) {
            if (!r.empty()) runs.push_back(Run{nullptr, 0, 0, r});
        });
    }
    return CowVector<Value>::Lazy(std::make_shared<const RunList>(std::move(held), std::move(runs), count));
}

bool IdenticalLists(const std::vector<const CowVector<Value>*>& a, const CowVector<Value>& b) {
    std::size_t n = 0;
    for (const auto* l : a) n += l->size();
    if (n != b.size()) return false;
    std::vector<std::span<const Value>> as, bs;
    for (const auto* l : a) {
        ForEachRun(*l, [&](std::span<const Value> r) { as.push_back(r); });
    }
    ForEachRun(b, [&](std::span<const Value> r) { bs.push_back(r); });
    std::size_t i = 0, j = 0, ai = 0, bj = 0;  // the run of each, and where in it
    while (i < as.size() && j < bs.size()) {
        if (ai == as[i].size()) {
            ++i;
            ai = 0;
            continue;
        }
        if (bj == bs[j].size()) {
            ++j;
            bj = 0;
            continue;
        }
        const std::size_t left = std::min(as[i].size() - ai, bs[j].size() - bj);
        // The same values of one vector: identical without a look.
        if (&as[i][ai] != &bs[j][bj]) {
            for (std::size_t k = 0; k < left; ++k) {
                if (!Identical(as[i][ai + k], bs[j][bj + k])) return false;
            }
        }
        ai += left;
        bj += left;
    }
    return true;
}

// KeepLast(a ++ b) = (KeepLast(a) without the values of b) ++ KeepLast(b):
// a value of both is last in b; the others keep their order.
void AppendKeepLast(CowVector<Value>& values, const CowVector<Value>& more) {
    if (more.empty()) return;
    if (values.empty()) {
        // KeepLast(more), which shares more when it has no duplicates.
        values = more;
        KeepLast(values);
        return;
    }
    // Lists in runs stay that: neither is made, nor is the result.
    if (inRuns(values) || inRuns(more)) {
        values = KeepLastOf({&values, &more});
        return;
    }
    // The values of more: the last of each kept.
    std::vector<bool> keep;
    ValueSet later(more.size());
    const std::size_t kept = lastOfEach(more.Get(), keep, &later);
    // Which of values more holds too, and leave their place for more's.
    const auto& cur = values.Get();
    std::vector<bool> gone(cur.size());
    std::size_t left = cur.size();
    for (std::size_t k = 0; k < cur.size(); ++k) {
        gone[k] = later.Contains(cur[k]);
        left -= gone[k];
    }
    // more holds all of them, and no duplicate: the result is more, whose
    // storage is shared rather than copied.
    if (left == 0 && kept == more.size()) {
        values = more;
        return;
    }
    // The rest of values, then more's: moved where values's storage is its
    // own, copied into a vector of their own where it is shared. more's
    // storage stays more's, so later's pointers stay valid.
    std::vector<Value> out;
    out.reserve(left + kept);
    if (values.IsShared()) {
        for (std::size_t k = 0; k < cur.size(); ++k) {
            if (!gone[k]) out.push_back(cur[k]);
        }
    } else {
        auto& own = values.Mut();
        for (std::size_t k = 0; k < own.size(); ++k) {
            if (!gone[k]) out.push_back(std::move(own[k]));
        }
    }
    for (std::size_t k = 0; k < more.size(); ++k) {
        if (keep[k]) out.push_back(more[k]);
    }
    values = std::move(out);
}

ValueList::ValueList(std::vector<Value> head, std::shared_ptr<const std::vector<Value>> shared)
    : own_(std::move(head)), tail_(std::move(shared)) {}

ValueList::ValueList(std::vector<Value> head, CowVector<Value> tail) : own_(std::move(head)), tail_(std::move(tail)) {}

const Value& ValueList::at(size_type k) const {
    if (k >= size()) throw std::out_of_range("ValueList::at");
    return (*this)[k];
}

std::vector<Value>& ValueList::Own() {
    if (!tail_.empty()) {
        own_.insert(own_.end(), tail_.begin(), tail_.end());
        tail_.clear();
    }
    return own_;
}

std::vector<Value> ValueList::Vector() const {
    std::vector<Value> out;
    out.reserve(size());
    out.insert(out.end(), begin(), end());
    return out;
}

bool operator==(const ValueList& a, const ValueList& b) {
    if (a.size() != b.size()) return false;
    if (a.own_.size() == b.own_.size() && a.tail_.Id() == b.tail_.Id()) return a.own_ == b.own_;
    for (std::size_t k = 0; k < a.size(); ++k) {
        if (!(a[k] == b[k])) return false;
    }
    return true;
}

}  // namespace jolt::dsl

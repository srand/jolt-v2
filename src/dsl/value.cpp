#include "dsl/value.hpp"

#include <format>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace jolt::dsl {

std::string ValueType::String() const {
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
    }
    return "?";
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
    case Kind::string: return "string";
    case Kind::boolean: return "bool";
    case Kind::integer: return "int";
    case Kind::size: return "size";
    case Kind::duration: return "duration";
    case Kind::path: return "path";
    case Kind::list: return items.empty() ? "list" : "list<" + items.front().TypeName() + ">";
    case Kind::map: return entries.empty() ? "map" : "map<string, " + entries.front().second.TypeName() + ">";
    case Kind::placeholder: return "placeholder";
    case Kind::tool: return "tool";
    }
    return "?";
}

std::string Value::String() const {
    switch (kind) {
    case Kind::string: {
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
    case Kind::path: return producer.empty() ? "path:" + text : "out:" + producer + "/" + text;
    case Kind::placeholder: return "${" + text + "}";
    case Kind::tool: return b ? "host." + text : "task " + text + (producer.empty() ? "" : "@" + producer);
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
    case Kind::path: return text == o.text && producer == o.producer;
    case Kind::placeholder: return text == o.text;
    case Kind::tool: return b == o.b && text == o.text && producer == o.producer;
    case Kind::list: return items == o.items;
    case Kind::map: return entries == o.entries;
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
    }
    return h;
}

bool Identical(const Value& a, const Value& b) {
    if (a.kind != b.kind || a.b != b.b || a.i != b.i || a.text != b.text || a.producer != b.producer) return false;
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

void ValueInterner::Intern(Value& v) {
    auto [it, added] = values_.insert(v);
    if (!added) v = *it;
}

namespace {

struct PtrHash {
    std::size_t operator()(const Value* v) const { return ValueHash{}(*v); }
};
struct PtrEqual {
    bool operator()(const Value* a, const Value* b) const { return *a == *b; }
};

// Which values of the list KeepLast keeps: the last of each. Returns how many.
std::size_t lastOfEach(const std::vector<Value>& values, std::vector<bool>& keep) {
    keep.assign(values.size(), true);
    if (values.size() < 2) return values.size();
    std::size_t kept = 0;
    std::unordered_set<const Value*, PtrHash, PtrEqual> seen;
    seen.reserve(values.size());
    for (std::size_t k = values.size(); k-- > 0;) {
        keep[k] = seen.insert(&values[k]).second;
        kept += keep[k];
    }
    return kept;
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
    std::vector<bool> keep;
    lastOfEach(more.Get(), keep);
    std::unordered_set<const Value*, PtrHash, PtrEqual> later;
    later.reserve(more.size());
    for (std::size_t k = 0; k < more.size(); ++k) {
        if (keep[k]) later.insert(&more[k]);
    }
    // more's storage stays more's, so later's pointers stay valid when
    // values gets a vector of its own.
    auto& out = values.Mut();
    std::erase_if(out, [&](const Value& v) { return later.contains(&v); });
    out.reserve(out.size() + later.size());
    for (std::size_t k = 0; k < more.size(); ++k) {
        if (keep[k]) out.push_back(more[k]);
    }
}

ValueList::ValueList(std::vector<Value> head, std::shared_ptr<const std::vector<Value>> shared) : own_(std::move(head)) {
    if (shared && !shared->empty()) shared_ = std::move(shared);
}

const Value& ValueList::at(size_type k) const {
    if (k >= size()) throw std::out_of_range("ValueList::at");
    return (*this)[k];
}

std::vector<Value>& ValueList::Own() {
    if (shared_) {
        own_.insert(own_.end(), shared_->begin(), shared_->end());
        shared_.reset();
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
    if (a.own_.size() == b.own_.size() && a.shared_ == b.shared_) return a.own_ == b.own_;
    for (std::size_t k = 0; k < a.size(); ++k) {
        if (!(a[k] == b[k])) return false;
    }
    return true;
}

}  // namespace jolt::dsl

#include "dsl/layout.hpp"

#include <format>

namespace jolt::dsl {

namespace {

std::vector<std::string> parts(const std::string& p) {
    std::vector<std::string> out;
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t slash = p.find('/', k);
        if (slash == std::string::npos) slash = p.size();
        if (slash > k) out.push_back(p.substr(k, slash - k));
        k = slash + 1;
    }
    return out;
}

std::string joined(const std::vector<std::string>& ps, std::size_t from) {
    std::string out;
    for (std::size_t k = from; k < ps.size(); ++k) out += (out.empty() ? "" : "/") + ps[k];
    return out;
}

// dir/rel, where dir "." is the root and rel may be empty.
std::string below(const std::string& dir, const std::string& rel) {
    if (dir == "." || dir.empty()) return rel;
    return rel.empty() ? dir : dir + "/" + rel;
}

bool isDir(const Value& v) { return v.text.empty() || v.text.ends_with("/"); }

// A pattern entry stands, where its place is computed, for the directory
// its files are in.
LayoutEntry asDirEntry(const LayoutEntry& e) {
    if (!e.pattern) return e;
    LayoutEntry d = e;
    d.pattern = false;
    d.source.text = PatternDir(e);
    return d;
}

}  // namespace

std::string PatternDir(const LayoutEntry& e) {
    std::string out;
    for (const auto& p : parts(e.source.text)) {
        if (p.find_first_of("*?[") != std::string::npos) break;
        out += p + "/";
    }
    return out;
}

bool Placed(const Value& v) {
    if (v.kind == Value::Kind::path) return v.place != nullptr;
    for (const auto& i : v.items) {
        if (Placed(i)) return true;
    }
    for (const auto& [k, i] : v.entries) {
        if (Placed(i)) return true;
    }
    return false;
}

LayoutEntry EntryOf(const Value& path) {
    LayoutEntry e;
    e.source = path;
    e.source.place.reset();
    if (!path.place) return e;
    switch (path.place->kind) {
    case Placement::Kind::strip:  // not placed with "/": evaluation fails before
    case Placement::Kind::under:
        e.kind = LayoutEntry::Kind::under;
        e.dest = path.place->kind == Placement::Kind::under ? path.place->dest : std::string(".");
        e.strip = path.place->strip;
        e.pattern = path.place->pattern;
        break;
    case Placement::Kind::as:
        e.kind = LayoutEntry::Kind::as;
        e.dest = path.place->dest;
        break;
    }
    return e;
}

Value EntriesValue(const std::vector<LayoutEntry>& entries) {
    std::vector<Value> out;
    for (const auto& e : entries) {
        const char* kind = e.kind == LayoutEntry::Kind::under ? "under" : e.kind == LayoutEntry::Kind::as ? "as" : "default";
        out.push_back(Value::Map({{"dest", Value::String(e.dest)},
                                  {"kind", Value::String(kind)},
                                  {"pattern", Value::Bool(e.pattern)},
                                  {"source", e.source},
                                  {"strip", Value::Int(e.strip)}}));
    }
    return Value::List(std::move(out));
}

std::variant<std::vector<LayoutEntry>, std::string> EntriesOf(const std::map<std::string, Value>& fields) {
    auto it = fields.find("entries");
    if (it == fields.end() || it->second.kind != Value::Kind::list) return std::string("an artifact.layout job has no entries");
    return EntriesOfList(it->second);
}

std::variant<std::vector<LayoutEntry>, std::string> EntriesOfList(const Value& list) {
    std::vector<LayoutEntry> out;
    for (const auto& m : list.items) {
        LayoutEntry e;
        bool source = false;
        for (const auto& [k, v] : m.entries) {
            if (k == "dest") e.dest = v.Plain();
            if (k == "strip") e.strip = static_cast<int>(v.i);
            if (k == "pattern") e.pattern = v.kind == Value::Kind::boolean && v.b;
            if (k == "source") {
                e.source = v;
                source = v.kind == Value::Kind::path;
            }
            if (k == "kind") e.kind = v.Plain() == "under" ? LayoutEntry::Kind::under : v.Plain() == "as" ? LayoutEntry::Kind::as : LayoutEntry::Kind::default_;
        }
        if (!source) return std::string("an entry of a layout has no source");
        out.push_back(std::move(e));
    }
    return out;
}

std::variant<std::string, std::string> PlaceOf(const LayoutEntry& e, const std::string& path) {
    using R = std::variant<std::string, std::string>;
    switch (e.kind) {
    case LayoutEntry::Kind::default_: return R(std::in_place_index<0>, path);
    case LayoutEntry::Kind::as: {
        std::string base = e.source.text;
        while (base.ends_with('/')) base.pop_back();
        if (path == base) return R(std::in_place_index<0>, e.dest);
        return R(std::in_place_index<0>, below(e.dest, path.substr(base.size() + (base.empty() ? 0 : 1))));
    }
    case LayoutEntry::Kind::under: break;
    }
    const auto ps = parts(path);
    if (e.strip < 0) return R(std::in_place_index<0>, below(e.dest, ps.empty() ? std::string() : ps.back()));
    if (ps.size() <= static_cast<std::size_t>(e.strip)) {
        return R(std::in_place_index<1>, std::format("the file {} has {} part{}, and strip = {} leaves none of its path", path, ps.size(), ps.size() == 1 ? "" : "s", e.strip));
    }
    return R(std::in_place_index<0>, below(e.dest, joined(ps, static_cast<std::size_t>(e.strip))));
}

std::string SourcePlace(const LayoutEntry& pe) {
    const LayoutEntry e = asDirEntry(pe);
    auto asDir = [](std::string p) { return p.empty() || p == "." ? std::string() : p + "/"; };
    switch (e.kind) {
    case LayoutEntry::Kind::default_: return e.source.text;
    case LayoutEntry::Kind::as: return isDir(e.source) ? asDir(e.dest) : e.dest;
    case LayoutEntry::Kind::under: break;
    }
    const auto ps = parts(e.source.text);
    if (!isDir(e.source)) {
        if (auto p = KnownFilePlace(e)) return *p;
        return asDir(e.dest);
    }
    // A directory's files are below the directory of its path without its
    // first strip parts, or below dest itself when the strip takes more
    // parts than it has (or "all").
    if (e.strip < 0 || ps.size() <= static_cast<std::size_t>(e.strip)) return asDir(e.dest);
    return asDir(below(e.dest, joined(ps, static_cast<std::size_t>(e.strip))));
}

std::optional<std::string> KnownFilePlace(const LayoutEntry& e) {
    if (e.pattern || isDir(e.source)) return std::nullopt;
    auto p = PlaceOf(e, e.source.text);
    if (p.index() != 0) return std::nullopt;
    return std::get<0>(p);
}

std::string SourceText(const LayoutEntry& e) { return e.source.text.empty() ? std::string(".") : e.source.text; }

bool IsLayout(const Value& v) { return v.kind == Value::Kind::list && v.producer == LayoutMark; }

int NameStrip(const std::string& text) {
    const auto n = parts(text).size();
    return n == 0 ? 0 : static_cast<int>(n - 1);
}

std::string PlaceText(const Value& path) {
    LayoutEntry e = EntryOf(path);
    if (e.kind == LayoutEntry::Kind::default_) {
        // A plain path: at its name at the root (DSL-039 rule 2).
        e.kind = LayoutEntry::Kind::under;
        e.dest = ".";
        e.strip = NameStrip(e.source.text);
    }
    std::string p = SourcePlace(e);
    while (p.ends_with('/')) p.pop_back();
    return p.empty() ? std::string(".") : p;
}

}  // namespace jolt::dsl

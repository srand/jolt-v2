#include "dsl/value.hpp"

#include <format>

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

}  // namespace jolt::dsl

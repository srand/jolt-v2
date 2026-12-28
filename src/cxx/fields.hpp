// What the primitives' files share: the declaration of a kind's fields and
// their types, access to the fields a rule's job sets, and the arguments of
// a command, built from text, paths and placeholders.
//
// The names are short because each primitive's field list and command is
// made of them; a file takes them with using namespace jolt::rulefields.
#pragma once

#include "cxx/primitives.hpp"

#include <concepts>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jolt::rulefields {

// ---- the types of fields.
inline dsl::ValueType str() { return dsl::ValueType::Of(dsl::ValueType::Kind::string); }
inline dsl::ValueType boolean() { return dsl::ValueType::Of(dsl::ValueType::Kind::boolean); }
inline dsl::ValueType integer() { return dsl::ValueType::Of(dsl::ValueType::Kind::integer); }
inline dsl::ValueType path() { return dsl::ValueType::Of(dsl::ValueType::Kind::path); }
inline dsl::ValueType strings() { return dsl::ValueType::ListOf(str()); }
inline dsl::ValueType paths() { return dsl::ValueType::ListOf(path()); }

// ---- a field: its name and type, then the values it allows or whether it
// is required. The flags are deduced, so that {} or {"a", "b"} is always the
// allowed values and never a flag.
inline cxx::FieldDecl field(std::string name, dsl::ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    cxx::FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}
inline cxx::FieldDecl field(std::string name, dsl::ValueType type, std::same_as<bool> auto required, std::vector<std::string> allowed = {}) {
    return field(std::move(name), std::move(type), std::move(allowed), required);
}
// One that names a directory (FieldDecl::directory).
inline cxx::FieldDecl field(std::string name, dsl::ValueType type, std::same_as<bool> auto required, std::same_as<bool> auto directory) {
    cxx::FieldDecl d = field(std::move(name), std::move(type), std::vector<std::string>(), required);
    d.directory = directory;
    return d;
}
// The project's directory, of rule.cmake, rule.meson and rule.autotools.
inline cxx::FieldDecl srcdirField() { return field("srcdir", path(), true, true); }

// ---- the fields a job sets, each a value of its declared type.
inline const dsl::Value* get(const cxx::FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
inline std::string getString(const cxx::FieldValues& f, const std::string& name, std::string fallback = {}) {
    const dsl::Value* v = get(f, name);
    return v && !v->IsNone() ? v->Plain() : fallback;
}
inline bool getBool(const cxx::FieldValues& f, const std::string& name) {
    const dsl::Value* v = get(f, name);
    return v && v->b;
}
// A list's values; a single value is a list of it.
inline std::vector<dsl::Value> getList(const cxx::FieldValues& f, const std::string& name) {
    const dsl::Value* v = get(f, name);
    if (!v || v->IsNone()) return {};
    if (v->kind != dsl::Value::Kind::list) return {*v};
    return {v->items.begin(), v->items.end()};
}
// A path, or the only one of a list.
inline std::optional<dsl::Value> getPath(const cxx::FieldValues& f, const std::string& name) {
    const dsl::Value* v = get(f, name);
    if (!v) return std::nullopt;
    if (v->kind == dsl::Value::Kind::list) return v->items.size() == 1 ? std::optional(v->items.front()) : std::nullopt;
    return *v;
}

// The task of the job that generates a path, <task>[:params][@config]/<job>.
inline std::string producerTask(const std::string& producer) {
    std::string inst = producer.substr(0, producer.rfind('/'));
    return inst.substr(0, inst.find_first_of(":@"));
}

// ---- a command's arguments.
inline dsl::Value text(std::string s) { return dsl::Value::String(std::move(s)); }
// prefix followed by a path, as -I<dir>.
inline dsl::Value withPath(std::string prefix, const dsl::Value& p) {
    dsl::Value v = text(std::move(prefix));
    v.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, p.text, p.producer});
    return v;
}
// prefix followed by ${name}.
inline dsl::Value withPlaceholder(std::string prefix, std::string name) {
    dsl::Value v = text(std::move(prefix));
    v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, std::move(name)});
    return v;
}
inline dsl::Value placeholder(std::string name) { return withPlaceholder("", std::move(name)); }

// An argument built from text, placeholders and paths.
struct arg {
    dsl::Value v = dsl::Value::String("");
    arg& text(std::string s) {
        if (!s.empty()) v.segments.push_back(dsl::Segment{dsl::Segment::Kind::text, std::move(s)});
        return *this;
    }
    arg& placeholder(std::string name) {
        v.segments.push_back(dsl::Segment{dsl::Segment::Kind::placeholder, std::move(name)});
        return *this;
    }
    arg& path(const dsl::Value& p) {
        v.segments.push_back(dsl::Segment{dsl::Segment::Kind::path, p.text, p.producer});
        return *this;
    }
};

// Each line of a text, an argument of its own.
inline std::vector<dsl::Value> linesOf(std::string_view s) {
    std::vector<dsl::Value> out;
    for (std::size_t at = 0; at < s.size();) {
        std::size_t nl = s.find('\n', at);
        if (nl == std::string_view::npos) nl = s.size();
        out.push_back(text(std::string(s.substr(at, nl - at))));
        at = nl + 1;
    }
    return out;
}

}  // namespace jolt::rulefields

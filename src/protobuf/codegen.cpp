#include "protobuf/codegen.hpp"
#include "files/paths.hpp"

#include <gopp/path/filepath.hpp>

#include <format>
#include <set>

namespace jolt::codegen {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

FieldDecl Field(std::string name, ValueType type, bool required, std::vector<std::string> allowed) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.allowed = std::move(allowed);
    return d;
}

const Value* Get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}

std::vector<Value> GetList(const FieldValues& f, const std::string& name) {
    const Value* v = Get(f, name);
    if (!v) return {};
    return v->items;
}

bool GetBool(const FieldValues& f, const std::string& name) {
    const Value* v = Get(f, name);
    return v && v->b;
}

Value Text(std::string s) { return Value::String(std::move(s)); }

Value WithPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}

Value WithProgram(std::string prefix, const Value& program) {
    Value v = Value::String(std::move(prefix));
    for (const auto& s : program.segments) v.segments.push_back(s);
    return v;
}

Value WithOut(std::string prefix, const std::string& dir) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
    if (!dir.empty()) v.segments.push_back(Segment{Segment::Kind::text, "/" + dir});
    return v;
}

std::string DirText(const Value& p) {
    std::string t = p.text == "." ? std::string() : p.text;
    while (t.ends_with("/")) t.pop_back();
    return t;
}

std::vector<Value> IncludeDirs(const FieldValues& f, const std::string& dirs, const std::string& files) {
    std::vector<Value> out;
    std::set<std::pair<std::string, std::string>> seen;
    auto add = [&](Value p) {
        p.text = DirText(p);
        if (seen.insert({p.producer, p.text}).second) out.push_back(std::move(p));
    };
    for (const auto& p : GetList(f, dirs)) add(p);
    if (out.empty()) {
        for (const auto& p : GetList(f, files)) {
            Value d = p;
            d.text = p.text.find('/') == std::string::npos ? std::string() : filepath::Dir(p.text).str();
            add(std::move(d));
        }
    }
    return out;
}

void AddInputs(std::vector<Value>& inputs, const std::vector<Value>& files, const std::vector<Value>& dep_files, const std::vector<Value>& dirs,
               const std::string& ext, const cxx::Context& ctx) {
    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& in : inputs) seen.insert({in.producer, in.text});
    auto input = [&](const Value& p) {
        if (seen.insert({p.producer, p.text}).second) inputs.push_back(p);
    };
    for (const auto& p : files) input(p);
    for (const auto& p : dep_files) input(p);
    // Of the files below the directories, only those in the task's
    // directory: a directory outside it, such as "..", reaches only the
    // files of the dependencies' artifacts, which dep_files names
    // (PROTO-001 rule 3, FLATBUF-001 rule 3).
    std::string own = ctx.task_dir == "." ? std::string() : ctx.task_dir;
    while (own.ends_with("/")) own.pop_back();
    auto inTask = [&](const std::string& file) { return own.empty() || file.starts_with(own + "/"); };
    for (const auto& dir : dirs) {
        if (!dir.producer.empty()) {
            // A directory of a job's output; "" is the whole output, as the
            // dir of a file at its top (DSL-002).
            Value d = dir;
            if (!d.text.empty()) d.text += "/";
            input(d);
            continue;
        }
        if (!ctx.files_below) continue;
        for (const auto& file : ctx.files_below(dir.text.empty() ? std::string(".") : dir.text)) {
            if (file.ends_with(ext) && inTask(file)) input(Value::Path(file));
        }
    }
}

std::variant<std::string, std::string> GoPackage(const FieldValues& f, const std::string& task_dir, const std::string& kind) {
    using R = std::variant<std::string, std::string>;
    const Value* p = Get(f, "package");
    if (!p) return R(std::in_place_index<1>, std::format("a {} job for Go needs the field \"package\"", kind));
    if (!p->producer.empty()) return R(std::in_place_index<1>, std::string("the package is a directory of the workspace, not a generated one"));
    std::string pkg = DirText(*p);
    // The module's directory, with the field module (PROTO-002), else the
    // task's recipe directory.
    const Value* m = Get(f, "module");
    if (m && !m->producer.empty()) return R(std::in_place_index<1>, std::string("the module is a directory of the workspace, not a generated one"));
    std::string base = m ? DirText(*m) : (task_dir == "." ? std::string() : task_dir);
    if (base.empty()) return R(std::in_place_index<0>, pkg);
    if (pkg == base) return R(std::in_place_index<0>, std::string());
    if (!pkg.starts_with(base + "/")) {
        if (m) return R(std::in_place_index<1>, std::format("the package \"{}\" isn't the module \"{}\" or a directory below it", pkg.empty() ? "." : pkg, base));
        return R(std::in_place_index<1>, std::format("the package \"{}\" isn't a directory below the task's directory \"{}\"", pkg, base));
    }
    return R(std::in_place_index<0>, pkg.substr(base.size() + 1));
}

namespace {

bool identChar(char c) { return IdentStart(c) || (c >= '0' && c <= '9'); }

}  // namespace

bool IdentStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

std::vector<std::string> Words(const std::string& s) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k < s.size()) {
        char c = s[k];
        if (c == '/' && k + 1 < s.size() && s[k + 1] == '/') {
            std::size_t nl = s.find('\n', k);
            k = nl == std::string::npos ? s.size() : nl + 1;
            continue;
        }
        if (c == '/' && k + 1 < s.size() && s[k + 1] == '*') {
            std::size_t end = s.find("*/", k + 2);
            k = end == std::string::npos ? s.size() : end + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            ++k;
            while (k < s.size() && s[k] != c) k += s[k] == '\\' ? 2 : 1;
            ++k;
            out.emplace_back();
            continue;
        }
        if (IdentStart(c)) {
            std::size_t start = k;
            while (k < s.size() && identChar(s[k])) ++k;
            out.push_back(s.substr(start, k - start));
            continue;
        }
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') out.emplace_back(1, c);
        ++k;
    }
    return out;
}

}  // namespace jolt::codegen

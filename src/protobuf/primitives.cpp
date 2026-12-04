#include "protobuf/primitives.hpp"

#include <gopp/path/filepath.hpp>

#include <format>
#include <set>

namespace jolt::protobuf {

namespace filepath = gopp::filepath;
using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, bool required = false, std::vector<std::string> allowed = {}) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.allowed = std::move(allowed);
    return d;
}

const std::vector<FieldDecl> fields = [] {
    auto str = ValueType::Of(ValueType::Kind::string);
    auto paths = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));
    return std::vector<FieldDecl>{
        field("language", str, true, {"cpp", "go", "rust"}),
        field("protos", paths, true),
        field("import_paths", paths),
        field("dep_protos", paths),
        field("grpc", ValueType::Of(ValueType::Kind::boolean)),
        field("protoc", str, true),
        field("plugin", str),
        field("grpc_plugin", str),
        field("package", ValueType::Of(ValueType::Kind::path)),
    };
}();

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v ? v->items : std::vector<Value>{};
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}

Value text(std::string s) { return Value::String(std::move(s)); }
// prefix followed by a path, as -I<dir>.
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}
// prefix followed by a program's placeholder, as --plugin=protoc-gen-go=${...}.
Value withProgram(std::string prefix, const Value& program) {
    Value v = Value::String(std::move(prefix));
    for (const auto& s : program.segments) v.segments.push_back(s);
    return v;
}
Value withOut(std::string prefix, const std::string& dir) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, "out"});
    if (!dir.empty()) v.segments.push_back(Segment{Segment::Kind::text, "/" + dir});
    return v;
}

// A path without its trailing "/": a directory output names its directory.
std::string dirText(const Value& p) {
    std::string t = p.text == "." ? std::string() : p.text;
    while (t.ends_with("/")) t.pop_back();
    return t;
}

std::string stem(const std::string& virt) { return virt.ends_with(".proto") ? virt.substr(0, virt.size() - 6) : virt; }

// The import paths a job runs protoc with: its own, else the directories
// of its protos, each once.
std::vector<Value> importPaths(const FieldValues& f) {
    std::vector<Value> out;
    std::set<std::pair<std::string, std::string>> seen;
    auto add = [&](Value p) {
        p.text = dirText(p);
        if (seen.insert({p.producer, p.text}).second) out.push_back(std::move(p));
    };
    for (const auto& p : getList(f, "import_paths")) add(p);
    if (out.empty()) {
        for (const auto& p : getList(f, "protos")) {
            Value d = p;
            d.text = p.text.find('/') == std::string::npos ? std::string() : filepath::Dir(p.text).str();
            add(std::move(d));
        }
    }
    return out;
}

// The Go package's directory below the module: package relative to the
// task's recipe directory, which holds go.mod by default (GO-001), or an
// error.
std::variant<std::string, std::string> goPackage(const FieldValues& f, const std::string& task_dir) {
    using R = std::variant<std::string, std::string>;
    const Value* p = get(f, "package");
    if (!p) return R(std::in_place_index<1>, std::string("a protobuf.generate job for Go needs the field \"package\""));
    if (!p->producer.empty()) return R(std::in_place_index<1>, std::string("the package is a directory of the workspace, not a generated one"));
    std::string pkg = dirText(*p);
    std::string base = task_dir == "." ? std::string() : task_dir;
    if (base.empty()) return R(std::in_place_index<0>, pkg);
    if (pkg == base) return R(std::in_place_index<0>, std::string());
    if (!pkg.starts_with(base + "/")) {
        return R(std::in_place_index<1>, std::format("the package \"{}\" isn't a directory below the task's directory \"{}\"", pkg, base));
    }
    return R(std::in_place_index<0>, pkg.substr(base.size() + 1));
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "protobuf.generate"; }

const std::vector<FieldDecl>& Fields() { return fields; }

std::optional<std::string> VirtualPath(const Value& proto, const std::vector<Value>& import_paths) {
    for (const auto& ip : import_paths) {
        if (ip.producer != proto.producer) continue;
        std::string dir = dirText(ip);
        if (dir.empty()) return proto.text;
        if (proto.text.size() > dir.size() + 1 && proto.text.starts_with(dir + "/")) return proto.text.substr(dir.size() + 1);
    }
    return std::nullopt;
}

std::string Failure(const FieldValues& f, int exit_code, const std::string& output) {
    // The files protoc may name, by the paths it names them by.
    const auto ips = importPaths(f);
    std::vector<std::pair<std::string, std::string>> names;  // virtual path, workspace path
    auto add = [&](const Value& p) {
        if (!p.producer.empty()) return;
        if (auto v = VirtualPath(p, ips); v && *v != p.text) names.emplace_back(*v, p.text);
    };
    for (const auto& p : getList(f, "protos")) add(p);
    for (const auto& p : getList(f, "dep_protos")) add(p);
    std::string messages;
    std::size_t k = 0;
    while (k < output.size()) {
        std::size_t nl = output.find('\n', k);
        std::string line = output.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? output.size() : nl + 1;
        if (line.empty()) continue;
        for (const auto& [virt, ws] : names) {
            if (line.starts_with(virt + ":")) {
                line = ws + line.substr(virt.size());
                break;
            }
        }
        messages += (messages.empty() ? "" : "\n") + line;
    }
    if (messages.empty()) return std::format("protoc exited with code {}", exit_code);
    return std::format("protoc exited with code {}:\n{}", exit_code, messages);
}

std::optional<FieldError> Check(const FieldValues& f, const std::string& task, const std::string& task_dir,
                                const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    const auto protos = getList(f, "protos");
    if (protos.empty()) {
        return FieldError{"protos", std::format("the task \"{}\" sets {} to an empty list: protoc needs at least one .proto file", task, n("protos"))};
    }
    const auto ips = importPaths(f);
    for (const auto& p : protos) {
        if (VirtualPath(p, ips)) continue;
        std::string dirs;
        for (const auto& ip : ips) dirs += (dirs.empty() ? "" : ", ") + std::format("\"{}\"", ip.text.empty() ? std::string(".") : ip.text);
        return FieldError{get(f, "import_paths") ? "import_paths" : "protos",
                          std::format("the task \"{}\": the .proto file \"{}\" isn't below any of the import paths {} of {}", task, p.text, dirs,
                                      n("import_paths"))};
    }
    if (const Value* l = get(f, "language"); l && l->Plain() == "go") {
        auto pkg = goPackage(f, task_dir);
        if (auto* e = std::get_if<1>(&pkg)) return FieldError{"package", std::format("the task \"{}\": {} ({})", task, *e, n("package"))};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const FieldValues& f, const Context& ctx) {
    if (auto e = Check(f, ctx.task_name, ctx.task_dir)) return e->message;
    const std::string language = get(f, "language")->Plain();
    const bool grpc = getBool(f, "grpc");
    const auto protos = getList(f, "protos");
    const auto ips = importPaths(f);
    Command c;

    // Its inputs: its .proto files, those of its dependencies' proto
    // artifacts, and those below its import paths, which it may import
    // (PROTO-001 rule 3); each once.
    std::set<std::pair<std::string, std::string>> seen;
    auto input = [&](const Value& p) {
        if (seen.insert({p.producer, p.text}).second) c.inputs.push_back(p);
    };
    for (const auto& p : protos) input(p);
    for (const auto& p : getList(f, "dep_protos")) input(p);
    for (const auto& ip : ips) {
        if (!ip.producer.empty()) {
            Value d = ip;
            d.text += "/";
            input(d);
            continue;
        }
        if (!ctx.files_below) continue;
        for (const auto& file : ctx.files_below(ip.text.empty() ? std::string(".") : ip.text)) {
            if (file.ends_with(".proto")) input(Value::Path(file));
        }
    }

    // Where protoc writes: cpp/ for C++, rust/ for Rust, its package below
    // the module for Go.
    std::string outDir;
    if (language == "cpp" || language == "rust") {
        outDir = language;
    } else {
        auto pkg = goPackage(f, ctx.task_dir);
        if (auto* e = std::get_if<1>(&pkg)) return *e;
        outDir = std::get<0>(pkg);
    }

    c.run.push_back(*get(f, "protoc"));
    for (const auto& ip : ips) c.run.push_back(withPath("-I", ip));
    if (language == "cpp") {
        c.outputs.push_back("cpp/");
        c.run.push_back(withOut("--cpp_out=", outDir));
        if (grpc) {
            const Value* plugin = get(f, "grpc_plugin");
            if (!plugin) return std::string("a protobuf.generate job with grpc needs the field \"grpc_plugin\"");
            c.run.push_back(withProgram("--plugin=protoc-gen-grpc=", *plugin));
            c.run.push_back(withOut("--grpc_out=", outDir));
        }
    } else if (language == "rust") {
        // One file per protobuf package, named by prost after the package
        // (api.rs, foo.bar.rs), all in rust/ (PROTO-003): which ones depends
        // on the packages the .proto files declare, so the directory is the
        // output.
        const Value* plugin = get(f, "plugin");
        if (!plugin) return std::string("a protobuf.generate job for Rust needs the field \"plugin\"");
        c.outputs.push_back("rust/");
        c.run.push_back(withProgram("--plugin=protoc-gen-prost=", *plugin));
        c.run.push_back(withOut("--prost_out=", outDir));
        c.run.push_back(text("--prost_opt=flat_output_dir"));
        if (grpc) {
            const Value* gp = get(f, "grpc_plugin");
            if (!gp) return std::string("a protobuf.generate job with grpc needs the field \"grpc_plugin\"");
            c.run.push_back(withProgram("--plugin=protoc-gen-tonic=", *gp));
            c.run.push_back(withOut("--tonic_out=", outDir));
            c.run.push_back(text("--tonic_opt=flat_output_dir"));
        }
    } else {
        const Value* plugin = get(f, "plugin");
        if (!plugin) return std::string("a protobuf.generate job for Go needs the field \"plugin\"");
        c.run.push_back(withProgram("--plugin=protoc-gen-go=", *plugin));
        c.run.push_back(withOut("--go_out=", outDir));
        c.run.push_back(text("--go_opt=paths=source_relative"));
        if (grpc) {
            const Value* gp = get(f, "grpc_plugin");
            if (!gp) return std::string("a protobuf.generate job with grpc needs the field \"grpc_plugin\"");
            c.run.push_back(withProgram("--plugin=protoc-gen-go-grpc=", *gp));
            c.run.push_back(withOut("--go-grpc_out=", outDir));
            c.run.push_back(text("--go-grpc_opt=paths=source_relative"));
        }
    }
    auto under = [&](const std::string& rel) { return outDir.empty() ? rel : outDir + "/" + rel; };
    for (const auto& p : protos) {
        const std::string s = stem(*VirtualPath(p, ips));
        if (language == "cpp") {
            c.outputs.push_back(under(s + ".pb.cc"));
            c.outputs.push_back(under(s + ".pb.h"));
            if (grpc) {
                c.outputs.push_back(under(s + ".grpc.pb.cc"));
                c.outputs.push_back(under(s + ".grpc.pb.h"));
            }
        } else if (language == "go") {
            c.outputs.push_back(under(s + ".pb.go"));
            if (grpc) c.outputs.push_back(under(s + "_grpc.pb.go"));
        }
        c.run.push_back(withPath("", p));
    }
    return c;
}

}  // namespace jolt::protobuf

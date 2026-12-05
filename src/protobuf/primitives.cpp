#include "protobuf/primitives.hpp"

#include "protobuf/codegen.hpp"

#include <format>

namespace jolt::protobuf {

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Value;
using dsl::ValueType;

namespace {

using codegen::DirText;
using codegen::Field;

const Value* get(const FieldValues& f, const std::string& name) { return codegen::Get(f, name); }
std::vector<Value> getList(const FieldValues& f, const std::string& name) { return codegen::GetList(f, name); }
bool getBool(const FieldValues& f, const std::string& name) { return codegen::GetBool(f, name); }
Value text(std::string s) { return codegen::Text(std::move(s)); }
Value withPath(std::string prefix, const Value& p) { return codegen::WithPath(std::move(prefix), p); }
Value withProgram(std::string prefix, const Value& program) { return codegen::WithProgram(std::move(prefix), program); }
Value withOut(std::string prefix, const std::string& dir) { return codegen::WithOut(std::move(prefix), dir); }

const std::vector<FieldDecl> fields = [] {
    auto str = ValueType::Of(ValueType::Kind::string);
    auto paths = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));
    return std::vector<FieldDecl>{
        Field("language", str, true, {"cpp", "go", "rust"}),
        Field("protos", paths, true),
        Field("import_paths", paths),
        Field("dep_protos", paths),
        Field("grpc", ValueType::Of(ValueType::Kind::boolean)),
        Field("protoc", str, true),
        Field("plugin", str),
        Field("grpc_plugin", str),
        Field("module", ValueType::Of(ValueType::Kind::path)),
        Field("package", ValueType::Of(ValueType::Kind::path)),
    };
}();

std::string stem(const std::string& virt) { return virt.ends_with(".proto") ? virt.substr(0, virt.size() - 6) : virt; }

// The import paths a job runs protoc with: its own, else the directories
// of its protos, each once.
std::vector<Value> importPaths(const FieldValues& f) { return codegen::IncludeDirs(f, "import_paths", "protos"); }

// The Go package's directory below the module: package relative to module
// (PROTO-002), or without that field to the task's recipe directory, or an
// error.
std::variant<std::string, std::string> goPackage(const FieldValues& f, const std::string& task_dir) {
    return codegen::GoPackage(f, task_dir, "protobuf.generate");
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "protobuf.generate"; }

const std::vector<FieldDecl>& Fields() { return fields; }

std::optional<std::string> VirtualPath(const Value& proto, const std::vector<Value>& import_paths) {
    for (const auto& ip : import_paths) {
        if (ip.producer != proto.producer) continue;
        std::string dir = DirText(ip);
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
    const Value* l = get(f, "language");
    const std::string language = l ? l->Plain() : std::string();
    // With grpc, the service declarations of each .proto file are read when
    // the task is evaluated, to know the gRPC files the plugin writes for
    // it: a .proto file a job produces can't be read then (PROTO-001 rule
    // 4, PROTO-002 rule 2). Rust's are a directory, whatever they are.
    if (getBool(f, "grpc") && (language == "cpp" || language == "go")) {
        for (const auto& p : protos) {
            if (p.producer.empty()) continue;
            return FieldError{"grpc", std::format("the task \"{}\" sets {} = true, but the .proto file \"{}\" is a file a job produces: with grpc, "
                                                  "Jolt reads the service declarations of each .proto file when the task is evaluated, to know the "
                                                  "gRPC files the plugin writes for it; give grpc a .proto file of the workspace",
                                                  task, n("grpc"), p.text)};
        }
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
    if (language == "go") {
        auto pkg = goPackage(f, task_dir);
        if (auto* e = std::get_if<1>(&pkg)) return FieldError{"package", std::format("the task \"{}\": {} ({})", task, *e, n("package"))};
    }
    return std::nullopt;
}

std::vector<std::string> Services(const std::string& proto) {
    std::vector<std::string> out;
    const auto w = codegen::Words(proto);
    int depth = 0;
    for (std::size_t k = 0; k < w.size(); ++k) {
        if (w[k] == "{") ++depth;
        else if (w[k] == "}" && depth > 0) --depth;
        // service <name> { at the top level; not a field or an enum value
        // named service, whose next words aren't a name and "{".
        else if (depth == 0 && w[k] == "service" && k + 2 < w.size() && !w[k + 1].empty() && codegen::IdentStart(w[k + 1][0]) && w[k + 2] == "{") {
            out.push_back(w[k + 1]);
        }
    }
    return out;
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
    codegen::AddInputs(c.inputs.Own(), protos, getList(f, "dep_protos"), ips, ".proto", ctx);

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
    // Whether a .proto file declares a service, which with grpc has gRPC
    // files of its own for C++ and Go: protoc-gen-go-grpc writes none for
    // one without, and grpc_cpp_plugin's are then empty and left out of the
    // outputs (PROTO-001 rule 4, PROTO-002 rule 2). Each is a file of the
    // workspace (Check).
    auto hasService = [&](const Value& proto) {
        auto text = ctx.read_file ? ctx.read_file(proto.text) : std::nullopt;
        return text && !Services(*text).empty();
    };
    for (const auto& p : protos) {
        const std::string s = stem(*VirtualPath(p, ips));
        const bool services = grpc && language != "rust" && hasService(p);
        if (language == "cpp") {
            c.outputs.push_back(under(s + ".pb.cc"));
            c.outputs.push_back(under(s + ".pb.h"));
            if (services) {
                c.outputs.push_back(under(s + ".grpc.pb.cc"));
                c.outputs.push_back(under(s + ".grpc.pb.h"));
            }
        } else if (language == "go") {
            c.outputs.push_back(under(s + ".pb.go"));
            if (services) c.outputs.push_back(under(s + "_grpc.pb.go"));
        }
        c.run.push_back(withPath("", p));
    }
    return c;
}

}  // namespace jolt::protobuf

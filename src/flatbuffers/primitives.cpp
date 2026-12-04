#include "flatbuffers/primitives.hpp"

#include "protobuf/codegen.hpp"

#include <gopp/path/filepath.hpp>

#include <format>

namespace jolt::flatbuffers {

namespace filepath = gopp::filepath;
using codegen::Get;
using codegen::GetBool;
using codegen::GetList;
using codegen::Text;
using codegen::WithOut;
using codegen::WithPath;
using codegen::WithProgram;
using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Value;
using dsl::ValueType;

namespace {

const std::vector<FieldDecl> fields = [] {
    auto str = ValueType::Of(ValueType::Kind::string);
    auto paths = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));
    return std::vector<FieldDecl>{
        codegen::Field("language", str, true, {"cpp", "go", "rust"}),
        codegen::Field("schemas", paths, true),
        codegen::Field("include_paths", paths),
        codegen::Field("dep_schemas", paths),
        codegen::Field("grpc", ValueType::Of(ValueType::Kind::boolean)),
        codegen::Field("flags", ValueType::ListOf(str)),
        codegen::Field("flatc", str, true),
        codegen::Field("package", ValueType::Of(ValueType::Kind::path)),
        codegen::Field("module", ValueType::Of(ValueType::Kind::path)),
    };
}();

// The name flatc gives a schema's generated files: its file name without
// its extension, as monster for msg/monster.fbs.
std::string stem(const Value& schema) {
    std::string base = filepath::Base(schema.text).str();
    std::size_t dot = base.rfind('.');
    return dot == std::string::npos || dot == 0 ? base : base.substr(0, dot);
}

// The include paths a job runs flatc with: its own, else the directories of
// its schemas, each once.
std::vector<Value> includePaths(const FieldValues& f) { return codegen::IncludeDirs(f, "include_paths", "schemas"); }

bool identStart(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool identChar(char c) { return identStart(c) || (c >= '0' && c <= '9'); }

// The words of a schema's text, in order, without its comments and string
// literals; a string literal is the empty word, and "." and ";" are words
// of their own, so that a dotted name is its parts and dots.
std::vector<std::string> words(const std::string& s) {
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
        if (c == '"') {
            ++k;
            while (k < s.size() && s[k] != '"') k += s[k] == '\\' ? 2 : 1;
            ++k;
            out.emplace_back();
            continue;
        }
        if (identStart(c)) {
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

// The name of the Go package the code is generated in: the last element of
// package, or the value of --go-namespace in flags, which overrides it
// (FLATBUF-001 rule 8).
std::string goPackageName(const FieldValues& f) {
    std::string name;
    if (const Value* p = Get(f, "package")) {
        std::string dir = codegen::DirText(*p);
        if (!dir.empty()) name = filepath::Base(dir).str();
    }
    const auto flags = GetList(f, "flags");
    for (std::size_t k = 0; k < flags.size(); ++k) {
        std::string flag = flags[k].IsPlainString() ? flags[k].Plain() : std::string();
        if (flag == "--go-namespace" && k + 1 < flags.size() && flags[k + 1].IsPlainString()) {
            name = flags[k + 1].Plain();
        } else if (flag.starts_with("--go-namespace=")) {
            name = flag.substr(std::string("--go-namespace=").size());
        }
    }
    return name;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "flatbuffers.generate"; }

const std::vector<FieldDecl>& Fields() { return fields; }

std::vector<std::string> Services(const std::string& s) {
    std::vector<std::string> out;
    const auto w = words(s);
    for (std::size_t k = 0; k + 1 < w.size(); ++k) {
        if (w[k] == "rpc_service" && !w[k + 1].empty() && identStart(w[k + 1][0])) out.push_back(w[k + 1]);
    }
    return out;
}

std::optional<std::string> Namespace(const std::string& s) {
    std::optional<std::string> ns;
    const auto w = words(s);
    for (std::size_t k = 0; k < w.size(); ++k) {
        // namespace a.b.c; at the top level, not a field named namespace
        // (namespace: int), whose next word is ":".
        if (w[k] != "namespace" || (k > 0 && w[k - 1] != ";" && w[k - 1] != "}")) continue;
        std::string name;
        std::size_t j = k + 1;
        for (; j < w.size() && w[j] != ";"; ++j) name += w[j];
        if (j < w.size()) ns = name;
        k = j;
    }
    return ns;
}

std::optional<FieldError> Check(const FieldValues& f, const std::string& task, const std::string& task_dir,
                                const std::function<std::string(const std::string&)>& names,
                                const std::function<std::optional<std::string>(const std::string&)>& read_file) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    const auto schemas = GetList(f, "schemas");
    if (schemas.empty()) {
        return FieldError{"schemas", std::format("the task \"{}\" sets {} to an empty list: flatc needs at least one .fbs file", task, n("schemas"))};
    }
    const Value* l = Get(f, "language");
    const std::string language = l ? l->Plain() : std::string();
    if (language == "go") {
        auto pkg = codegen::GoPackage(f, task_dir, "flatbuffers.generate");
        if (auto* e = std::get_if<1>(&pkg)) return FieldError{"package", std::format("the task \"{}\": {} ({})", task, *e, n("package"))};
    }
    if (!GetBool(f, "grpc") || (language != "cpp" && language != "go")) return std::nullopt;
    // With grpc, the rpc_service declarations of each schema are read when
    // the task is evaluated, to know the files flatc writes for it: a
    // schema a job produces can't be read then (FLATBUF-001 rule 6).
    for (const auto& s : schemas) {
        if (s.producer.empty()) continue;
        return FieldError{"grpc", std::format("the task \"{}\" sets {} = true, but the schema \"{}\" is a file a job produces: with grpc, Jolt reads "
                                              "the rpc_service declarations of each schema when the task is evaluated, to know the gRPC files flatc "
                                              "writes for it; give grpc a schema of the workspace",
                                              task, n("grpc"), s.text)};
    }
    // flatc names the Go package of the gRPC code after the last element of
    // the schema's namespace, which must so be the package's name: the one
    // --go-namespace in flags gives, else the last element of package. Only
    // a schema that declares an rpc_service has gRPC code (FLATBUF-001
    // rule 8).
    if (language != "go" || !read_file) return std::nullopt;
    const std::string name = goPackageName(f);
    for (const auto& s : schemas) {
        auto text = read_file(s.text);
        if (!text) continue;  // a missing schema fails flatc
        if (Services(*text).empty()) continue;
        const std::string ns = Namespace(*text).value_or("");
        const std::string last = ns.substr(ns.rfind('.') == std::string::npos ? 0 : ns.rfind('.') + 1);
        if (last == name) continue;
        std::string has = ns.empty() ? std::string("declares no namespace")
                                     : std::format("has the namespace \"{}\", whose last element isn't the Go package's name", ns);
        return FieldError{"package", std::format("the task \"{}\" sets {} = true, and the schema \"{}\" {}: the generated Go is in the package "
                                                 "\"{}\" ({}), and flatc names the package of the gRPC code after the last element of the "
                                                 "schema's namespace, which must so be \"{}\"",
                                                 task, n("grpc"), s.text, has, name, n("package"), name)};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const FieldValues& f, const Context& ctx) {
    if (auto e = Check(f, ctx.task_name, ctx.task_dir, {}, ctx.read_file)) return e->message;
    const std::string language = Get(f, "language")->Plain();
    const bool grpc = GetBool(f, "grpc");
    const auto schemas = GetList(f, "schemas");
    const auto ips = includePaths(f);
    Command c;

    // Its inputs: its schemas, those of its dependencies' flatbuffers
    // artifacts, and those below its include paths, which they may include
    // (FLATBUF-001 rules 3, 7).
    codegen::AddInputs(c.inputs, schemas, GetList(f, "dep_schemas"), ips, ".fbs", ctx);

    // The services of each schema, which with grpc have files of their own
    // for C++ and Go: flatc writes none for a schema without one. Each is a
    // schema of the workspace (Check).
    auto services = [&](const Value& schema) {
        auto text = ctx.read_file ? ctx.read_file(schema.text) : std::nullopt;
        return text ? Services(*text) : std::vector<std::string>{};
    };

    // Where flatc writes: cpp/ for C++, rust/ for Rust, its package below
    // the module for Go.
    std::string outDir;
    std::string goName;
    if (language == "cpp" || language == "rust") {
        outDir = language;
    } else {
        auto pkg = codegen::GoPackage(f, ctx.task_dir, "flatbuffers.generate");
        if (auto* e = std::get_if<1>(&pkg)) return *e;
        outDir = std::get<0>(pkg);
        // The Go package's name: the last element of its directory, as Go
        // packages are named.
        std::string dir = codegen::DirText(*Get(f, "package"));
        if (!dir.empty()) goName = filepath::Base(dir).str();
    }
    auto under = [&](const std::string& rel) { return outDir.empty() ? rel : outDir + "/" + rel; };

    c.run.push_back(*Get(f, "flatc"));
    c.run.push_back(Text("--" + language));
    if (grpc) c.run.push_back(Text("--grpc"));
    if (language == "go") {
        // One file per schema, <name>_generated.go, in the package named
        // after the last element of package, rather than a file per type in
        // a directory per namespace (FLATBUF-001 rule 8); --go-namespace in
        // flags, which come after, overrides the name.
        c.run.push_back(Text("--gen-onefile"));
        if (!goName.empty()) {
            c.run.push_back(Text("--go-namespace"));
            c.run.push_back(Text(goName));
        }
    }
    c.run.push_back(Text("-o"));
    c.run.push_back(WithOut("", outDir));
    for (const auto& ip : ips) {
        c.run.push_back(Text("-I"));
        c.run.push_back(WithPath("", ip));
    }
    for (const auto& flag : GetList(f, "flags")) c.run.push_back(flag);

    if (language == "cpp") c.outputs.push_back("cpp/");
    if (language == "rust") c.outputs.push_back("rust/");
    for (const auto& schema : schemas) {
        const std::string s = stem(schema);
        std::vector<std::string> svcs;
        if (grpc && language != "rust") svcs = services(schema);
        if (language == "cpp") {
            c.outputs.push_back(under(s + "_generated.h"));
            if (!svcs.empty()) {
                c.outputs.push_back(under(s + ".grpc.fb.cc"));
                c.outputs.push_back(under(s + ".grpc.fb.h"));
            }
        } else if (language == "go") {
            c.outputs.push_back(under(s + "_generated.go"));
            for (const auto& svc : svcs) c.outputs.push_back(under(svc + "_grpc.go"));
        }
        c.run.push_back(WithPath("", schema));
    }
    return c;
}

std::string Failure(const FieldValues& f, int exit_code, const std::string& output, const std::string& root) {
    // The workspace files flatc may name, by their absolute paths.
    std::vector<std::string> known;
    for (const char* list : {"schemas", "dep_schemas"}) {
        for (const auto& p : GetList(f, list)) {
            if (p.producer.empty() && !p.text.empty()) known.push_back(p.text);
        }
    }
    std::string prefix = root;
    while (prefix.ends_with("/")) prefix.pop_back();
    prefix += "/";
    std::string messages;
    std::size_t k = 0;
    while (k < output.size()) {
        std::size_t nl = output.find('\n', k);
        std::string line = output.substr(k, nl == std::string::npos ? std::string::npos : nl - k);
        k = nl == std::string::npos ? output.size() : nl + 1;
        if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
        // The workspace root, as flatc names files below it.
        if (prefix != "/") {
            for (std::size_t at = line.find(prefix); at != std::string::npos; at = line.find(prefix, at)) {
                if (at > 0 && line[at - 1] != ' ' && line[at - 1] != '\t' && line[at - 1] != '\'' && line[at - 1] != '"') {
                    at += prefix.size();
                    continue;
                }
                line.erase(at, prefix.size());
            }
        }
        // A schema by another absolute path that ends in its workspace path,
        // as when the root is reached through a symbolic link.
        for (const auto& ws : known) {
            std::size_t at = line.find("/" + ws + ":");
            if (at == std::string::npos) continue;
            std::size_t start = line.rfind(' ', at);
            start = start == std::string::npos ? 0 : start + 1;
            if (line[start] != '/') continue;
            line.replace(start, at + 1 - start, "");
        }
        messages += (messages.empty() ? "" : "\n") + line;
    }
    if (messages.empty()) return std::format("flatc exited with code {}", exit_code);
    return std::format("flatc exited with code {}:\n{}", exit_code, messages);
}

}  // namespace jolt::flatbuffers

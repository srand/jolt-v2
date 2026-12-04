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

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "flatbuffers.generate"; }

const std::vector<FieldDecl>& Fields() { return fields; }

std::vector<std::string> Services(const std::string& s) {
    std::vector<std::string> out;
    bool afterKeyword = false;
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
            afterKeyword = false;
            continue;
        }
        if (identStart(c)) {
            std::size_t start = k;
            while (k < s.size() && identChar(s[k])) ++k;
            std::string word = s.substr(start, k - start);
            if (afterKeyword) out.push_back(word);
            afterKeyword = word == "rpc_service";
            continue;
        }
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') afterKeyword = false;
        ++k;
    }
    return out;
}

std::optional<FieldError> Check(const FieldValues& f, const std::string& task, const std::string& task_dir,
                                const std::function<std::string(const std::string&)>& names) {
    auto n = [&](const std::string& name) { return names ? names(name) : name; };
    if (GetList(f, "schemas").empty()) {
        return FieldError{"schemas", std::format("the task \"{}\" sets {} to an empty list: flatc needs at least one .fbs file", task, n("schemas"))};
    }
    if (const Value* l = Get(f, "language"); l && l->Plain() == "go") {
        auto pkg = codegen::GoPackage(f, task_dir, "flatbuffers.generate");
        if (auto* e = std::get_if<1>(&pkg)) return FieldError{"package", std::format("the task \"{}\": {} ({})", task, *e, n("package"))};
    }
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const FieldValues& f, const Context& ctx) {
    if (auto e = Check(f, ctx.task_name, ctx.task_dir)) return e->message;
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
    // for C++ and Go: flatc writes none for a schema without one.
    auto services = [&](const Value& schema) -> std::variant<std::vector<std::string>, std::string> {
        if (!schema.producer.empty()) {
            return std::format("the task \"{}\" sets grpc, but the schema \"{}\" is a generated file: Jolt reads the rpc_service declarations of "
                               "a schema of the workspace to know the gRPC files flatc writes for it",
                               ctx.task_name, schema.text);
        }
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
        // after its directory, rather than a file per type in a directory
        // per namespace.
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
        if (grpc && language != "rust") {
            auto r = services(schema);
            if (auto* e = std::get_if<std::string>(&r)) return *e;
            svcs = std::get<0>(r);
        }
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

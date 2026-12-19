#include "dotnet/primitives.hpp"
#include "dotnet/nuget.hpp"
#include "files/paths.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <set>

namespace jolt::dotnet {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, bool required = false, bool directory = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.required = required;
    d.directory = directory;
    return d;
}

const std::vector<FieldDecl> compileFields = {
    field("sources", paths()),   field("resources", paths()), field("resource_root", paths()),
    field("nuget", strings()),   field("defines", strings()), field("nullable", str()),
    field("cscopts", strings()), field("name", str()),        field("main", str()),
    field("executable", boolean()), field("references", paths()),
};

const std::vector<FieldDecl> binFields = {
    field("name", str()), field("assembly", paths()), field("pdb", paths()), field("references", paths()), field("nuget", strings()),
};

const std::vector<FieldDecl> noFields;

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}
std::string getString(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->kind != Value::Kind::none ? v->Plain() : std::string();
}
bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}
std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v || v->kind == Value::Kind::none) return {};
    if (v->kind != Value::Kind::list) return {*v};
    return {v->items.begin(), v->items.end()};
}
std::optional<Value> getPath(const FieldValues& f, const std::string& name) {
    auto l = getList(f, name);
    if (l.empty()) return std::nullopt;
    return l.front();
}

Value text(std::string s) { return Value::String(std::move(s)); }
Value withPath(std::string prefix, const Value& p, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

// The task whose job produced a path: job ids are <instance>/<rule>#<n>,
// and an instance is <task>[:<param>=<value>...]@<config>.
std::string taskOf(const Value& v, const Context& ctx) {
    if (v.producer.empty()) return ctx.task_name;
    std::string inst = v.producer.substr(0, v.producer.rfind('/'));
    return inst.substr(0, inst.find_first_of(":@"));
}

// The pathmap of the job's machine-specific directories (DOTNET-003 rule
// 2, CXX-001): csc's -pathmap:<from>=<to>,...
Value pathmap() {
    Value v = Value::String("-pathmap:");
    bool first = true;
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"}, std::pair{"tmp", "/jolt/tmp"}}) {
        if (!first) v.segments.push_back(Segment{Segment::Kind::text, ","});
        first = false;
        v.segments.push_back(Segment{Segment::Kind::placeholder, name});
        v.segments.push_back(Segment{Segment::Kind::text, std::string("=") + fixed});
    }
    return v;
}

std::variant<Command, std::string> compile(const FieldValues& f, const Context& ctx) {
    const std::vector<Value> sources = getList(f, "sources");
    if (sources.empty()) return std::format("the task \"{}\" has no sources: dotnet.sources lists the .cs files to compile", ctx.task_name);
    const std::string nullable = getString(f, "nullable");
    if (!nullable.empty() && nullable != "enable" && nullable != "disable" && nullable != "warnings" && nullable != "annotations") {
        return std::format("the task \"{}\" has dotnet.nullable \"{}\", which isn't enable, disable, warnings or annotations", ctx.task_name, nullable);
    }
    std::string name = getString(f, "name");
    if (name.empty()) name = AssemblyName(ctx.task_name);
    const bool exe = getBool(f, "executable");
    // resource_root: the task's recipe directory by default.
    std::optional<Value> root = getPath(f, "resource_root");
    const Value rootValue = root ? *root : Value::Path(ctx.task_dir.empty() ? std::string(".") : ctx.task_dir);

    Command c;
    c.outputs = {name + ".dll", name + ".pdb"};
    for (const auto& s : sources) c.inputs.push_back(s);
    std::vector<Value> args;
    args.push_back(text("-nostdlib"));
    args.push_back(text(exe ? "-target:exe" : "-target:library"));
    args.push_back(withPlaceholder("-out:", "out", "/" + name + ".dll"));
    args.push_back(text("-debug:portable"));
    args.push_back(withPlaceholder("-pdb:", "out", "/" + name + ".pdb"));
    args.push_back(text("-deterministic"));
    args.push_back(pathmap());
    for (const auto& d : getList(f, "defines")) args.push_back(text("-define:" + d.Plain()));
    if (!nullable.empty()) args.push_back(text("-nullable:" + nullable));
    if (const std::string main = getString(f, "main"); exe && !main.empty()) args.push_back(text("-main:" + main));
    // The assemblies of the dependencies' dotnet artifacts (rule 4), each once.
    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& r : getList(f, "references")) {
        if (!seen.insert({r.producer, r.text}).second) continue;
        c.inputs.push_back(r);
        args.push_back(withPath("-reference:", r));
    }
    // Each resource, named <name>.<its path below resource_root, / as .>.
    for (const auto& r : getList(f, "resources")) {
        std::string rel;
        const std::string rootText = rootValue.text == "." ? std::string() : rootValue.text;
        if (r.producer == rootValue.producer && (rootText.empty() || r.text.starts_with(rootText + "/"))) {
            rel = rootText.empty() ? r.text : r.text.substr(rootText.size() + 1);
        } else if (!r.producer.empty() && rootValue.producer.empty() && !root) {
            rel = r.text;  // a job's output, by its path in that output
        } else {
            return std::format("the task \"{}\" has the resource \"{}\", which isn't below dotnet.resource_root \"{}\"", ctx.task_name, r.text,
                               rootValue.text);
        }
        std::string resName = rel;
        std::replace(resName.begin(), resName.end(), '/', '.');
        c.inputs.push_back(r);
        args.push_back(withPath("-resource:", r, "," + name + "." + resName));
    }
    for (const auto& o : getList(f, "cscopts")) args.push_back(text(o.Plain()));
    for (const auto& s : sources) args.push_back(withPath("", s));
    c.files.emplace_back(ArgsFile, std::move(args));

    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text("csc"));
    c.run.push_back(withPlaceholder("--dotnet=", DotnetPlaceholder));
    c.run.push_back(withPlaceholder("--root=", RootPlaceholder));
    c.run.push_back(withPlaceholder("--sdk=", SdkPlaceholder));
    c.run.push_back(withPlaceholder("--tfm=", FrameworkPlaceholder));
    c.run.push_back(withPlaceholder("--packages=", PackagesPlaceholder));
    c.run.push_back(withPlaceholder("--list=", "tmp", std::string("/") + PackagesFile));
    c.run.push_back(withPlaceholder("--args=", "tmp", std::string("/") + ArgsFile));
    c.run.push_back(withPlaceholder("--tmp=", "tmp"));
    return c;
}

std::variant<Command, std::string> bin(const FieldValues& f, const Context& ctx) {
    std::string name = getString(f, "name");
    if (name.empty()) name = AssemblyName(ctx.task_name);
    auto assembly = getPath(f, "assembly");
    auto pdb = getPath(f, "pdb");
    if (!assembly || !pdb) return std::format("the task \"{}\" has no assembly for its program", ctx.task_name);
    const bool windows = ctx.target_os == "windows";
    Command c;
    c.outputs = {windows ? name + ".cmd" : name, "lib/"};
    c.inputs.push_back(*assembly);
    c.inputs.push_back(*pdb);
    c.run.push_back(withPlaceholder("", HelperPlaceholder));
    c.run.push_back(text("bin"));
    c.run.push_back(text("--name=" + name));
    c.run.push_back(withPlaceholder("--tfm=", FrameworkPlaceholder));
    c.run.push_back(text(std::string("--os=") + (windows ? "windows" : ctx.target_os)));
    c.run.push_back(withPlaceholder("--out=", "out"));
    c.run.push_back(withPlaceholder("--packages=", PackagesPlaceholder));
    c.run.push_back(withPlaceholder("--list=", "tmp", std::string("/") + PackagesFile));
    c.run.push_back(withPath("--assembly=", *assembly));
    c.run.push_back(withPath("--pdb=", *pdb));
    // The assemblies of the dependencies, in lib/<name>/ under their file
    // names (DSL-037 rule 10):
    // two tasks' with one name are an error (rule 6).
    std::map<std::string, std::string> byName;  // file name -> task
    byName[Lower(filepath::Base(assembly->text).str())] = ctx.task_name;
    std::set<std::pair<std::string, std::string>> seen;
    for (const auto& r : getList(f, "references")) {
        if (!seen.insert({r.producer, r.text}).second) continue;
        const std::string task = taskOf(r, ctx);
        const std::string file = filepath::Base(r.text).str();
        auto [it, added] = byName.emplace(Lower(file), task);
        if (!added && it->second != task) {
            return std::format("the task \"{}\" lays out the assemblies of the tasks \"{}\" and \"{}\" in lib/{}/ under one file name, {}; give one "
                               "of them another dotnet.name",
                               ctx.task_name, it->second, task, name, file);
        }
        c.inputs.push_back(r);
        c.run.push_back(withPath("--ref=" + task + "=", r));
    }
    return c;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "dotnet.compile" || kind == "dotnet.bin"; }

bool UsesToolchain(const dsl::DeclaredJob& job) { return IsPrimitive(job.kind); }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "dotnet.compile") return compileFields;
    if (kind == "dotnet.bin") return binFields;
    return noFields;
}

std::string AssemblyName(const std::string& task_name) {
    std::string n = task_name;
    std::replace(n.begin(), n.end(), '/', '.');
    return n;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx) {
    if (kind == "dotnet.compile") return compile(fields, ctx);
    if (kind == "dotnet.bin") return bin(fields, ctx);
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::string& output) {
    std::string out = output;
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    std::string head = job.kind == "dotnet.compile" ? std::format("csc exited with code {}", exit_code)
                                                    : std::format("the program's layout failed with code {}", exit_code);
    return out.empty() ? head : head + ":\n" + out;
}

std::string ResponseFile(const std::vector<std::string>& args) {
    std::string out;
    for (const auto& a : args) {
        out += '"';
        for (char c : a) {
            if (c == '"') out += "\\\"";
            else out += c;
        }
        out += "\"\n";
    }
    return out;
}

std::string RuntimeConfig(const std::string& target_framework) {
    // net8.0: Microsoft.NETCore.App 8.0.0, rolled forward to a later patch
    // or minor version as the runtime does by default.
    std::string version = target_framework.starts_with("net") ? target_framework.substr(3) : target_framework;
    return std::format(R"({{
  "runtimeOptions": {{
    "tfm": "{}",
    "framework": {{
      "name": "Microsoft.NETCore.App",
      "version": "{}.0"
    }}
  }}
}}
)",
                       target_framework, version);
}

std::string Launcher(const std::string& name, bool windows) {
    if (windows) {
        return std::format("@echo off\r\n"
                           "setlocal\r\n"
                           "if defined DOTNET_ROOT (\r\n"
                           "  \"%DOTNET_ROOT%\\dotnet.exe\" \"%~dp0..\\lib\\{0}\\{0}.dll\" %*\r\n"
                           ") else (\r\n"
                           "  dotnet \"%~dp0..\\lib\\{0}\\{0}.dll\" %*\r\n"
                           ")\r\n"
                           "exit /b %ERRORLEVEL%\r\n",
                           name);
    }
    return std::format("#!/bin/sh\n"
                       "# Runs {0}, a framework-dependent .NET program, with $DOTNET_ROOT/dotnet\n"
                       "# when DOTNET_ROOT is set, and with dotnet on PATH otherwise.\n"
                       "# Its directory without running dirname, which a job's sandbox may not\n"
                       "# allow.\n"
                       "case $0 in\n"
                       "*/*) dir=${{0%/*}} ;;\n"
                       "*) dir=. ;;\n"
                       "esac\n"
                       "if [ -n \"$DOTNET_ROOT\" ]; then\n"
                       "  exec \"$DOTNET_ROOT/dotnet\" \"$dir/../lib/{0}/{0}.dll\" \"$@\"\n"
                       "fi\n"
                       "exec dotnet \"$dir/../lib/{0}/{0}.dll\" \"$@\"\n",
                       name);
}

}  // namespace jolt::dotnet

#include "cxx/primitives.hpp"

#include "cmake/cmake.hpp"
#include "cmake/native.hpp"
#include "download/download.hpp"

#include <algorithm>
#include <filesystem>
#include <format>

namespace jolt::cxx {

namespace fs = std::filesystem;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType boolean() { return ValueType::Of(ValueType::Kind::boolean); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }
ValueType strings() { return ValueType::ListOf(str()); }
ValueType paths() { return ValueType::ListOf(path()); }

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

const std::vector<FieldDecl> compileFields = {
    field("source", path(), {}, true),
    field("language", str(), {"", "c", "c++", "asm"}),  // "": by the source's extension
    field("std", str(), {"c11", "c17", "c23", "c++17", "c++20", "c++23", "c++26"}),
    field("optimize", str(), {"none", "debug", "speed", "size"}),
    field("debug_info", boolean()),
    field("warnings", str(), {"default", "all", "error"}),
    field("pic", boolean()),
    field("visibility", str(), {"default", "hidden"}),
    field("defines", strings()),
    field("incpaths", paths()),
    field("flags", strings()),
};

const std::vector<FieldDecl> archiveFields = {
    field("objects", paths(), {}, true),
    field("name", str()),    // names the file; the task's name if empty (CXX-002)
    field("output", str()),  // lib<name>.a by default
};

const std::vector<FieldDecl> linkFields = {
    field("type", str(), {"executable", "shared"}),
    field("objects", paths(), {}, true),
    field("archives", paths()),
    field("shared_libs", paths()),
    field("runtime", paths()),  // what the shared libraries need at run time, for the linker to find
    field("libs", strings()),
    field("ldflags", strings()),
    field("debug_info", boolean()),
    field("name", str()),    // names the file; the task's name if empty (CXX-002, CXX-003)
    field("output", str()),  // <name>, or lib<name>.so for a shared library, by default
};

const std::vector<FieldDecl> noFields;

// An argument of plain text.
Value text(std::string s) { return Value::String(std::move(s)); }

// An argument made of a text prefix and a path, staged on the machine that
// runs the job.
Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}

// An argument made of a text prefix and a placeholder, then a text suffix.
Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}

std::string getString(const FieldValues& f, const std::string& name, std::string fallback = {}) {
    const Value* v = get(f, name);
    return v ? v->Plain() : fallback;
}

bool getBool(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->b;
}

std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v ? v->items : std::vector<Value>{};
}

// The object a compile writes: the source's path relative to the task's
// directory, with .o appended (.obj with msvc), so that sources with the same
// name in different directories don't collide (CXX-004). A generated
// source's path is relative to its producer's output directory.
std::string objectName(const Value& source, const Context& ctx) {
    std::string rel = source.text;
    if (source.producer.empty() && !ctx.task_dir.empty()) {
        fs::path r = fs::path(source.text).lexically_relative(ctx.task_dir);
        if (!r.empty() && *r.begin() != "..") rel = r.generic_string();
    }
    return rel + (ctx.toolchain == "msvc" ? ".obj" : ".o");
}

// The job's machine-specific directories appear in what it builds under
// fixed paths (CXX-001). The real directories stay placeholders, so the
// fingerprint doesn't change.
void prefixMaps(Command& c) {
    for (auto [name, fixed] : {std::pair{"ws", "/jolt/ws"}, std::pair{"out", "/jolt/out"}, std::pair{"deps", "/jolt/deps"},
                               std::pair{"tmp", "/jolt/tmp"}, std::pair{"home", "/jolt/home"}}) {
        c.run.push_back(withPlaceholder("-ffile-prefix-map=", name, std::string("=") + fixed));
    }
}

std::variant<Command, std::string> compile(const FieldValues& f, const Context& ctx) {
    Command c;
    const Value& source = f.at("source");
    std::string lang = getString(f, "language");
    if (lang.empty()) {
        auto l = LanguageOf(source.text);
        if (!l) return std::format("\"{}\" has no C, C++ or assembly extension; set its language", source.text);
        lang = *l;
    }
    c.language = lang;
    std::string obj = objectName(source, ctx);
    c.outputs.push_back(obj);
    c.inputs.push_back(source);
    for (const auto& h : ctx.candidate_headers) {
        if (std::find(c.inputs.begin(), c.inputs.end(), h) == c.inputs.end()) c.inputs.push_back(h);
    }

    // The driver, and the arguments for language and std (CXX-004).
    c.run.push_back(withPlaceholder("", lang == "c" || lang == "asm" ? "toolchain.cc" : "toolchain.cxx"));
    if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));  // CXX-004
    c.run.push_back(text("-x"));
    c.run.push_back(text(lang == "c" ? "c" : lang == "c++" ? "c++" : "assembler-with-cpp"));
    std::string std = getString(f, "std");
    if (!std.empty() && lang != "asm") {
        bool cxxStd = std.starts_with("c++");
        if (cxxStd != (lang == "c++")) return std::format("std = \"{}\" doesn't apply to {} source \"{}\"", std, lang, source.text);
        c.run.push_back(text("-std=" + std));
    }
    // Then optimize, debug_info, warnings, pic and visibility.
    std::string opt = getString(f, "optimize");
    if (opt == "none") c.run.push_back(text("-O0"));
    if (opt == "debug") c.run.push_back(text("-Og"));
    if (opt == "speed") c.run.push_back(text("-O2"));
    if (opt == "size") c.run.push_back(text("-Os"));
    if (getBool(f, "debug_info")) c.run.push_back(text("-g"));
    std::string warn = getString(f, "warnings");
    if (warn == "all" || warn == "error") {
        c.run.push_back(text("-Wall"));
        c.run.push_back(text("-Wextra"));
    }
    if (warn == "error") c.run.push_back(text("-Werror"));
    if (getBool(f, "pic") && ctx.target_os == "linux") c.run.push_back(text("-fPIC"));
    if (getString(f, "visibility") == "hidden") c.run.push_back(text("-fvisibility=hidden"));
    // The defines, the incpaths, and the raw flags last, so that they can
    // override the rest.
    for (const auto& d : getList(f, "defines")) c.run.push_back(text("-D" + d.Plain()));
    for (const auto& i : getList(f, "incpaths")) c.run.push_back(withPath("-I", i));
    // The headers it read, for IDENT-002, and the fixed paths (CXX-001).
    c.run.push_back(text("-MD"));
    c.run.push_back(text("-MF"));
    c.run.push_back(withPlaceholder("", "tmp", "/deps.d"));
    prefixMaps(c);
    for (const auto& fl : getList(f, "flags")) c.run.push_back(fl);
    c.run.push_back(text("-c"));
    c.run.push_back(withPath("", source));
    c.run.push_back(text("-o"));
    c.run.push_back(withPlaceholder("", "out", "/" + obj));
    return c;
}

// A task name in a file name, percent-encoded as in ENGINE-004 (CXX-002).
std::string encoded(const std::string& s) {
    std::string out;
    for (unsigned char ch : s) {
        if (ch == '%' || ch == '_' || ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' ||
            ch == '|' || ch < 0x20) {
            out += std::format("%{:02X}", ch);
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out;
}

// The name a library's or executable's files are named after.
std::string nameOf(const FieldValues& f, const Context& ctx) {
    std::string n = getString(f, "name");
    return n.empty() ? ctx.task_name : n;
}

std::variant<Command, std::string> archive(const FieldValues& f, const Context& ctx) {
    Command c;
    std::string out = getString(f, "output", "lib" + encoded(nameOf(f, ctx)) + ".a");
    c.outputs.push_back(out);
    // ar in deterministic mode: no timestamps, owners or modes (CXX-004).
    c.run.push_back(withPlaceholder("", "toolchain.ar"));
    c.run.push_back(text("rcsD"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    for (const auto& o : getList(f, "objects")) {
        c.inputs.push_back(o);
        c.run.push_back(withPath("", o));
    }
    return c;
}

std::variant<Command, std::string> link(const FieldValues& f, const Context& ctx) {
    Command c;
    bool shared = getString(f, "type", "executable") == "shared";
    std::string ext = ctx.target_os == "macos" ? ".dylib" : ".so";
    std::string base = encoded(nameOf(f, ctx));
    std::string out = getString(f, "output", shared ? "lib" + base + ext : base);
    c.outputs.push_back(out);
    // The C++ driver if any of its objects was compiled as C++ (CXX-004).
    bool cxx = false;
    for (const auto& o : getList(f, "objects")) {
        if (ctx.object_language && ctx.object_language(o) == std::optional<std::string>("c++")) cxx = true;
    }
    c.run.push_back(withPlaceholder("", cxx ? "toolchain.cxx" : "toolchain.cc"));
    if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));  // CXX-004
    if (shared) {
        c.run.push_back(text("-shared"));
        c.run.push_back(text("-Wl,-soname," + out));
    }
    // Shared libraries beside it are found without any setting (CXX-003).
    c.run.push_back(text("-Wl,-rpath,$ORIGIN"));
    if (getBool(f, "debug_info")) c.run.push_back(text("-g"));
    prefixMaps(c);
    c.run.push_back(text("-o"));
    c.run.push_back(withPlaceholder("", "out", "/" + out));
    // Objects, archives in dependency order, shared libraries, libs, and
    // ldflags last (CXX-003).
    for (const char* list : {"objects", "archives", "shared_libs"}) {
        for (const auto& p : getList(f, list)) {
            c.inputs.push_back(p);
            c.run.push_back(withPath("", p));
        }
    }
    // The linker checks the libraries the shared libraries need, where they
    // are staged.
    std::vector<std::string> dirs;
    for (const auto& p : getList(f, "runtime")) {
        c.inputs.push_back(p);
        std::string dir = fs::path(p.text).parent_path().generic_string();
        Value d = p.producer.empty() ? Value::Path(dir.empty() ? "." : dir) : Value::Generated(p.producer, dir.empty() ? "." : dir);
        std::string key = d.producer + "|" + d.text;
        if (std::find(dirs.begin(), dirs.end(), key) != dirs.end()) continue;
        dirs.push_back(key);
        c.run.push_back(withPath("-Wl,-rpath-link,", d));
    }
    for (const auto& l : getList(f, "libs")) c.run.push_back(text("-l" + l.Plain()));
    for (const auto& l : getList(f, "ldflags")) c.run.push_back(l);
    return c;
}

}  // namespace

bool IsPrimitive(const std::string& kind) {
    return kind == "cxx.compile" || kind == "cxx.archive" || kind == "cxx.link" || kind == "cmake" || kind == "http" || cmake::native::IsPrimitive(kind);
}

bool RunsNoCommand(const std::string& kind) { return kind == "http" || kind == "cmake.import"; }

bool CreatesJobs(const std::string& kind) { return kind == "cmake.import"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "cmake") return cmake::Fields();
    if (kind == "http") return download::Fields();
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Fields(kind);  // CMAKE-002
    if (kind == "cxx.compile") return compileFields;
    if (kind == "cxx.archive") return archiveFields;
    if (kind == "cxx.link") return linkFields;
    return noFields;
}

std::optional<std::string> LanguageOf(const std::string& p) {
    std::string ext = fs::path(p).extension().string();
    if (ext == ".c") return "c";
    if (ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c++") return "c++";
    if (ext == ".S" || ext == ".s") return "asm";
    return std::nullopt;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& fields, const Context& ctx) {
    if (kind == "cmake") return cmake::Translate(fields, ctx);  // CMAKE-001
    if (cmake::native::IsPrimitive(kind)) return cmake::native::Translate(kind, fields, ctx);  // CMAKE-002
    if (kind == "http") {
        // Executes no command: Jolt sends the request (DOWNLOAD-001).
        auto j = download::Check(fields, ctx.task_name);
        if (auto* e = std::get_if<download::FieldError>(&j)) return e->message;
        Command c;
        c.outputs = download::Outputs(std::get<download::Job>(j));
        return c;
    }
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang") {
        return std::format("{} with the {} toolchain isn't implemented yet", kind, ctx.toolchain);
    }
    if (kind == "cxx.compile") return compile(fields, ctx);
    if (kind == "cxx.archive") return archive(fields, ctx);
    if (kind == "cxx.link") return link(fields, ctx);
    return std::format("there is no primitive named \"{}\"", kind);
}

}  // namespace jolt::cxx

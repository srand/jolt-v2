#include "cxx/resources.hpp"
#include "files/paths.hpp"

#include <algorithm>
#include <format>
#include <map>

#include <gopp/path/filepath.hpp>

namespace jolt::cxx {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

ValueType str() { return ValueType::Of(ValueType::Kind::string); }
ValueType path() { return ValueType::Of(ValueType::Kind::path); }

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    return d;
}

const std::vector<FieldDecl> resourceFields = {
    // The resource script; none for the script Jolt generates (rules 6
    // and 8).
    field("source", ValueType::Optional(path())),
    field("defines", ValueType::ListOf(str())),
    field("incpaths", ValueType::ListOf(path())),
    // Files the script references, staged and counted by content (rule 5).
    field("candidates", ValueType::ListOf(path())),
    // What the task links: an executable, a DLL or a static library,
    // which links no resource (rule 2).
    field("type", str(), {"executable", "shared", "static"}),
    field("version", str()),
    field("version_info", ValueType::MapOf(str())),
    // The manifest, if any: none or one file.
    field("manifest", ValueType::ListOf(path())),
};

Value text(std::string s) { return Value::String(std::move(s)); }

Value withPath(std::string prefix, const Value& p) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::path, p.text, p.producer});
    return v;
}

Value withPlaceholder(std::string prefix, std::string name, std::string suffix = {}) {
    Value v = Value::String(std::move(prefix));
    v.segments.push_back(Segment{Segment::Kind::placeholder, std::move(name)});
    if (!suffix.empty()) v.segments.push_back(Segment{Segment::Kind::text, std::move(suffix)});
    return v;
}

// v with the placeholder name before its segments: an msvc argument that
// only one kind of resource compiler gets.
Value only(const char* name, const Value& v) {
    Value out = Value::String("");
    out.segments.push_back(Segment{Segment::Kind::placeholder, name});
    for (const auto& s : v.segments) {
        if (s.kind == Segment::Kind::text && s.text.empty()) continue;
        out.segments.push_back(s);
    }
    return out;
}

const Value* get(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    return it == f.end() ? nullptr : &it->second;
}

std::string getString(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    return v && v->IsPlainString() ? v->Plain() : std::string();
}

std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (!v || v->kind != Value::Kind::list) return {};
    return std::vector<Value>(v->items.begin(), v->items.end());
}

// A path field that is set, or the first path of a list field: none, an
// empty list and an absent field are not.
const Value* getPath(const FieldValues& f, const std::string& name) {
    const Value* v = get(f, name);
    if (v && v->kind == Value::Kind::list) v = v->items.empty() ? nullptr : &v->items[0];
    return v && v->kind == Value::Kind::path ? v : nullptr;
}

// The directory of a path, a workspace directory or one of the same job's
// output.
Value dirOf(const Value& p) {
    std::string dir = filepath::Dir(p.text).str();
    return p.producer.empty() ? Value::Path(dir) : Value::Generated(p.producer, dir);
}

// A string of a resource script, quoted: " doubled, \ and control
// characters escaped.
std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (char ch : s) {
        if (ch == '"') out += "\"\"";
        else if (ch == '\\') out += "\\\\";
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else if (ch == '\t') out += "\\t";
        else out += ch;
    }
    return out + "\"";
}

// The object of the job: the source's path relative to the task's
// directory, with .o appended (gcc) or .res (clang and msvc) (rule 3); a
// generated source's relative to its producer's output, and the generated
// script's its name.
std::string objectOf(const Value* source, const Context& ctx) {
    std::string rel = GeneratedScriptName;
    if (source) {
        rel = source->text;
        if (source->producer.empty() && !ctx.task_dir.empty()) {
            auto [r, err] = filepath::Rel(ctx.task_dir, source->text);
            if (!err && r != ".." && !r.starts_with("../")) rel = r.str();
        }
    }
    return rel + (ctx.toolchain == "gcc" ? ".o" : ".res");
}

constexpr const char* preprocessed = "preprocessed.rc";

}  // namespace

const std::vector<FieldDecl>& ResourceFields() { return resourceFields; }

std::string ResourceCompilerName(const std::string& toolchain) {
    if (toolchain == "gcc") return "windres";
    if (toolchain == "clang") return "llvm-rc";
    return "rc";
}

const std::vector<std::string>& VersionInfoNames() {
    static const std::vector<std::string> names = {"Comments",       "CompanyName",    "FileDescription", "FileVersion",
                                                   "InternalName",   "LegalCopyright", "LegalTrademarks", "OriginalFilename",
                                                   "PrivateBuild",   "ProductName",    "ProductVersion",  "SpecialBuild"};
    return names;
}

std::optional<std::array<unsigned, 4>> ParseVersion(const std::string& version) {
    std::array<unsigned, 4> parts{0, 0, 0, 0};
    std::size_t n = 0, at = 0;
    for (;;) {
        std::size_t dot = version.find('.', at);
        std::string part = version.substr(at, dot == std::string::npos ? std::string::npos : dot - at);
        if (n == 4 || part.empty() || part.size() > 5) return std::nullopt;
        unsigned v = 0;
        for (char ch : part) {
            if (ch < '0' || ch > '9') return std::nullopt;
            v = v * 10 + static_cast<unsigned>(ch - '0');
        }
        if (v > 65535) return std::nullopt;
        parts[n++] = v;
        if (dot == std::string::npos) break;
        at = dot + 1;
    }
    return parts;
}

std::optional<ResourceError> CheckResource(const FieldValues& fields, const std::string& task, const std::string& target_os, const std::string& config,
                                           const std::function<std::string(const std::string&)>& param) {
    const Value* source = getPath(fields, "source");
    const Value* manifest = getPath(fields, "manifest");
    const std::string version = getString(fields, "version");
    // What the job compiles that a task may set only for a Windows
    // executable or DLL (rule 2): its resource script, or the manifest.
    const std::string what = source ? "source" : manifest ? "manifest" : "";
    if (!what.empty() && getString(fields, "type") == "static") {
        return ResourceError{what, std::format("the task \"{}\" sets {}, but it builds a static library (cxx.shared = false), whose archive wouldn't "
                                               "link a resource that no code references; resources go into an executable or a DLL",
                                               task, param(what))};
    }
    if (!what.empty() && target_os != "windows") {
        return ResourceError{what, std::format("the task \"{}\" sets {}, but the os of the configuration \"{}\" is \"{}\": Windows resources are "
                                               "compiled for a configuration whose os is windows",
                                               task, param(what), config, target_os)};
    }
    if (source) return std::nullopt;
    // The generated script (rules 6 and 7).
    if (!version.empty()) {
        if (!ParseVersion(version)) {
            return ResourceError{"version", std::format("the task \"{}\" sets {} = \"{}\", which isn't a version: one to four parts of decimal digits "
                                                        "separated by \".\", each from 0 to 65535, as \"1.2.3\"",
                                                        task, param("version"), version)};
        }
        if (const Value* info = get(fields, "version_info"); info && info->kind == Value::Kind::map) {
            const auto& names = VersionInfoNames();
            for (const auto& [key, v] : info->entries) {
                if (std::find(names.begin(), names.end(), key) != names.end()) continue;
                std::string list;
                for (const auto& n : names) list += (list.empty() ? "" : ", ") + n;
                return ResourceError{"version_info", std::format("the task \"{}\" sets the key \"{}\" in {}, which isn't one of the standard string "
                                                                 "names {}; a task that needs another string writes its own VERSIONINFO in a resource "
                                                                 "script of cxx.resources",
                                                                 task, key, param("version_info"), list)};
            }
        }
    }
    return std::nullopt;
}

std::vector<std::string> GeneratedScript(const FieldValues& fields) {
    std::vector<std::string> lines;
    lines.push_back("// Generated by Jolt from cxx.version, cxx.version_info and cxx.manifest (CXX-017).");
    lines.push_back("#pragma code_page(65001)");
    const std::string type = getString(fields, "type");
    const std::string version = getString(fields, "version");
    if (auto parts = version.empty() ? std::nullopt : ParseVersion(version)) {
        const std::string numbers = std::format("{},{},{},{}", (*parts)[0], (*parts)[1], (*parts)[2], (*parts)[3]);
        // The strings sorted by key, FileVersion and ProductVersion the
        // version unless version_info sets them.
        std::map<std::string, std::string> strings;
        strings["FileVersion"] = version;
        strings["ProductVersion"] = version;
        if (const Value* info = get(fields, "version_info"); info && info->kind == Value::Kind::map) {
            for (const auto& [key, v] : info->entries) strings[key] = v.Plain();
        }
        lines.push_back("1 VERSIONINFO");
        lines.push_back("FILEVERSION " + numbers);
        lines.push_back("PRODUCTVERSION " + numbers);
        lines.push_back("FILEFLAGSMASK 0x3F");
        lines.push_back("FILEFLAGS 0x0");
        lines.push_back("FILEOS 0x40004  // VOS_NT_WINDOWS32");
        lines.push_back(type == "shared" ? "FILETYPE 0x2  // VFT_DLL" : "FILETYPE 0x1  // VFT_APP");
        lines.push_back("FILESUBTYPE 0x0");
        lines.push_back("BEGIN");
        lines.push_back("  BLOCK \"StringFileInfo\"");
        lines.push_back("  BEGIN");
        lines.push_back("    BLOCK \"040904B0\"");
        lines.push_back("    BEGIN");
        for (const auto& [key, v] : strings) lines.push_back("      VALUE " + quoted(key) + ", " + quoted(v));
        lines.push_back("    END");
        lines.push_back("  END");
        lines.push_back("  BLOCK \"VarFileInfo\"");
        lines.push_back("  BEGIN");
        lines.push_back("    VALUE \"Translation\", 0x0409, 1200");
        lines.push_back("  END");
        lines.push_back("END");
    }
    // The manifest by its file name, which the resource compiler finds in
    // its directory, an include directory of the job: the script names no
    // path of the machine.
    if (const Value* m = getPath(fields, "manifest")) {
        lines.push_back(std::string(type == "shared" ? "2" : "1") + " 24 " + quoted(filepath::Base(m->text).str()));
    }
    return lines;
}

std::variant<Command, std::string> ResourceCommand(const FieldValues& f, const Context& ctx) {
    if (ctx.toolchain != "gcc" && ctx.toolchain != "clang" && ctx.toolchain != "msvc") {
        return std::format("cxx.resource with the {} toolchain isn't implemented", ctx.toolchain);
    }
    auto param = [](const std::string& n) { return "cxx." + (n == "source" ? std::string("resources") : n); };
    if (auto e = CheckResource(f, ctx.task_name, ctx.target_os, ctx.config_name, param)) return e->message;
    Command c;
    const Value* source = getPath(f, "source");
    const Value* manifest = getPath(f, "manifest");
    const bool generated = source == nullptr;
    const std::string obj = objectOf(source, ctx);
    c.outputs.push_back(obj);
    // The script, and the files it may read: its candidates and the
    // task's candidate headers, counted by content (rule 5); the
    // generated script's manifest.
    const Value script = generated ? withPlaceholder("", "tmp", std::string("/") + GeneratedScriptName) : withPath("", *source);
    if (generated) {
        if (manifest) c.inputs.push_back(*manifest);
        std::vector<Value> lines;
        for (auto& l : GeneratedScript(f)) lines.push_back(text(std::move(l)));
        c.files.emplace_back(GeneratedScriptName, std::move(lines));
    } else {
        std::vector<Value> own;
        for (const auto& v : getList(f, "candidates")) {
            if (v.kind == Value::Kind::path) own.push_back(v);
        }
        c.inputs = ctx.candidate_headers.InputsOf(*source, own);
    }
    const auto defines = getList(f, "defines");
    // The task's include directories, then where the generated script's
    // manifest is (rule 4).
    std::vector<Value> incpaths = getList(f, "incpaths");
    if (generated && manifest) incpaths.push_back(dirOf(*manifest));
    const Value out = withPlaceholder("", "out", "/" + obj);

    if (ctx.toolchain == "gcc") {
        // windres, which preprocesses with the toolchain's C driver into a
        // temporary file rather than through a shell's pipe; it searches the
        // script's directory and the include directories for the files the
        // script names.
        c.run.push_back(withPlaceholder("", RcPlaceholder));
        c.run.push_back(text("--use-temp-file"));
        c.run.push_back(withPlaceholder("--preprocessor=", "toolchain.cc"));
        for (const char* a : {"-E", "-xc", "-DRC_INVOKED"}) c.run.push_back(text(std::string("--preprocessor-arg=") + a));
        if (ctx.sysroot) c.run.push_back(withPlaceholder("--preprocessor-arg=--sysroot=", "toolchain.sysroot"));
        for (const auto& d : defines) c.run.push_back(text("--define=" + d.Plain()));
        for (const auto& i : incpaths) c.run.push_back(withPath("--include-dir=", i));
        c.run.push_back(text("-O"));
        c.run.push_back(text("coff"));
        c.run.push_back(text("-i"));
        c.run.push_back(script);
        c.run.push_back(text("-o"));
        c.run.push_back(out);
        return c;
    }
    const Value pp = withPlaceholder("", "tmp", std::string("/") + preprocessed);
    if (ctx.toolchain == "clang") {
        // clang's driver preprocesses, then llvm-rc compiles what it wrote,
        // searching the script's directory and the include directories.
        std::size_t before = c.run.size();
        c.run.push_back(withPlaceholder("", "toolchain.cc"));
        if (ctx.sysroot) c.run.push_back(withPlaceholder("--sysroot=", "toolchain.sysroot"));
        for (const char* a : {"-E", "-xc", "-DRC_INVOKED"}) c.run.push_back(text(a));
        for (const auto& d : defines) c.run.push_back(text("-D" + d.Plain()));
        for (const auto& i : incpaths) c.run.push_back(withPath("-I", i));
        c.run.push_back(script);
        c.run.push_back(text("-o"));
        c.run.push_back(pp);
        c.steps.emplace_back("preprocess", c.run.size() - before);
        before = c.run.size();
        c.run.push_back(withPlaceholder("", RcPlaceholder));
        c.run.push_back(text("/no-preprocess"));
        if (generated) {
            c.run.push_back(text("/C"));
            c.run.push_back(text("65001"));
        } else {
            c.run.push_back(text("/I"));
            c.run.push_back(withPath("", dirOf(*source)));
        }
        for (const auto& i : incpaths) {
            c.run.push_back(text("/I"));
            c.run.push_back(withPath("", i));
        }
        c.run.push_back(text("/FO"));
        c.run.push_back(out);
        c.run.push_back(pp);
        c.steps.emplace_back(RcStep, c.run.size() - before);
        return c;
    }
    // msvc: rc.exe preprocesses the script itself, with the toolchain's
    // include directories after the task's; llvm-rc compiles what the
    // toolchain's cl preprocessed (/P) in a step before it, which rc.exe
    // doesn't get.
    std::size_t before = c.run.size();
    auto pre = [&](const Value& v) { c.run.push_back(only(MsvcIfLlvmRc, v)); };
    pre(withPlaceholder("", MsvcCl));
    for (const char* a : {"/nologo", "/P", "/TC", "/DRC_INVOKED"}) pre(text(a));
    for (const auto& d : defines) pre(text("/D" + d.Plain()));
    for (const auto& i : incpaths) pre(withPath("/I", i));
    for (const auto& i : ctx.toolchain_incpaths) {
        Value v = Value::String("");
        v.segments.push_back(Segment{Segment::Kind::placeholder, MsvcSysInclude});
        v.segments.push_back(Segment{Segment::Kind::path, i.text, i.producer});
        pre(v);
    }
    pre(withPlaceholder("/Fi", "tmp", std::string("/") + preprocessed));
    pre(withPlaceholder("", MsvcInputs));
    pre(script);
    c.steps.emplace_back("preprocess", c.run.size() - before);
    before = c.run.size();
    c.run.push_back(withPlaceholder("", RcPlaceholder));
    c.run.push_back(text("/nologo"));
    c.run.push_back(only(MsvcIfLlvmRc, text("/no-preprocess")));
    if (generated) {
        c.run.push_back(only(MsvcIfLlvmRc, text("/C")));
        c.run.push_back(only(MsvcIfLlvmRc, text("65001")));
    }
    for (const auto& d : defines) c.run.push_back(only(MsvcIfRcExe, text("/D" + d.Plain())));
    if (!generated) {
        c.run.push_back(text("/I"));
        c.run.push_back(withPath("", dirOf(*source)));
    }
    for (const auto& i : incpaths) {
        c.run.push_back(text("/I"));
        c.run.push_back(withPath("", i));
    }
    for (const auto& i : ctx.toolchain_incpaths) {
        c.run.push_back(only(MsvcIfRcExe, text("/I")));
        c.run.push_back(only(MsvcIfRcExe, withPath("", i)));
    }
    c.run.push_back(text("/FO"));
    c.run.push_back(out);
    c.run.push_back(only(MsvcIfLlvmRc, pp));
    c.run.push_back(only(MsvcIfRcExe, script));
    c.steps.emplace_back(RcStep, c.run.size() - before);
    return c;
}

}  // namespace jolt::cxx

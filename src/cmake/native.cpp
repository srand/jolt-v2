#include "cmake/native.hpp"

#include "cmake/cmake.hpp"
#include "cmake/testrun.hpp"

#include <algorithm>
#include <format>
#include <sstream>

namespace jolt::cmake::native {

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace {

FieldDecl field(std::string name, ValueType type, std::vector<std::string> allowed = {}, bool required = false) {
    FieldDecl d;
    d.name = std::move(name);
    d.type = std::move(type);
    d.allowed = std::move(allowed);
    d.required = required;
    return d;
}

ValueType str() { return ValueType::Of(ValueType::Kind::string); }

// srcdir: a directory, in the workspace or in a job's output (DSL-002).
FieldDecl srcdirField() {
    FieldDecl d = field("srcdir", ValueType::Of(ValueType::Kind::path), {}, true);
    d.directory = true;
    return d;
}
ValueType path() { return ValueType::Of(ValueType::Kind::path); }

const std::vector<FieldDecl> configureFields = {
    srcdirField(),
    field("options", ValueType::ListOf(str())),
    field("build_type", ValueType::EnumOf({"Debug", "Release", "RelWithDebInfo", "MinSizeRel"})),
    // Always Ninja: another value is an error where the task sets it (Check).
    field("generator", str(), {"Ninja", "Unix Makefiles"}),
    field("shared", ValueType::Of(ValueType::Kind::boolean)),
    field("prefix_path", ValueType::ListOf(path())),
    // Those whose pkg-config files Jolt's pkg-config finds (PKGCONFIG-001).
    field("pkgconfig_path", ValueType::ListOf(path())),
};

const std::vector<FieldDecl> importFields = {
    field("configured", ValueType::ListOf(path()), {}, true),  // the configure job's build/
    srcdirField(),
    field("targets", ValueType::ListOf(str())),
    // The dependencies' install trees that configure saw: paths below them
    // in the graph are files of their artifacts.
    field("prefix_path", ValueType::ListOf(path())),
};

const std::vector<FieldDecl> installFields = {
    field("configured", ValueType::ListOf(path()), {}, true),
    field("imported", ValueType::ListOf(path()), {}, true),  // the import job's result: the outputs of the jobs it creates
    srcdirField(),
    field("shared", ValueType::Of(ValueType::Kind::boolean)),
    field("libs", ValueType::ListOf(str())),
    // The pkg-config modules that name its libraries, and the install
    // trees of the dependencies where their requirements are found
    // (CMAKE-001).
    field("pkgconfig", ValueType::ListOf(str())),
    field("pkgconfig_path", ValueType::ListOf(path())),
    field("programs", ValueType::ListOf(str())),
};

const std::vector<FieldDecl> noFields;

std::vector<Value> getList(const FieldValues& f, const std::string& name) {
    auto it = f.find(name);
    if (it == f.end()) return {};
    return it->second.items;
}

Value placeholder(const std::string& name) {
    Value v = Value::String("");
    v.segments.push_back(Segment{Segment::Kind::placeholder, name});
    return v;
}

// ---- the import job's result: length-prefixed strings

void put(std::ostringstream& o, const std::string& s) { o << s.size() << ' ' << s << '\n'; }

struct Reader {
    const std::string& s;
    std::size_t i = 0;
    bool bad = false;
    std::string get() {
        std::size_t space = s.find(' ', i);
        if (bad || space == std::string::npos) {
            bad = true;
            return {};
        }
        std::size_t n = 0;
        for (std::size_t k = i; k < space; ++k) {
            if (s[k] < '0' || s[k] > '9') {
                bad = true;
                return {};
            }
            n = n * 10 + static_cast<std::size_t>(s[k] - '0');
        }
        if (space + 1 + n + 1 > s.size()) {
            bad = true;
            return {};
        }
        std::string out = s.substr(space + 1, n);
        i = space + 1 + n + 1;
        return out;
    }
    std::size_t count() {
        std::string t = get();
        if (t.empty() || t.find_first_not_of("0123456789") != std::string::npos) {
            bad = true;
            return 0;
        }
        return std::stoul(t);
    }
};

// The tool a primitive of a native mode belongs to: cmake or meson.
std::string toolOf(const std::string& kind) { return kind.substr(0, kind.find('.')); }

// Version 2 adds each edge's links (MESON-002 rule 17); a result of version
// 1, from before, has none.
std::string header(const std::string& tool, int version = 2) { return std::format("jolt {}.edges {}", tool, version); }

}  // namespace

bool IsImport(const std::string& kind) { return kind == "cmake.import" || kind == "meson.import" || kind == "ninja.import"; }
bool IsEdge(const std::string& kind) { return kind == "cmake.edge" || kind == "meson.edge" || kind == "ninja.edge"; }
bool IsNative(const std::string& kind) {
    return IsEdge(kind) || kind == "ninja" || kind == "cmake.configure" || kind == "cmake.install" || kind == "meson.configure" || kind == "meson.install" ||
           kind == "autotools.configure" || kind == "autotools.build" ||
           // rule.cmake.test's and rule.meson.test's jobs that run commands
           // (CMAKE-003, MESON-003).
           (testrun::IsPrimitive(kind) && !testrun::IsReport(kind));
}
std::string EdgesFileOf(const std::string& kind) { return toolOf(kind) + ".edges"; }
std::string ProjectFileOf(const std::string& kind) { return toolOf(kind) == "meson" ? "meson.build" : "CMakeLists.txt"; }

bool IsPrimitive(const std::string& kind) { return kind == "cmake.configure" || kind == "cmake.import" || kind == "cmake.install"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "cmake.configure") return configureFields;
    if (kind == "cmake.import") return importFields;
    if (kind == "cmake.install") return installFields;
    return noFields;
}

std::optional<FieldError> CheckLibraries(const FieldValues& f, const std::string& task, const std::function<std::string(const std::string&)>& names) {
    if (getList(f, "pkgconfig").empty()) return std::nullopt;
    auto name = [&](const std::string& field) { return names ? names(field) : field; };
    if (!getList(f, "libs").empty()) {
        return FieldError{"pkgconfig", std::format("the task \"{}\" sets both {} and {}: its libraries come from its pkg-config modules or from libs, "
                                                   "not both",
                                                   task, name("libs"), name("pkgconfig"))};
    }
    if (auto it = f.find("shared"); it != f.end() && it->second.b) {
        return FieldError{"pkgconfig", std::format("the task \"{}\" sets {} with {} = true: a task's shared libraries can't be taken from its "
                                                   "pkg-config modules; set libs instead",
                                                   task, name("pkgconfig"), name("shared"))};
    }
    return std::nullopt;
}

std::optional<FieldError> Check(const std::string& kind, const FieldValues& f, const std::string& task,
                                const std::function<std::string(const std::string&)>& names) {
    if (kind == "cmake" || kind == "cmake.install" || kind == "meson" || kind == "meson.install" || kind == "autotools.build") {
        return CheckLibraries(f, task, names);
    }
    if (kind != "cmake.configure") return std::nullopt;
    auto it = f.find("generator");
    if (it == f.end() || it->second.Plain() == "Ninja") return std::nullopt;
    return FieldError{"generator", std::format("the task \"{}\" sets {} to {}, which needs cmake.opaque = true: with cmake.opaque = false, "
                                               "rule.cmake always generates Ninja files",
                                               task, names ? names("generator") : std::string("generator"), it->second.String())};
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    Command c;
    if (kind == "cmake.configure") {
        if (auto e = CheckToolchain(ctx, "cmake")) return *e;
        if (auto e = Check(kind, f, ctx.task_name)) return e->message;
        auto inputs = SourceInputs(f, ctx);
        if (auto* e = std::get_if<std::string>(&inputs)) return *e;
        c.inputs = std::get<std::vector<Value>>(inputs);
        // Its artifact is the build directory (CMAKE-002).
        c.outputs = {"build/"};
        c.hosts = {"cmake", "ninja"};
        // Ninja runs try_compile's commands with /bin/sh.
        c.system_programs = {"/bin/sh"};
        c.files = PkgConfigFiles(getList(f, "pkgconfig_path"));
        // The source and build directories at their fixed paths. The prefix
        // maps of CXX-001 aren't passed: they would name this job's own
        // directories in every command of the graph, and the fixed paths
        // already make what is built the same on every machine.
        c.run = {placeholder("host.cmake"), Value::String("-S"), Value::String(SourceDir), Value::String("-B"), Value::String(BuildDir),
                 Value::String("-G"), Value::String("Ninja")};
        for (auto& v : CacheEntries(f, ctx, "ninja", /*prefix_maps=*/false)) c.run.push_back(std::move(v));
        return c;
    }
    if (kind == "cmake.import") {
        // Runs no command: Jolt reads the graph and creates its jobs.
        c.inputs = getList(f, "configured");
        if (c.inputs.empty()) return std::string("cmake.import needs the configure job's build directory in configured");
        c.outputs = {EdgesFile};
        // The programs the imported jobs run (DSL-015).
        c.hosts = {"cmake", "ninja"};
        return c;
    }
    if (kind == "cmake.install") {
        const Value& srcdir = f.at("srcdir");
        c.inputs = getList(f, "configured");
        for (const auto& v : getList(f, "imported")) c.inputs.push_back(v);
        if (!srcdir.producer.empty()) c.inputs.push_back(srcdir);
        auto outputs = InstallOutputs(f, ctx);
        if (auto* e = std::get_if<std::string>(&outputs)) return *e;
        c.outputs = std::get<std::vector<std::string>>(outputs);
        c.hosts = {"cmake"};
        // With pkgconfig, its modules and where their requirements are
        // found (CMAKE-001).
        c.files = LibrariesFiles(f, getList(f, "pkgconfig_path"), /*paths=*/true);
        for (auto& [args, name] : InstallSteps(f, ctx, Value::String(BuildDir))) {
            c.steps.emplace_back(name, args.size());
            for (auto& v : args) c.run.push_back(std::move(v));
        }
        return c;
    }
    return std::format("there is no primitive named \"{}\"", kind);
}

std::string EncodeEdges(const std::string& kind, const std::vector<ninja::Imported>& edges) {
    std::ostringstream o;
    put(o, header(toolOf(kind)));
    put(o, std::to_string(edges.size()));
    for (const auto& e : edges) {
        put(o, e.label);
        put(o, e.description);
        put(o, e.depfile);
        put(o, std::to_string(e.outputs.size()));
        for (const auto& p : e.outputs) put(o, p);
        put(o, std::to_string(e.inputs.size()));
        for (const auto& in : e.inputs) {
            using K = ninja::FileRef::Kind;
            put(o, in.kind == K::source ? "s" : in.kind == K::configured ? "c" : in.kind == K::edge ? "e" : "d");
            if (in.kind == K::edge || in.kind == K::dependency) put(o, std::to_string(in.edge));
            put(o, in.path);
        }
        put(o, std::to_string(e.command.size()));
        for (const auto& part : e.command) {
            put(o, part.placeholder ? "p" : "t");
            put(o, part.text);
        }
        put(o, std::to_string(e.links.size()));
        for (const auto& [path, target] : e.links) {
            put(o, path);
            put(o, target);
        }
    }
    return o.str();
}

std::variant<std::vector<CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& import, const std::string& encoded) {
    auto srcIt = import.fields.find("srcdir");
    auto cfgIt = import.fields.find("configured");
    if (srcIt == import.fields.end() || cfgIt == import.fields.end() || cfgIt->second.items.empty()) {
        return std::format("{}: the import job has no srcdir or configured", import.id);
    }
    const Value srcdir = srcIt->second;
    const Value configured = cfgIt->second.items.front();
    // The dependencies' install trees, whose files edges read (CMAKE-002).
    std::vector<Value> deps;
    if (auto it = import.fields.find("prefix_path"); it != import.fields.end()) deps = it->second.items;
    const std::string tool = toolOf(import.kind);
    auto id = [&](std::size_t k) { return std::format("{}.{}", import.id, k); };
    Reader r{encoded};
    const std::string head = r.get();
    const bool links = head == header(tool);
    if (!links && head != header(tool, 1)) return std::format("{}: its result isn't a list of {}.edge jobs", import.id, tool);
    std::size_t n = r.count();
    std::vector<CreatedJob> out;
    for (std::size_t k = 0; k < n && !r.bad; ++k) {
        CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        j.id = id(k);
        j.kind = tool + ".edge";
        j.rule = import.rule;
        j.file = import.file;
        j.pos = import.pos;
        j.hosts = import.hosts;
        j.caps = import.caps;  // its rule's capabilities (SANDBOX-004)
        j.system_programs = {"/bin/sh"};
        cj.label = r.get();
        std::string description = r.get();
        std::string depfile = r.get();
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) j.outputs.push_back("build/" + r.get());
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) {
            std::string kind = r.get();
            if (kind == "s") {
                std::string rel = r.get();
                if (!srcdir.producer.empty()) {
                    j.inputs.push_back(Value::Generated(srcdir.producer, srcdir.text + rel));
                } else {
                    j.inputs.push_back(Value::Path(srcdir.text.empty() || srcdir.text == "." ? rel : srcdir.text + "/" + rel));
                }
            } else if (kind == "c") {
                j.inputs.push_back(Value::Generated(configured.producer, configured.text + r.get()));
            } else if (kind == "e") {
                std::string at = r.get();
                if (at.empty() || at.find_first_not_of("0123456789") != std::string::npos || std::stoul(at) >= k) {
                    r.bad = true;
                    break;
                }
                j.inputs.push_back(Value::Generated(id(std::stoul(at)), "build/" + r.get()));
            } else if (kind == "d") {
                std::string at = r.get();
                if (at.empty() || at.find_first_not_of("0123456789") != std::string::npos || std::stoul(at) >= deps.size()) {
                    r.bad = true;
                    break;
                }
                const Value& dep = deps[std::stoul(at)];
                std::string rel = r.get();
                std::string base = dep.text.empty() || dep.text.ends_with("/") ? dep.text : dep.text + "/";
                j.inputs.push_back(Value::Generated(dep.producer, rel.empty() ? dep.text : base + rel));
            } else {
                r.bad = true;
            }
        }
        // Its command, run with /bin/sh -c in the build directory.
        Value cmd = Value::String("");
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) {
            std::string kind = r.get();
            cmd.segments.push_back(Segment{kind == "p" ? Segment::Kind::placeholder : Segment::Kind::text, r.get()});
        }
        j.run = {Value::String("/bin/sh"), Value::String("-c"), std::move(cmd)};
        // The links it makes after its command, as path and target in turn
        // (MESON-002 rule 17).
        std::vector<Value> made;
        for (std::size_t m = links ? r.count() : 0; m > 0 && !r.bad; --m) {
            std::string path = r.get();
            made.push_back(Value::String(path));
            made.push_back(Value::String(r.get()));
        }
        if (!made.empty()) j.fields["links"] = Value::List(std::move(made));
        j.fields["srcdir"] = srcdir;
        j.fields["configured"] = configured;
        j.fields["description"] = Value::String(description);
        j.fields["depfile"] = Value::String(depfile);
        if (!deps.empty()) j.fields["dependencies"] = Value::List(deps);
        out.push_back(std::move(cj));
    }
    if (r.bad) return std::format("{}: its result is damaged", import.id);
    return out;
}

}  // namespace jolt::cmake::native

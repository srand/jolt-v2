#include "ninja/ninja.hpp"

#include "cxx/fields.hpp"
#include "files/paths.hpp"
#include "util/prefixed.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <set>
#include <sstream>

namespace jolt::ninja {

using namespace rulefields;  // cxx/fields.hpp

using cxx::Command;
using cxx::Context;
using cxx::FieldDecl;
using cxx::FieldValues;
using dsl::Segment;
using dsl::Value;
using dsl::ValueType;

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

using prefixed::put;
using prefixed::Reader;

namespace {

const std::vector<FieldDecl> importFields = {
    field("file", ValueType::Of(ValueType::Kind::path), true),
    field("targets", ValueType::ListOf(str())),
    field("env", ValueType::MapOf(str())),
    field("opaque", ValueType::Of(ValueType::Kind::boolean)),
};

const std::vector<FieldDecl> noFields;

bool opaqueOf(const FieldValues& f) {
    auto it = f.find("opaque");
    return it != f.end() && it->second.b;
}

// ---- the import job's result: length-prefixed strings, as cmake.edges
const char* header = "jolt ninja.edges 4";

std::string parentOf(const std::string& p) {
    auto slash = p.rfind('/');
    return slash == std::string::npos ? std::string() : p.substr(0, slash);
}

std::string nameOf(const std::string& p) {
    auto slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

// A target's error at evaluation, with opaque = true and a workspace file
// (NINJA-001 rule 14): nothing if every target is in the file.
std::optional<std::string> checkTargets(const Value& file, const std::vector<Value>& targets, const Context& ctx) {
    if (targets.empty() || !ctx.read_file) return std::nullopt;
    const std::string dir = parentOf(file.text);
    auto g = cmake::ninja::Parse(nameOf(file.text), [&](const std::string& rel) -> std::optional<std::string> {
        if (rel.starts_with("/")) return std::nullopt;
        return ctx.read_file(dir.empty() ? rel : dir + "/" + rel);
    });
    if (auto* e = std::get_if<std::string>(&g)) return std::format("{}: {}", dir.empty() ? std::string(".") : dir, *e);
    const auto& graph = std::get<cmake::ninja::Graph>(g);
    const std::string build = JobPath(dir);
    auto clean = [&](const std::string& p) { return filepath::Clean(p.starts_with("/") ? p : build + "/" + p).str(); };
    std::set<std::string> outputs;
    for (const auto& e : graph.edges) {
        for (const auto& o : e.outputs) outputs.insert(clean(o));
    }
    for (const auto& t : targets) {
        if (!outputs.contains(clean(t.Plain()))) return std::format("{} has no target \"{}\"", file.text, t.Plain());
    }
    return std::nullopt;
}

}  // namespace

bool IsPrimitive(const std::string& kind) { return kind == "ninja.import"; }
bool IsCreated(const std::string& kind) { return kind == "ninja.edge" || kind == "ninja"; }

const std::vector<FieldDecl>& Fields(const std::string& kind) {
    if (kind == "ninja.import") return importFields;
    return noFields;
}

std::variant<Command, std::string> Translate(const std::string& kind, const FieldValues& f, const Context& ctx) {
    if (kind != "ninja.import") return std::format("there is no primitive named \"{}\"", kind);
    Command c;
    const Value& file = f.at("file");
    if (file.text.empty() || file.text.ends_with("/")) {
        return std::format("ninja.file \"{}\" of the task \"{}\" names a directory, not a Ninja build file", file.text, ctx.task_name);
    }
    const bool opaque = opaqueOf(f);
    c.inputs = {file};
    if (file.producer.empty()) {
        // A workspace file must exist when it is read (NINJA-001 rule 2).
        if (ctx.read_file && !ctx.read_file(file.text)) {
            return std::format("the Ninja build file \"{}\" of the task \"{}\" doesn't exist", file.text, ctx.task_name);
        }
        if (opaque) {
            if (auto e = checkTargets(file, getList(f, "targets"), ctx)) return std::format("the task \"{}\": {}", ctx.task_name, *e);
            // The opaque job's inputs: every file below the build directory
            // (NINJA-001 rule 13), which the import job passes on.
            const std::string dir = parentOf(file.text);
            if (ctx.files_below) {
                for (const auto& p : ctx.files_below(dir.empty() ? "." : dir)) {
                    if (p != file.text) c.inputs.push_back(Value::Path(p));
                }
            }
        }
    }
    // Runs no command: Jolt reads the file and creates its jobs, whose
    // outputs these stand for (NINJA-001 rule 12).
    c.outputs = {EdgesFile, FilesOutput, OutDir};
    // The opaque job runs ninja, the builtin host program (rule 13).
    if (opaque) c.hosts = {"ninja"};
    c.system_programs = {"/bin/sh"};
    return c;
}

std::string Encode(const Result& r) {
    std::ostringstream o;
    put(o, header);
    put(o, r.opaque ? "1" : "0");
    put(o, r.tree);
    put(o, std::to_string(r.edges.size()));
    for (const auto& e : r.edges) {
        put(o, e.label);
        put(o, e.description);
        put(o, e.depfile);
        put(o, e.msvc_deps ? "msvc" : "");
        put(o, e.msvc_deps_prefix);
        put(o, std::to_string(e.outputs.size()));
        for (const auto& p : e.outputs) put(o, p);
        put(o, std::to_string(e.inputs.size()));
        for (const auto& in : e.inputs) {
            using K = cmake::ninja::FileRef::Kind;
            put(o, in.kind == K::edge ? "e" : in.kind == K::workspace ? "w" : in.kind == K::dependency ? "d" : "s");
            if (in.kind == K::edge) put(o, std::to_string(in.edge));
            put(o, in.path);
        }
        put(o, std::to_string(e.command.size()));
        for (const auto& part : e.command) {
            put(o, part.placeholder ? "p" : "t");
            put(o, part.text);
        }
    }
    put(o, std::to_string(r.files.size()));
    for (const auto& f : r.files) put(o, f);
    return o.str();
}

std::variant<Result, std::string> Decode(const std::string& text) {
    Reader r{text};
    if (r.get() != header) return std::string("its result isn't a list of ninja.edge jobs");
    Result out;
    out.opaque = r.get() == "1";
    out.tree = r.get();
    for (std::size_t k = 0; k < out.tree.size(); k += 3) {
        if (out.tree.compare(k, 2, "..") != 0 || (k + 2 < out.tree.size() && out.tree[k + 2] != '/')) return std::string("its result is damaged");
    }
    for (std::size_t n = r.count(); n > 0 && !r.bad; --n) {
        cmake::ninja::Imported e;
        e.label = r.get();
        e.description = r.get();
        e.depfile = r.get();
        e.msvc_deps = r.get() == "msvc";
        e.msvc_deps_prefix = r.get();
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) e.outputs.push_back(r.get());
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) {
            using K = cmake::ninja::FileRef::Kind;
            std::string kind = r.get();
            cmake::ninja::FileRef ref;
            if (kind == "e") {
                ref.kind = K::edge;
                std::string at = r.get();
                if (at.empty() || at.find_first_not_of("0123456789") != std::string::npos || std::stoul(at) >= out.edges.size()) {
                    r.bad = true;
                    break;
                }
                ref.edge = std::stoul(at);
            } else if (kind == "w") {
                ref.kind = K::workspace;
            } else if (kind == "d") {
                ref.kind = K::dependency;
            } else if (kind != "s") {
                r.bad = true;
                break;
            }
            ref.path = r.get();
            e.inputs.push_back(std::move(ref));
        }
        for (std::size_t m = r.count(); m > 0 && !r.bad; --m) {
            std::string kind = r.get();
            e.command.push_back(cmake::ninja::CommandPart{kind == "p", r.get()});
        }
        out.edges.push_back(std::move(e));
    }
    for (std::size_t n = r.count(); n > 0 && !r.bad; --n) out.files.push_back(r.get());
    if (r.bad) return std::string("its result is damaged");
    return out;
}

Value BuildDirOf(const Value& file) {
    const std::string dir = parentOf(file.text);
    if (file.producer.empty()) return Value::Path(dir.empty() ? "." : dir);
    return Value::Generated(file.producer, dir.empty() ? std::string() : dir + "/");
}

std::optional<Value> SourceAt(const Value& build_dir, const std::string& rel) {
    std::string base = build_dir.text;
    if (base == ".") base.clear();
    while (base.ends_with("/")) base.pop_back();
    const std::string p = filepath::Clean(base.empty() ? rel : base + "/" + rel).str();
    if (p == ".." || p.starts_with("../") || p.starts_with("/") || p == ".") return std::nullopt;
    if (build_dir.producer.empty()) return Value::Path(p);
    return Value::Generated(build_dir.producer, p);
}

std::string ReachedTree(const cmake::ninja::Graph& g, const Value& build_dir, const std::vector<std::string>& roots) {
    std::string base = build_dir.text;
    if (base == ".") base.clear();
    while (base.ends_with("/")) base.pop_back();
    // The build directory's components, of which the tree keeps the first.
    std::vector<std::string> dir;
    for (std::size_t from = 0; !base.empty() && from <= base.size();) {
        const std::size_t slash = std::min(base.find('/', from), base.size());
        dir.push_back(base.substr(from, slash - from));
        from = slash + 1;
    }
    std::size_t keep = dir.size();
    // A path of the workspace or artifact, relative to its root.
    auto reachAt = [&](std::string t) {
        if (t == ".") t.clear();
        std::size_t common = 0;
        for (std::size_t from = 0; common < dir.size() && !t.empty() && from <= t.size(); ++common) {
            const std::size_t slash = std::min(t.find('/', from), t.size());
            if (t.substr(from, slash - from) != dir[common]) break;
            from = slash + 1;
        }
        keep = std::min(keep, common);
    };
    // A path an edge names: through ../, or by an absolute path into the
    // workspace or artifact the build directory is in (one of roots).
    auto reach = [&](const std::string& p) {
        if (p.empty()) return;
        if (p.starts_with("/")) {
            const std::string c = filepath::Clean(p).str();
            for (const auto& r : roots) {
                if (c == r) reachAt("");
                else if (c.size() > r.size() && c.starts_with(r) && c[r.size()] == '/') reachAt(c.substr(r.size() + 1));
                else continue;
                return;
            }
            return;
        }
        const std::string rel = filepath::Clean(p).str();
        if (rel != ".." && !rel.starts_with("../")) return;
        // Only one in the workspace or artifact the build directory is in.
        const std::string t = filepath::Clean(base.empty() ? rel : base + "/" + rel).str();
        if (t == ".." || t.starts_with("../")) return;
        reachAt(t);
    };
    // A command's words, and in each, the path after an option's letters
    // (-I../inc, /I../inc, -I/ws/inc) or after "=" (--sysroot=../s).
    auto reachCommand = [&](const std::string& command) {
        std::size_t i = 0;
        while (i < command.size()) {
            while (i < command.size() && std::isspace(static_cast<unsigned char>(command[i]))) ++i;
            std::size_t end = i;
            while (end < command.size() && !std::isspace(static_cast<unsigned char>(command[end]))) ++end;
            std::string w = command.substr(i, end - i);
            i = end;
            std::erase_if(w, [](char c) { return c == '"' || c == '\'' || c == ';' || c == ')' || c == '('; });
            reach(w);
            if (w.size() > 1 && (w[0] == '-' || w[0] == '/')) {
                std::size_t k = w[0] == '-' && w.size() > 1 && w[1] == '-' ? 2 : 1;
                while (k < w.size() && std::isalpha(static_cast<unsigned char>(w[k]))) ++k;
                if (k > 1 && k < w.size()) reach(w.substr(k));
            }
            if (auto eq = w.find('='); eq != std::string::npos) reach(w.substr(eq + 1));
        }
    };
    for (const auto& e : g.edges) {
        for (const auto& p : e.outputs) reach(p);
        for (const auto& p : e.inputs) reach(p);
        reachCommand(e.command);
    }
    std::string tree;
    for (std::size_t k = keep; k < dir.size(); ++k) tree += tree.empty() ? ".." : "/..";
    return tree;
}

Value TreeOf(const Value& build_dir, const std::string& tree) {
    std::string base = build_dir.text;
    if (base == ".") base.clear();
    while (base.ends_with("/")) base.pop_back();
    std::string p = tree.empty() ? (base.empty() ? std::string(".") : base) : filepath::Clean(base.empty() ? tree : base + "/" + tree).str();
    if (p.starts_with("..")) p = ".";  // not past the workspace's or artifact's root
    if (build_dir.producer.empty()) return Value::Path(p);
    return Value::Generated(build_dir.producer, p == "." ? std::string() : p + "/");
}

std::string JobPath(const std::string& text) {
    const std::string t = filepath::Clean(text.empty() ? std::string(".") : text).str();
    return t == "." ? std::string(JobRoot) : std::string(JobRoot) + "/" + t;
}

std::string JobBuildDir(const Value& build_dir) { return JobPath(build_dir.text); }

std::string StagedPaths(std::string text) {
    // <cache>/jobs/<16 hex digits>-<16 hex digits>/deps (Executor's staging
    // directory); the artifact may come from another machine's job, so the
    // cache's directory isn't known.
    constexpr std::string_view before = "/jobs/", after = "/deps";
    constexpr std::size_t digits = 16, named = 2 * digits + 1;
    auto isJob = [](std::string_view s) {
        for (std::size_t k = 0; k < s.size(); ++k) {
            if (k == digits ? s[k] != '-' : !((s[k] >= '0' && s[k] <= '9') || (s[k] >= 'a' && s[k] <= 'f'))) return false;
        }
        return s.size() == named;
    };
    std::string out;
    std::size_t done = 0;
    for (std::size_t at = 0; (at = text.find(before, at)) != std::string::npos;) {
        const std::size_t name = at + before.size(), end = name + named + after.size();
        if (end > text.size() || !isJob(std::string_view(text).substr(name, named)) || text.compare(name + named, after.size(), after) != 0 ||
            (end < text.size() && (std::isalnum(static_cast<unsigned char>(text[end])) || std::string_view("-_.").contains(text[end])))) {
            at = name;
            continue;
        }
        // Where the path starts: at the first / after what ends a word or
        // joins a path to an option (-I/Users/..., --sysroot=/Users/...).
        std::size_t start = text.find_last_of(" \t\n\"'=,:;|<>()", at);
        start = text.find('/', start == std::string::npos || start < done ? done : start);
        out.append(text, done, start - done).append("/jolt/deps");
        done = at = end;
    }
    if (done == 0) return text;
    return out.append(text, done);
}

std::variant<std::vector<cmake::native::CreatedJob>, std::string> CreatedJobs(const dsl::DeclaredJob& import, const std::string& encoded, bool windows,
                                                                              const Dependency& dependency) {
    auto fileIt = import.fields.find("file");
    if (fileIt == import.fields.end()) return std::format("{}: the import job has no file", import.id);
    const Value file = fileIt->second;
    const Value dir = BuildDirOf(file);
    auto decoded = Decode(encoded);
    if (auto* e = std::get_if<std::string>(&decoded)) return std::format("{}: {}", import.id, *e);
    const Result& r = std::get<Result>(decoded);
    auto id = [&](std::size_t k) { return std::format("{}.{}", import.id, k); };
    // The fields every job it creates has.
    auto common = [&](dsl::DeclaredJob& j, std::size_t k, const std::string& kind) {
        j.id = id(k);
        j.kind = kind;
        j.rule = import.rule;
        j.file = import.file;
        j.pos = import.pos;
        j.hosts = import.hosts;
        j.caps = import.caps;  // its rule's capabilities (SANDBOX-004)
        j.system_programs = {"/bin/sh"};
        j.fields["srcdir"] = dir;
        if (auto env = import.fields.find("env"); env != import.fields.end()) j.fields["env"] = env->second;
    };
    std::map<std::string, std::size_t> place;  // a target's file -> its place in the files artifact
    for (std::size_t k = 0; k < r.files.size(); ++k) place.emplace(std::string(OutDir) + r.files[k], k);
    std::vector<cmake::native::CreatedJob> out;
    if (r.opaque) {
        // One ninja job over the whole file (NINJA-001 rule 13).
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        common(j, 0, "ninja");
        cj.label = nameOf(file.text);
        // Every file below the build directory: those the import job
        // read for a workspace file, or else the directory that holds it.
        if (file.producer.empty()) {
            for (const auto& in : import.inputs) j.inputs.push_back(in);
        } else {
            j.inputs.push_back(dir);
        }
        j.outputs.push_back(OutDir);
        for (const auto& f : r.files) {
            j.outputs.push_back(std::string(OutDir) + f);
            cj.files.emplace_back(place.at(std::string(OutDir) + f), std::string(OutDir) + f);
        }
        j.run = {placeholder("host.ninja"), Value::String("-C"), Value::String(JobBuildDir(dir)), Value::String("-f"),
                 Value::String(nameOf(file.text)), Value::String("-j"), placeholder("cpus")};
        if (auto t = import.fields.find("targets"); t != import.fields.end()) {
            for (const auto& v : t->second.items) j.run.push_back(Value::String(v.Plain()));
        }
        j.resources.cpus = 4;
        out.push_back(std::move(cj));
        return out;
    }
    for (std::size_t k = 0; k < r.edges.size(); ++k) {
        const auto& e = r.edges[k];
        cmake::native::CreatedJob cj;
        dsl::DeclaredJob& j = cj.job;
        common(j, k, "ninja.edge");
        cj.label = e.label;
        for (const auto& p : e.outputs) {
            j.outputs.push_back(std::string(OutDir) + p);
            if (auto it = place.find(std::string(OutDir) + p); it != place.end()) cj.files.emplace_back(it->second, it->first);
        }
        std::vector<Value> deps;  // the files of dependencies' artifacts it reads (rule 6)
        for (const auto& in : e.inputs) {
            using K = cmake::ninja::FileRef::Kind;
            if (in.kind == K::edge) {
                j.inputs.push_back(Value::Generated(id(in.edge), std::string(OutDir) + in.path));
            } else if (in.kind == K::dependency) {
                auto v = dependency ? dependency(in.path) : std::nullopt;
                if (!v) return std::format("{}: the edge \"{}\" reads \"{}\", which no dependency's artifact holds", import.id, e.label, in.path);
                j.inputs.push_back(*v);
                deps.push_back(*v);
            } else if (in.kind == K::workspace) {
                j.inputs.push_back(Value::Path(in.path));
            } else if (auto at = SourceAt(dir, in.path)) {
                j.inputs.push_back(*at);
            } else {
                return std::format("{}: the edge \"{}\" reads \"{}\", which is outside the build directory's location", import.id, e.label, in.path);
            }
        }
        // Its command, as Ninja runs it (NINJA-001 rule 7).
        Value cmd = Value::String("");
        for (const auto& part : e.command) cmd.segments.push_back(Segment{part.placeholder ? Segment::Kind::placeholder : Segment::Kind::text, part.text});
        if (windows) j.run = {std::move(cmd)};
        else j.run = {Value::String("/bin/sh"), Value::String("-c"), std::move(cmd)};
        if (!deps.empty()) j.fields["dependencies"] = Value::List(std::move(deps));
        j.fields["description"] = Value::String(e.description);
        j.fields["depfile"] = Value::String(e.depfile);
        // A compile's candidate headers are the files of the tree the build
        // file's relative paths reach (rule 9).
        if (!e.depfile.empty() || e.msvc_deps) j.fields["tree"] = TreeOf(dir, r.tree);
        // deps = msvc: the headers its output names count (rule 9).
        if (e.msvc_deps) {
            j.fields["deps"] = Value::String("msvc");
            if (!e.msvc_deps_prefix.empty()) j.fields["msvc_deps_prefix"] = Value::String(e.msvc_deps_prefix);
        }
        out.push_back(std::move(cj));
    }
    return out;
}

}  // namespace jolt::ninja

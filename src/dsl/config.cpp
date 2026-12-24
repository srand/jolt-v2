#include "dsl/config.hpp"
#include "dotnet/nuget.hpp"
#include "files/paths.hpp"

#include "dsl/eval.hpp"
#include "dsl/lexer.hpp"
#include "dsl/task.hpp"
#include "java/maven.hpp"

#include <algorithm>
#include <format>
#include <set>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#if defined(_WIN32)
#include "ident/msvc.hpp"
#include "ident/nix.hpp"
#endif

namespace jolt::dsl {

const std::vector<std::string>& KnownOses() {
    static const std::vector<std::string> v{"linux", "macos", "windows", "none"};
    return v;
}
const std::vector<std::string>& KnownArches() {
    static const std::vector<std::string> v{"amd64", "arm64", "armv6m", "armv7m", "armv7em",
                                            "armv8m.main", "riscv32", "riscv64", "xtensa"};
    return v;
}
const std::vector<std::string>& KnownToolchains() {
    static const std::vector<std::string> v{"gcc", "clang", "msvc"};
    return v;
}

const Toolchains& BuiltinToolchains() {
    static const Toolchains v = [] {
        Toolchains t;
        for (const char* k : {"gcc", "clang", "msvc", "go", "rust", "zig", "python", "perl", "java", "dotnet", "node"}) {
            Toolchain b;
            b.name = b.kind = k;
            t.emplace(k, std::move(b));
        }
        return t;
    }();
    return v;
}

bool ToolchainVersionMatches(const std::string& wanted, const std::string& found) {
    if (wanted.empty() || wanted == found) return true;
    return found.starts_with(wanted) && found.size() > wanted.size() && found[wanted.size()] == '.';
}

const Toolchain* Config::CxxToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "C/C++") return &t;
    }
    // A configuration made with only its toolchain attribute, as a worker
    // makes one for a job (DIST-001): the builtin toolchain of that kind.
    if (auto a = attrs.find("toolchain"); toolchains.empty() && a != attrs.end() && a->second.IsPlainString()) {
        auto b = BuiltinToolchains().find(a->second.Plain());
        if (b != BuiltinToolchains().end() && b->second.Language() == "C/C++") return &b->second;
    }
    return nullptr;
}

const Toolchain* Config::GoToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "go") return &t;
    }
    return nullptr;
}

const Toolchain* Config::RustToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "rust") return &t;
    }
    return nullptr;
}

const Toolchain* Config::ZigToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "zig") return &t;
    }
    return nullptr;
}

const Toolchain* Config::PythonToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "python") return &t;
    }
    return nullptr;
}

const Toolchain* Config::PerlToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "perl") return &t;
    }
    return nullptr;
}

const Toolchain* Config::DotnetToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "dotnet") return &t;
    }
    return nullptr;
}

const Toolchain* Config::NodeToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "node") return &t;
    }
    return nullptr;
}

const Toolchain* Config::JavaToolchain() const {
    for (const auto& t : toolchains) {
        if (t.Language() == "java") return &t;
    }
    return nullptr;
}

const Toolchain& Config::PerlToolchainOrBuiltin() const {
    if (const Toolchain* t = PerlToolchain()) return *t;
    return BuiltinToolchains().at("perl");
}

namespace {

struct Fail {
    Error err;
};

std::string joinQuoted(const std::vector<std::string>& v) {
    std::string s;
    for (std::size_t k = 0; k < v.size(); ++k) {
        if (k) s += k + 1 == v.size() ? " or " : ", ";
        s += "\"" + v[k] + "\"";
    }
    return s;
}

// The names of the toolchains there are, for an error naming an unknown one.
std::string toolchainNames(const Toolchains& t) {
    std::vector<std::string> names;
    for (const auto& [n, _] : t) names.push_back(n);
    return joinQuoted(names);
}

// Resolves the definitions' bases and checks their settings (DSL-023).
class ToolchainResolver {
public:
    explicit ToolchainResolver(const std::vector<ToolchainDef>& defs) : out_(BuiltinToolchains()) {
        for (const auto& d : defs) {
            if (out_.contains(d.name)) {
                fail(d, d.pos, std::format("the toolchain \"{}\" is builtin; a definition needs another name", d.name));
            }
            if (auto [it, added] = defs_.emplace(d.name, &d); !added) {
                const ToolchainDef& a = *it->second;
                fail(d, d.pos, std::format("the toolchain \"{}\" is defined twice: at {} line {} and {} line {}", d.name, a.file, a.pos.line, d.file,
                                           d.pos.line));
            }
            order_.push_back(&d);
        }
    }

    Toolchains Resolve() {
        for (const ToolchainDef* d : order_) resolve(*d);
        return out_;
    }

private:
    Toolchains out_;
    std::map<std::string, const ToolchainDef*> defs_;
    std::vector<const ToolchainDef*> order_;
    std::vector<std::string> chain_;  // the definitions being resolved, outermost first

    [[noreturn]] static void fail(const ToolchainDef& d, Pos pos, std::string msg) { throw Fail{Error{d.file, pos, std::move(msg)}}; }

    // Every toolchain name there is: builtin and defined.
    std::string allNames() const {
        Toolchains all = BuiltinToolchains();
        for (const auto& [n, d] : defs_) all.emplace(n, Toolchain{});
        return toolchainNames(all);
    }

    // A dotnet toolchain's packages, target framework, source and lock
    // (DOTNET-001 rule 5): an error names the definition, the entry or
    // setting and its location.
    static void checkDotnet(const ToolchainDef& d, const Toolchain& t) {
        auto at = [&](const Toolchain::DotnetSetting& s) { return s.file.empty() ? std::pair{d.file, d.pos} : std::pair{s.file, s.pos}; };
        auto failAt = [&](const Toolchain::DotnetSetting& s, std::string msg) {
            auto [file, pos] = at(s);
            throw Fail{Error{file, pos, std::move(msg)}};
        };
        std::map<std::string, std::string> ids;  // lower case -> the entry
        for (const auto& entry : t.nuget_packages) {
            auto p = dotnet::ParsePackageSpec(entry);
            if (auto* e = std::get_if<std::string>(&p)) {
                failAt(t.nuget_packages_at, std::format("the toolchain \"{}\" has the package \"{}\": {}", t.name, entry, *e));
            }
            const auto& spec = std::get<dotnet::PackageSpec>(p);
            auto [it, added] = ids.emplace(dotnet::Lower(spec.id), entry);
            if (!added) {
                failAt(t.nuget_packages_at, std::format("the toolchain \"{}\" has two packages with the ID {}: \"{}\" and \"{}\"", t.name, spec.id,
                                                        it->second, entry));
            }
        }
        if (!t.nuget_packages.empty() && t.lock.empty()) {
            failAt(t.nuget_packages_at, std::format("the toolchain \"{}\" sets packages without lock, the lock file that jolt generate nuget.lock writes, "
                                                    "as lock = \"nuget.lock\"",
                                                    t.name));
        }
        if (!t.nuget_packages.empty() && t.target_framework.empty()) {
            failAt(t.nuget_packages_at, std::format("the toolchain \"{}\" sets packages without target_framework, the framework they are "
                                                    "resolved for, as target_framework = \"net8.0\"",
                                                    t.name));
        }
        if (!t.lock.empty() && t.nuget_packages.empty()) {
            failAt(t.lock_at, std::format("the toolchain \"{}\" sets lock without packages", t.name));
        }
        if (!t.target_framework.empty() && !dotnet::ValidTargetFramework(t.target_framework)) {
            failAt(t.target_framework_at, std::format("the toolchain \"{}\" has target_framework \"{}\", which isn't net<major>.<minor> of .NET 5 "
                                                      "or later, as net8.0",
                                                      t.name, t.target_framework));
        }
        if (!t.source.empty() && !t.source.starts_with("https://")) {
            failAt(t.source_at, std::format("the toolchain \"{}\" has source \"{}\", which isn't an https URL", t.name, t.source));
        }
    }

    const Toolchain& resolve(const ToolchainDef& d) {
        if (auto it = out_.find(d.name); it != out_.end()) return it->second;
        chain_.push_back(d.name);
        if (auto from = std::find(chain_.begin(), chain_.end(), d.base); from != chain_.end()) {
            std::string cycle;
            for (auto it = from; it != chain_.end(); ++it) cycle += std::format("\"{}\" -> ", *it);
            fail(d, d.base_pos, std::format("a cycle of toolchains based on each other: {}\"{}\"", cycle, d.base));
        }
        Toolchain t;
        if (auto b = out_.find(d.base); b != out_.end()) {
            t = b->second;
        } else if (auto def = defs_.find(d.base); def != defs_.end()) {
            t = resolve(*def->second);
        } else {
            fail(d, d.base_pos, std::format("the toolchain \"{}\" is based on \"{}\", which isn't a toolchain; the toolchains are {}", d.name, d.base,
                                            allNames()));
        }
        t.name = d.name;
        t.file = d.file;
        t.pos = d.pos;
        for (const auto& [key, s] : d.settings) {
            // target only for rust (RUST-001) and zig (ZIG-001); packages
            // only for python (PYTHON-001); modules only for perl
            // (PERL-001); artifacts, boms, exclusions, repository and lock
            // only for java (JAVA-001); task for the C/C++ kinds, python,
            // perl, java, dotnet and node (NODE-001 rule 2); the drivers
            // only for the C/C++ kinds;
            // clang_tidy for gcc and clang (CXX-010).
            const bool python = t.kind == "python";
            const bool perl = t.kind == "perl";
            const bool java = t.kind == "java";
            const bool dotnet = t.kind == "dotnet";  // DOTNET-001 rule 5
            const bool node = t.kind == "node";      // NODE-001 rule 2
            const bool javaKey = key == "artifacts" || key == "boms" || key == "exclusions" || key == "repository" || (key == "lock" && !dotnet);
            const bool dotnetKey = key == "target_framework" || key == "source" || (key == "lock" && !java);
            const bool cxxKind = t.kind != "go" && t.kind != "rust" && t.kind != "zig" && !python && !perl && !java && !dotnet && !node;
            bool applies = key == "version" || (key == "packages" && (s.is_list ? dotnet : python)) || (key == "modules" && perl) ||
                           (javaKey && java) || (dotnetKey && dotnet) || (key == "task" && (python || perl || java || dotnet || node)) ||
                           (key == "target" ? t.kind == "rust" || t.kind == "zig"
                                            : key != "packages" && key != "modules" && !javaKey && !dotnetKey && cxxKind &&
                                                  (key == "task" || (key == "cl" ? t.kind == "msvc" : t.kind != "msvc")));
            if (!applies) {
                fail(d, s.pos, std::format("the toolchain \"{}\" sets {}, which doesn't apply to a {} toolchain; {}", d.name, key, t.kind,
                                           t.kind == "go"      ? std::string("a go toolchain sets only version")
                                           : t.kind == "rust" ? std::string("a rust toolchain sets version or target")
                                           : t.kind == "zig"  ? std::string("a zig toolchain sets version or target")
                                           : python           ? std::string("a python toolchain sets version, packages (a file) or task")
                                           : perl             ? std::string("a perl toolchain sets version, modules or task")
                                           : java ? std::string("a java toolchain sets version, task, artifacts, boms, exclusions, repository or lock")
                                           : node ? std::string("a node toolchain sets version or task")
                                           : dotnet ? std::string("a dotnet toolchain sets version, task, packages (a list of <id>/<version>), "
                                                                  "target_framework, source or lock")
                                           : t.kind == "msvc" ? std::string("an msvc toolchain sets version, cl or task")
                                                              : std::format("a {} toolchain sets version, cc, cxx, clang_tidy or task", t.kind)));
            }
            if (dotnet && (key == "packages" || dotnetKey)) {
                const Toolchain::DotnetSetting at{d.file, s.pos};
                if (key == "packages") {
                    t.nuget_packages = s.list;
                    t.nuget_packages_at = at;
                } else if (key == "target_framework") {
                    t.target_framework = s.value;
                    t.target_framework_at = at;
                } else if (key == "source") {
                    t.source = s.value;
                    t.source_at = at;
                } else {
                    t.lock = s.value;
                    t.lock_at = at;
                    t.lock_file = d.file;
                    t.lock_pos = s.pos;
                }
                continue;
            }
            if (key == "packages") {
                t.packages = s.value;
                t.packages_file = d.file;
                t.packages_pos = s.pos;
                continue;
            }
            if (key == "modules") {
                t.modules = s.value;
                t.modules_file = d.file;
                t.modules_pos = s.pos;
                continue;
            }
            // A java toolchain's Maven artifacts (JAVA-001 rule 4).
            if (key == "artifacts" || key == "boms" || key == "exclusions") {
                Toolchain::Entries& to = key == "artifacts" ? t.artifacts : key == "boms" ? t.boms : t.exclusions;
                to.list = s.list;
                to.pos = s.list_pos;
                to.file = d.file;
                to.at = s.pos;
                continue;
            }
            if (key == "repository") {
                t.repository = s.value;
                t.repository_file = d.file;
                t.repository_pos = s.pos;
                continue;
            }
            if (key == "lock") {
                t.lock = s.value;
                t.lock_file = d.file;
                t.lock_pos = s.pos;
                continue;
            }
            std::string* to = key == "version" ? &t.version
                              : key == "cc"    ? &t.cc
                              : key == "cxx"   ? &t.cxx
                              : key == "cl"    ? &t.cl
                              : key == "clang_tidy" ? &t.clang_tidy
                              : key == "target" ? &t.target
                                                : &t.task;
            *to = s.value;
        }
        // A java toolchain's artifacts, boms, exclusions, repository and
        // lock, as they are with what it inherits (JAVA-001 rule 4): each
        // error names the definition, the entry and its location.
        if (t.kind == "java") {
            auto failIn = [&](const Toolchain::Entries& e, std::size_t k, const std::string& msg) {
                throw Fail{Error{e.file, k < e.pos.size() ? e.pos[k] : e.at, std::format("the toolchain \"{}\": {}", d.name, msg)}};
            };
            if (auto e = java::CheckEntries(t.artifacts.list, t.boms.list, t.exclusions.list)) {
                failIn(e->list == 0 ? t.artifacts : e->list == 1 ? t.boms : t.exclusions, e->index, e->message);
            }
            if ((!t.artifacts.list.empty() || !t.boms.list.empty()) && t.lock.empty()) {
                const Toolchain::Entries& e = t.artifacts.list.empty() ? t.boms : t.artifacts;
                throw Fail{Error{e.file, e.at, std::format("the toolchain \"{}\" sets {} but no lock; set lock = \"maven.lock\" and run jolt generate maven.lock {}", d.name,
                                                           t.artifacts.list.empty() ? "boms" : "artifacts", d.name)}};
            }
            if (!t.lock.empty() && t.artifacts.list.empty()) {
                throw Fail{Error{t.lock_file, t.lock_pos, std::format("the toolchain \"{}\" sets lock but no artifacts", d.name)}};
            }
            if (!t.repository.empty() && !java::HttpsUrl(t.repository)) {
                throw Fail{Error{t.repository_file, t.repository_pos,
                                 std::format("the toolchain \"{}\" has the repository \"{}\", which isn't an https:// URL", d.name, t.repository)}};
            }
        }
        // The task decides the drivers, and their version (DSL-016).
        if (!t.task.empty()) {
            for (auto [key, v] : {std::pair{"version", &t.version}, std::pair{"cc", &t.cc}, std::pair{"cxx", &t.cxx}, std::pair{"cl", &t.cl},
                                  std::pair{"clang_tidy", &t.clang_tidy}}) {
                if (v->empty()) continue;
                auto own = d.settings.find(key);
                auto task = d.settings.find("task");
                Pos at = own != d.settings.end() ? own->second.pos : task != d.settings.end() ? task->second.pos : d.pos;
                fail(d, at, std::format("the toolchain \"{}\" has both task and {}{}: the task decides its drivers, so a toolchain provided by a task "
                                        "sets neither version nor drivers (nor clang_tidy, which its export toolchain names)",
                                        d.name, key, own == d.settings.end() || task == d.settings.end() ? ", one of them from its base" : ""));
            }
        }
        if (t.kind == "dotnet") checkDotnet(d, t);
        chain_.pop_back();
        return out_.emplace(d.name, std::move(t)).first->second;
    }
};

std::string joined(const std::vector<std::string>& parts) {
    std::string s;
    for (std::size_t k = 0; k < parts.size(); ++k) s += (k ? "." : "") + parts[k];
    return s;
}

// The dotted name of a name or member expression, or "" if it isn't one.
std::string dottedName(const Expr& e) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
    if (e.kind == Expr::Kind::member) {
        std::string base = dottedName(*e.args[0]);
        return base.empty() ? base : base + "." + e.text;
    }
    return {};
}

class Loader {
public:
    Loader(const File& f, const Toolchains& toolchains) : f_(f), toolchains_(toolchains), ctx_{f.path, {}, nullptr} {}

    std::map<std::string, Config> Load() {
        std::vector<std::string> order;
        for (const auto& s : f_.stmts) {
            if (s.kind != Stmt::Kind::block || s.keyword != "config") continue;
            const std::string name = s.label ? dottedName(*s.label) : std::string();
            if (name.empty()) fail(s.pos, "a configuration needs a name: config <name> { ... }");
            // Parts of letters, digits, _ and - joined by "." (DSL-005).
            if (auto bad = BadNamePart(name, true)) fail(s.pos, BadNameMessage("configuration", name, *bad, true));
            if (name == "host") fail(s.label->pos, "host is the builtin configuration of the client machine; choose another name");
            if (name == "exec") fail(s.label->pos, "exec is reserved for the execution platform (@exec) and can't name a configuration");  // DSL-007
            // Jolt names the execution platform of a configuration <name>.exec (DSL-005).
            if (name.ends_with(".exec")) {
                fail(s.label->pos, std::format("the configuration name \"{}\" ends in exec, which is reserved: Jolt names the execution platform of a "
                                               "configuration <name>.exec",
                                               name));
            }
            if (auto it = stmts_.find(name); it != stmts_.end()) {
                fail(s.label->pos, std::format("the configuration \"{}\" is also defined on line {}", name, it->second->pos.line));
            }
            stmts_.emplace(name, &s);
            order.push_back(name);
        }
        // The names each own attribute is given, in any config block: its
        // enum type (DSL-041 rule 14).
        for (const auto& name : order) {
            for (const auto& st : stmts_.at(name)->body->stmts) {
                if (st.kind != Stmt::Kind::assign || st.op != "=" || !st.value) continue;
                const std::string attr = joined(st.target);
                if (!ownAttribute(attr)) continue;
                auto add = [&](const Expr& e) {
                    if (!bareName(e)) return;
                    auto& names = names_[attr];
                    if (!names) names = std::make_shared<std::vector<std::string>>();
                    if (std::find(names->begin(), names->end(), e.text) == names->end()) names->push_back(e.text);
                };
                add(*st.value);
                if (st.value->kind == Expr::Kind::list) {
                    for (const auto& a : st.value->args) add(*a);
                }
            }
        }
        // Each with the lines it inherits from its bases (DSL-035), in
        // any order of the config blocks.
        std::map<std::string, Config> out;
        for (const auto& name : order) out.emplace(name, resolve(name).c);
        checkRoots(out);
        // Python jobs in an image run the image's python3 (PYTHON-001 rule
        // 12, DSL-025 rule 3).
        for (const auto& [name, c] : out) {
            const Toolchain* py = c.PythonToolchain();
            if (!c.root || !py) continue;
            fail(c.root->pos, std::format("the configuration \"{}\" has root = task {} and names the python toolchain \"{}\": python jobs in a "
                                          "configuration with an image root run the image's python3, so it names no python toolchain",
                                          name, c.root->task, py->name));
        }
        // Perl jobs in an image run the image's perl (PERL-001 rule 11).
        for (const auto& [name, c] : out) {
            const Toolchain* pl = c.PerlToolchain();
            if (!c.root || !pl) continue;
            fail(c.root->pos, std::format("the configuration \"{}\" has root = task {} and names the perl toolchain \"{}\": jobs that use perl in a "
                                          "configuration with an image root run the image's perl, so it names no perl toolchain",
                                          name, c.root->task, pl->name));
        }
        return out;
    }

private:
    const File& f_;
    const Toolchains& toolchains_;
    EvalContext ctx_;

    // A configuration as its config block, and those of its bases
    // (DSL-035), define it, and whether one of them has an exec block.
    struct Resolved {
        Config c;
        bool has_exec = false;
    };
    std::map<std::string, const Stmt*> stmts_;  // the config blocks, by name
    // The names an own attribute is given in the config blocks, in the
    // order they are first written: its enum type (DSL-041 rule 14).
    std::map<std::string, std::shared_ptr<std::vector<std::string>>> names_;

    // An attribute of the workspace's own: not one Jolt gives a meaning
    // (DSL-005 rule 4).
    static bool ownAttribute(const std::string& attr) {
        return attr != "os" && attr != "arch" && attr != "toolchain" && attr != "toolchain.version" && attr != "toolchain.task" && attr != "root" &&
               attr != "sysroot";
    }
    // A value written as a single identifier.
    static bool bareName(const Expr& e) { return e.kind == Expr::Kind::name && e.parts.empty(); }

    Value evaluated(const Expr& e) const {
        auto r = Evaluate(e, Scope(), ctx_);
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        return std::get<Value>(r);
    }
    // The value of the own attribute attr: a single identifier, alone or
    // as an element of a list written in place, is the value of that name
    // of the attribute's enum type (DSL-041 rule 14); anything else is
    // evaluated as it is anywhere, where an identifier names nothing.
    Value ownValue(const std::string& attr, const Expr& e) const {
        auto it = names_.find(attr);
        if (it == names_.end()) return evaluated(e);
        const std::shared_ptr<const std::vector<std::string>> names = it->second;
        if (bareName(e)) return Value::Enum(e.text, names);
        if (e.kind != Expr::Kind::list || std::none_of(e.args.begin(), e.args.end(), [](const auto& a) { return bareName(*a); })) return evaluated(e);
        std::vector<Value> items;
        for (const auto& a : e.args) {
            if (bareName(*a)) {
                items.push_back(Value::Enum(a->text, names));
                continue;
            }
            Value v = evaluated(*a);
            if (v.IsNone()) fail(a->pos, "the value is none, and an element of a list needs a value; test it with != none, or give a fallback with ??");
            items.push_back(std::move(v));
        }
        return Value::List(std::move(items));
    }
    std::map<std::string, Resolved> resolved_;
    std::vector<std::string> chain_;  // the configurations being resolved, outermost first

    // The configuration name, with what it inherits from its base, the
    // chain applied from the first base (DSL-035).
    const Resolved& resolve(const std::string& name) {
        if (auto it = resolved_.find(name); it != resolved_.end()) return it->second;
        const Stmt& s = *stmts_.at(name);
        chain_.push_back(name);
        Resolved r;
        if (s.base) {
            const std::string base = dottedName(*s.base);
            const Pos at = s.base->pos;
            if (base.empty()) fail(at, std::format("the base of the configuration \"{}\" is the name of a configuration: config <name> : <base> {{ ... }}", name));
            if (base == "host") {
                fail(at, std::format("the configuration \"{}\" is based on host, but host is the builtin configuration of the client's machine and "
                                     "can't be a base",
                                     name));
            }
            if (base == "exec" || base.ends_with(".exec")) {
                fail(at, std::format("the configuration \"{}\" is based on \"{}\", but exec names an execution platform, which can't be a base",
                                     name, base));
            }
            if (auto from = std::find(chain_.begin(), chain_.end(), base); from != chain_.end()) {
                std::string cycle;
                for (auto it = from; it != chain_.end(); ++it) cycle += std::format("\"{}\" ({} line {}) -> ", *it, f_.path, stmts_.at(*it)->pos.line);
                fail(at, std::format("a cycle of configurations based on each other: {}\"{}\"", cycle, base));
            }
            if (!stmts_.contains(base)) {
                std::vector<std::string> names;
                for (const auto& [n, _] : stmts_) names.push_back(n);
                fail(at, std::format("the configuration \"{}\" is based on \"{}\", but there is no configuration named \"{}\"; the configurations are {}",
                                     name, base, base, joinQuoted(names)));
            }
            r = resolve(base);
        }
        config(s, name, r);
        chain_.pop_back();
        return resolved_.emplace(name, std::move(r)).first->second;
    }

    // toolchain = "<name>" or a list of names, at most one of each language
    // (DSL-005, DSL-023).
    std::vector<Toolchain> toolchainsOf(const Stmt& s, const std::string& cfg) const {
        auto r = Evaluate(*s.value, Scope(), ctx_);
        if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
        const Value v = std::get<Value>(r);
        std::vector<Value> names;
        if (v.kind == Value::Kind::list) {
            names = v.items;
            if (names.empty()) fail(s.value->pos, std::format("the configuration \"{}\" has an empty toolchain list; it names at least one toolchain", cfg));
        } else {
            names.push_back(v);
        }
        std::vector<Toolchain> out;
        for (const auto& n : names) {
            if (!n.IsPlainString()) {
                fail(s.value->pos, std::format("the configuration \"{}\" has toolchain = {}; toolchain is the name of a toolchain, or a list of names",
                                               cfg, v.String()));
            }
            auto it = toolchains_.find(n.Plain());
            if (it == toolchains_.end()) {
                fail(s.value->pos, std::format("the configuration \"{}\" has toolchain = \"{}\", but there is no toolchain named \"{}\"; the toolchains "
                                               "are {}",
                                               cfg, n.Plain(), n.Plain(), toolchainNames(toolchains_)));
            }
            for (const auto& o : out) {
                if (o.Language() != it->second.Language()) continue;
                fail(s.value->pos, std::format("the configuration \"{}\" names two {} toolchains, \"{}\" and \"{}\"; it names at most one toolchain of "
                                               "each language",
                                               cfg, o.Language(), o.name, it->second.name));
            }
            out.push_back(it->second);
        }
        return out;
    }

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{f_.path, pos, std::move(msg)}}; }

    // The configurations that root tasks are built in exist, and none is
    // built, directly or through other roots, in the configuration whose
    // root it is (SANDBOX-008).
    void checkRoots(const std::map<std::string, Config>& configs) const {
        for (const auto& [name, c] : configs) {
            if (!c.root || c.root->config == "host" || configs.contains(c.root->config)) continue;
            fail(c.root->pos, std::format("the configuration \"{}\" has root = task {}@{}, but there is no configuration named \"{}\"", name,
                                          c.root->task, c.root->config, c.root->config));
        }
        for (const auto& [name, c] : configs) {
            std::vector<std::string> chain{name};
            for (const Config* at = &c; at->root && at->root->config != "host";) {
                const std::string next = at->root->config;
                if (next == name) {
                    std::string path;
                    for (const auto& n : chain) path += std::format("\"{}\", whose root task is built in ", n);
                    fail(c.root->pos, std::format("the root tasks of the configurations form a cycle: {}\"{}\"; a root task is built outside the "
                                                  "configurations whose jobs run in its image",
                                                  path, name));
                }
                if (std::find(chain.begin(), chain.end(), next) != chain.end()) break;  // a cycle that doesn't include name
                chain.push_back(next);
                at = &configs.at(next);
            }
        }
    }

    // A use preset.<name> line of a config or exec block (DSL-027); none for
    // another statement. Another use line, or one with a block, is an error.
    std::optional<Config::PresetUse> presetUse(const Stmt& s) const {
        if (s.kind != Stmt::Kind::use) return std::nullopt;
        auto name = UsedPreset(s);
        if (!name || s.body || !s.result.empty()) {
            fail(s.pos, std::format("\"use {}\" isn't allowed in a configuration, which uses only presets, as use preset.release",
                                    joined(s.target)));
        }
        return Config::PresetUse{*name, f_.path, s.pos, s.final_};
    }

    std::string fixed(const Stmt& s, const std::string& cfg, const std::string& attr, const std::vector<std::string>& known) const {
        // os = none is os = "none", a bare-metal configuration (DSL-033).
        const ValueType t = attr == "os" ? ValueType::Optional(ValueType::Of(ValueType::Kind::string)) : ValueType::Of(ValueType::Kind::string);
        auto r = Evaluate(*s.value, Scope(), ctx_, t);
        if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
        Value v = std::get<Value>(r);
        if (v.IsNone()) v = Value::String("none");
        std::string val = v.Plain();
        if (!v.IsPlainString() || std::find(known.begin(), known.end(), val) == known.end()) {
            fail(s.value->pos, std::format("the configuration \"{}\" has {} = \"{}\"; {} is one of {}", cfg, attr, val, attr,
                                           joinQuoted(known)));
        }
        return val;
    }

    // Applies the config block s of the configuration name to r, which
    // holds what it inherits from its base, if it has one (DSL-035): its
    // attributes replace the inherited ones, its use preset lines come
    // after the inherited ones, and its exec block amends the inherited one.
    void config(const Stmt& s, const std::string& name, Resolved& r) {
        Config& c = r.c;
        const bool inherited_exec = r.has_exec;
        c.name = name;
        c.pos = s.pos;
        bool has_exec = false;
        std::set<std::string> own;  // the attributes the block sets
        for (const auto& st : s.body->stmts) {
            if (st.kind == Stmt::Kind::block && st.keyword == "exec" && !st.label) {
                if (has_exec) fail(st.pos, std::format("the configuration \"{}\" has more than one exec block", name));
                has_exec = true;
                std::string os = inherited_exec ? c.exec_os : std::string(), arch = inherited_exec ? c.exec_arch : std::string();
                for (const auto& e : st.body->stmts) {
                    // Its execution platform's presets (DSL-027).
                    if (auto p = presetUse(e)) {
                        c.exec_presets.push_back(*p);
                        continue;
                    }
                    if (e.kind != Stmt::Kind::assign || e.op != "=" || e.target.size() != 1 ||
                        (e.target[0] != "os" && e.target[0] != "arch")) {
                        fail(e.pos, "an exec block sets only os and arch, and may use presets with use preset.<name>");
                    }
                    if (e.target[0] == "os") os = fixed(e, name, "exec os", KnownOses());
                    else arch = fixed(e, name, "exec arch", KnownArches());
                }
                if (os.empty() || arch.empty()) fail(st.pos, std::format("the exec block of \"{}\" must set both os and arch", name));
                if (os == "none") fail(st.pos, std::format("the exec block of \"{}\" must name an OS that runs jobs, not none", name));
                c.exec_os = os;
                c.exec_arch = arch;
                continue;
            }
            // The presets every task built in it gets (DSL-027).
            if (auto p = presetUse(st)) {
                c.presets.push_back(*p);
                continue;
            }
            if (st.kind != Stmt::Kind::assign || st.op != "=") {
                fail(st.pos, "a configuration holds attributes, written as name = value, use preset.<name> lines and an optional exec block");
            }
            std::string attr = joined(st.target);
            if (!own.insert(attr).second) fail(st.pos, std::format("the attribute \"{}\" is set twice", attr));
            if (attr == "os") {
                c.attrs[attr] = Value::String(fixed(st, name, "os", KnownOses()));
            } else if (attr == "arch") {
                c.attrs[attr] = Value::String(fixed(st, name, "arch", KnownArches()));
            } else if (attr == "toolchain") {
                // It replaces the inherited toolchains, all of them (DSL-035).
                c.toolchains = toolchainsOf(st, name);
                c.attrs.erase(attr);
                // config.toolchain is the kind of its C/C++ toolchain (DSL-013).
                if (const Toolchain* t = c.CxxToolchain()) c.attrs[attr] = Value::String(t->kind);
            } else if (attr == "toolchain.version" || attr == "toolchain.task") {
                // Replaced by toolchain definitions (DSL-023).
                std::string setting = attr.substr(10);
                fail(st.pos, std::format("the configuration \"{}\" sets {}, which a toolchain definition holds now: define a toolchain with {} instead, "
                                         "as toolchain {} in a *.rules file of the rules directory, and name it in toolchain",
                                         name, attr, setting, setting == "version" ? "gcc13 : gcc { version = \"13\" }" : "sdk : gcc { task = sdk-task }"));
            } else if (attr == "root") {
                // root = task <task>[@<config>] (SANDBOX-008).
                auto r = Evaluate(*st.value, Scope(), ctx_);
                if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
                const Value v = std::get<Value>(r);
                if (v.kind != Value::Kind::tool || v.b) {
                    fail(st.value->pos, std::format("the configuration \"{}\" has root = {}; root names the task whose image its jobs run in: root = task "
                                                    "<task>[@<config>]",
                                                    name, v.String()));
                }
                if (v.producer == "exec") {
                    fail(st.value->pos, std::format("the configuration \"{}\" has root = task {}@exec; a root task is built in a configuration that "
                                                    "@<config> names, or else in host",
                                                    name, v.text));
                }
                c.root = Config::Root{v.text, v.producer.empty() ? std::string("host") : v.producer, st.pos};
                c.attrs[attr] = v;
            } else {
                c.attrs[attr] = ownAttribute(attr) ? ownValue(attr, *st.value) : evaluated(*st.value);
            }
        }
        // Required, unless the base has them (DSL-035).
        for (const char* req : {"os", "arch", "toolchain"}) {
            if (std::string_view(req) == "toolchain" ? c.toolchains.empty() : !c.attrs.contains(req)) fail(s.pos, std::format("the configuration \"{}\" has no {}; os, arch and toolchain are required", name, req));
        }
        std::string os = c.attrs["os"].Plain();
        if (!has_exec && !inherited_exec) {
            if (os == "none") fail(s.pos, std::format("the configuration \"{}\" has os = \"none\", so an exec block is required", name));
            c.exec_os = os;
            c.exec_arch = c.attrs["arch"].Plain();
        }
        r.has_exec = has_exec || inherited_exec;
    }
};

std::string machineOs() {
#if defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#else
    return "none";
#endif
}

std::string machineArch() {
#if defined(__x86_64__) || defined(_M_X64)
    return "amd64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "none";
#endif
}

// The first executable named name on path, a PATH value (Linux and
// macOS).
[[maybe_unused]] std::optional<std::string> onPath(const std::string& name, const std::string& p) {
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        if (colon > k) {
            std::string cand = jolt::paths::Join(std::string_view(p).substr(k, colon - k), name).str();
            if (auto [fi, err] = gopp::os::Stat(cand); !err && fi->Mode().IsRegular()) return cand;
        }
        k = colon + 1;
    }
    return std::nullopt;
}

}  // namespace

std::variant<std::map<std::string, Config>, Error> LoadConfigs(const File& workspace, const Toolchains& toolchains) {
    try {
        return Loader(workspace, toolchains).Load();
    } catch (const Fail& e) {
        return e.err;
    }
}

std::variant<Toolchains, Error> ResolveToolchains(const std::vector<ToolchainDef>& defs) {
    try {
        return ToolchainResolver(defs).Resolve();
    } catch (const Fail& e) {
        return e.err;
    }
}

std::variant<Config, std::string> HostConfig() {
    return HostConfig(gopp::os::Getenv("PATH").str());
}

std::variant<Config, std::string> HostConfig(const std::string& path) {
    Config c;
    c.name = "host";
    c.host = true;
    std::string os = machineOs(), arch = machineArch();
    c.attrs["os"] = Value::String(os);
    c.attrs["arch"] = Value::String(arch);
    c.exec_os = os;
    c.exec_arch = arch;
    std::string toolchain;
#if defined(_WIN32)
    // On Windows the newest msvc that vswhere finds, or else gcc, then
    // clang, on PATH (DSL-005 rule 8, CXX-009).
    if (auto found = ident::FindMsvcInstallations(ident::ThisMachineMsvc(), arch);
        std::holds_alternative<std::vector<ident::MsvcInstallation>>(found) && !std::get<std::vector<ident::MsvcInstallation>>(found).empty()) {
        toolchain = "msvc";
    } else if (ident::FindOnPath("gcc", path)) {
        toolchain = "gcc";
    } else if (ident::FindOnPath("clang", path)) {
        toolchain = "clang";
    }
#else
    if (auto cc = onPath("cc", path)) {
        // The name of the program cc leads to, through symbolic links.
        std::string real = *cc;
        if (auto [abs, err] = jolt::paths::Abs(*cc); !err) {
            if (auto [resolved, rerr] = jolt::paths::EvalSymlinks(abs); !rerr) real = resolved.str();
        }
        std::string name = jolt::paths::Base(real).str();
        toolchain = name.find("clang") != std::string::npos ? "clang" : "gcc";
    } else if (onPath("gcc", path)) {
        toolchain = "gcc";
    } else if (onPath("clang", path)) {
        toolchain = "clang";
    }
#endif
    if (toolchain.empty()) {
        return std::string("no toolchain found for the builtin configuration host; set default_config in jolt.workspace");
    }
    c.attrs["toolchain"] = Value::String(toolchain);
    c.toolchains.push_back(BuiltinToolchains().at(toolchain));
    return c;
}

Config HostConfig(const Toolchain& named) {
    Config c;
    c.name = "host";
    c.host = true;
    std::string os = machineOs(), arch = machineArch();
    c.attrs["os"] = Value::String(os);
    c.attrs["arch"] = Value::String(arch);
    c.exec_os = os;
    c.exec_arch = arch;
    // config.toolchain is the kind of its C/C++ toolchain (DSL-013).
    c.attrs["toolchain"] = Value::String(named.kind);
    c.toolchains.push_back(named);
    return c;
}

std::variant<std::optional<Toolchain>, Error> HostToolchain(const std::optional<std::string>& name, const Pos& pos, const std::string& file,
                                                            const Toolchains& toolchains) {
    if (!name) return std::optional<Toolchain>();
    auto it = toolchains.find(*name);
    if (it == toolchains.end()) {
        return Error{file, pos, std::format("host_toolchain = \"{}\", but there is no toolchain named \"{}\"; the toolchains are {}", *name, *name,
                                            toolchainNames(toolchains))};
    }
    if (it->second.Language() != "C/C++") {
        return Error{file, pos, std::format("host_toolchain = \"{}\" names a {} toolchain; host_toolchain names a C/C++ toolchain, of kind gcc, "
                                            "clang or msvc, for the builtin configuration host",
                                            *name, it->second.kind)};
    }
    return std::optional<Toolchain>(it->second);
}

}  // namespace jolt::dsl

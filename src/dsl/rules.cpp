#include "dsl/rules.hpp"
#include "ident/hash.hpp"
#include "dsl/layout.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include "autotools/autotools.hpp"
#include "cmake/native.hpp"
#include "cmake/template.hpp"
#include "cmake/testrun.hpp"
#include "cxx/config.hpp"
#include "cxx/embed.hpp"
#include "cxx/googletest.hpp"
#include "cxx/resources.hpp"
#include "cxx/primitives.hpp"
#include "oci/build.hpp"
#include "oci/oci.hpp"
#include "publish/github.hpp"
#include "publish/put.hpp"
#include "sbom/sbom.hpp"
#include "download/download.hpp"
#include "golang/modules.hpp"
#include "golang/primitives.hpp"
#include "rust/crates.hpp"
#include "rust/primitives.hpp"
#include "zig/primitives.hpp"
#include "dotnet/nuget.hpp"
#include "dotnet/primitives.hpp"
#include "java/primitives.hpp"
#include "node/primitives.hpp"
#include "download/git.hpp"
#include "docs/docs.hpp"
#include "k8s/helm.hpp"
#include "k8s/k8s.hpp"
#include "lint/lint.hpp"
#include "dsl/format.hpp"
#include "patch/patch.hpp"
#include "files/files.hpp"
#include "flatbuffers/primitives.hpp"
#include "protobuf/primitives.hpp"
#include "dsl/lexer.hpp"
#include "dsl/python.hpp"

#include <gopp/sync.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>

#include <gopp/errors.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

namespace jolt::dsl {

namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

struct Fail {
    Error err;
};

// The dotted names an expression reads, with their leading parts. A
// task <task> value names a task, and reads nothing (DSL-008).
void dottedNames(const Expr& e, std::set<std::string>& out) {
    if (e.kind == Expr::Kind::task_ref) return;
    if (std::string d = DottedName(e); !d.empty()) out.insert(d);
    // The callee of a check call, cc.has_header, names a function (DSL-044).
    for (std::size_t k = IsCheckCall(e) ? 1 : 0; k < e.args.size(); ++k) {
        if (e.args[k]) dottedNames(*e.args[k], out);
    }
    for (const auto& p : e.parts) {
        if (p.expr) dottedNames(*p.expr, out);
    }
    for (const auto& en : e.entries) {
        if (en.value) dottedNames(*en.value, out);
    }
}

std::string joined(const std::vector<std::string>& parts, std::size_t from = 0) {
    std::string s;
    for (std::size_t k = from; k < parts.size(); ++k) s += (k > from ? "." : "") + parts[k];
    return s;
}

// The directory of a recipe file: "" for a file name without one.
// Whether outputs()'s argument is a pattern, with * or ** (DSL-031).
bool IsCreatedPattern(std::string_view p) { return p.find('*') != std::string_view::npos; }

std::string fileDir(const std::string& file) { return file.find('/') == std::string::npos ? std::string() : filepath::Dir(file).str(); }

// A path of the workspace ws, or p itself if it's absolute.
std::string inWorkspace(const std::string& ws, const std::string& p) { return filepath::IsAbs(p) ? p : filepath::Join(ws, p).str(); }

// Whether p is a regular file, or a directory, following symbolic links.
// Each of these reads of the disk is recorded in rec, if any (ENGINE-020).
bool isRegularFileNow(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && fi->Mode().IsRegular();
}
bool isRegularFile(DiskReads* rec, const std::string& p) {
    const bool is = isRegularFileNow(p);
    if (rec) rec->Add(DiskRead::Kind::is_file, p, is ? "1" : "0");
    return is;
}
bool isDirectoryNow(const std::string& p) {
    auto [fi, err] = gos::Stat(p);
    return !err && fi->IsDir();
}
bool isDirectory(DiskReads* rec, const std::string& p) {
    const bool is = isDirectoryNow(p);
    if (rec) rec->Add(DiskRead::Kind::is_dir, p, is ? "1" : "0");
    return is;
}

// The type of p itself, a symbolic link not followed; nothing if it doesn't exist.
std::optional<gos::FileMode> typeAtNow(const std::string& p) {
    auto [fi, err] = gos::Lstat(p);
    if (err) return std::nullopt;
    return fi->Mode().Type();
}
std::string typeAnswer(const std::optional<gos::FileMode>& t) { return t ? std::to_string(static_cast<std::uint32_t>(*t)) : std::string("-"); }
std::optional<gos::FileMode> typeAt(DiskReads* rec, const std::string& p) {
    auto t = typeAtNow(p);
    if (rec) rec->Add(DiskRead::Kind::type, p, typeAnswer(t));
    return t;
}

// The contents of the file p; "" for a directory, which opens but can't be
// read; nothing if it can't be opened.
std::optional<std::string> readFileNow(const std::string& p) {
    jolt::files::RecordFile(p);  // a workspace file jolt monitor watches (ENGINE-017)
    auto [data, err] = gos::ReadFile(p);
    if (err) {
        if (gopp::errors::Is(err, gopp::syscall::EISDIR_)) return std::string();
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char*>(data.data()), data.size());
}
std::string fileAnswer(const std::optional<std::string>& text) { return text ? ident::Hex(ident::HashBytes(*text)) : std::string("-"); }
std::optional<std::string> readFile(DiskReads* rec, const std::string& p) {
    auto text = readFileNow(p);
    if (rec) rec->Add(DiskRead::Kind::file, p, fileAnswer(text));
    return text;
}

// The regular files below the directory base, and with links the symbolic
// links too, never followed, by their paths relative to base. base itself
// is followed if it's a link. The output directories .jolt aren't
// entered. The walk ends at the first directory it can't read.
std::vector<std::string> filesBelowNow(const std::string& base, bool links) {
    std::vector<std::string> out;
    bool root = true;
    // With a trailing slash, the root's Lstat follows a link.
    filepath::WalkDir(base + "/", [&](std::string_view path, const gopp::ptr<gopp::fs::DirEntry>& d, gopp::error err) -> gopp::error {
        if (err) return err;
        if (root) {
            root = false;
            return nullptr;
        }
        gos::FileMode type = d->Type();
        if (type.IsDir()) return d->Name() == ".jolt" ? filepath::SkipDir : nullptr;
        if (type.IsRegular() || (links && (type & gos::ModeSymlink))) {
            auto [rel, rerr] = filepath::Rel(base, path);
            if (!rerr) out.push_back(rel.str());
        }
        return nullptr;
    });
    return out;
}

// p with its symbolic links resolved, and whether that could be done.
std::pair<std::string, bool> realPathNow(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {"", false};
    auto [r, rerr] = filepath::EvalSymlinks(abs);
    return {r.str(), !rerr};
}
std::string realAnswer(const std::pair<std::string, bool>& r) { return r.second ? "=" + r.first : "-" + r.first; }

std::string belowAnswer(const std::vector<std::string>& files) {
    ident::Hasher h;
    for (const auto& f : files) {
        h.Update(f);
        h.Update(std::string_view("\0", 1));
    }
    return ident::Hex(h.Final());
}
std::vector<std::string> filesBelow(DiskReads* rec, const std::string& base, bool links) {
    auto files = filesBelowNow(base, links);
    if (rec) rec->Add(links ? DiskRead::Kind::below_links : DiskRead::Kind::below, base, belowAnswer(files));
    return files;
}

}  // namespace

std::string DiskAnswer(DiskRead::Kind kind, const std::string& path, const std::string& workspace, const GlobLister* lister) {
    switch (kind) {
    case DiskRead::Kind::is_file: return isRegularFileNow(path) ? "1" : "0";
    case DiskRead::Kind::is_dir: return isDirectoryNow(path) ? "1" : "0";
    case DiskRead::Kind::type: return typeAnswer(typeAtNow(path));
    case DiskRead::Kind::file: return fileAnswer(readFileNow(path));
    case DiskRead::Kind::below: return belowAnswer(filesBelowNow(path, false));
    case DiskRead::Kind::below_links: return belowAnswer(filesBelowNow(path, true));
    case DiskRead::Kind::real: return realAnswer(realPathNow(path));
    case DiskRead::Kind::glob: return GlobAnswer(GlobMatches(workspace, path, lister));
    }
    return {};
}


// A param's declared address, from <address>, or <family>.<param> (DSL-008).
std::optional<std::string> HostPathError(const std::string& name, const std::string& path) {
    bool ok = filepath::IsAbs(path);
    for (std::size_t at = 0; ok && at < path.size();) {
        std::size_t end = path.find('/', at);
        if (end == std::string::npos) end = path.size();
        const std::string_view part = std::string_view(path).substr(at, end - at);
        ok = part != "." && part != "..";
        at = end + 1;
    }
    if (ok) return std::nullopt;
    return std::format("the path \"{}\" of host.{} isn't an absolute path without . and .. parts, as \"/bin/sh\"", path, name);
}

std::string Address(const RuleDef& def, const std::string& param) {
    if (auto it = def.addresses.find(param); it != def.addresses.end()) return it->second;
    return def.family + "." + param;
}

std::variant<RuleFile, Error> CollectRules(std::shared_ptr<const File> f) {
    RuleFile out;
    for (const auto& s : f->stmts) {
        if (s.kind == Stmt::Kind::block && s.keyword == "rule") {
            std::string name = s.label ? DottedName(*s.label) : std::string();
            if (name.empty()) return Error{f->path, s.pos, "a rule needs a name: rule <name> { ... }"};
            if (auto bad = BadNamePart(name)) return Error{f->path, s.pos, BadNameMessage("rule", name, *bad)};  // DSL-004
            // Its family is the first part of its name (DSL-008).
            RuleDef def{name, f->path, s.pos, &s, f, name.substr(0, name.find('.')), {}};
            for (const auto& st : s.body->stmts) {
                if (st.kind == Stmt::Kind::param && st.name.find('.') != std::string::npos) {
                    return Error{f->path, st.pos,
                                 std::format("a rule declares params by short names, and \"{}\" contains \".\": declare it as param {}, which tasks "
                                             "address as {}.{}",
                                             st.name, st.name.substr(st.name.rfind('.') + 1), def.family, st.name.substr(st.name.rfind('.') + 1))};
                }
                // A declared address names a family and a param (DSL-008).
                if (st.kind == Stmt::Kind::param && st.address && st.address->find('.') == std::string::npos) {
                    return Error{f->path, st.pos,
                                 std::format("the param \"{}\" declares the address \"{}\", which has one part: an address is <family>.<name>, as "
                                             "cxx.{}",
                                             st.name, *st.address, *st.address)};
                }
                if (st.kind == Stmt::Kind::param && st.address) def.addresses.emplace(st.name, *st.address);
                // A range that can't be one is an error of the declaration,
                // whether or not a task uses the rule (DSL-043 rule 3).
                if (st.kind == Stmt::Kind::param && st.range) {
                    auto ty = TypeFromAst(st.type, f->path, st.name, true, true);
                    if (auto* type = std::get_if<ValueType>(&ty)) {
                        auto range = RangeOf(st, *type, f->path);
                        if (auto* e = std::get_if<EvalError>(&range)) return *e;
                    }
                }
            }
            // A tool line and a param of one name: ${<name>} would name
            // both (DSL-008).
            std::function<const Stmt*(const std::vector<Stmt>&, const std::string&)> toolLine = [&](const std::vector<Stmt>& stmts,
                                                                                                     const std::string& n) -> const Stmt* {
                for (const auto& st : stmts) {
                    if (st.kind == Stmt::Kind::tool && st.name == n) return &st;
                    if (st.body) {
                        if (const Stmt* t = toolLine(st.body->stmts, n)) return t;
                    }
                    for (const auto& c : st.cases) {
                        if (const Stmt* t = toolLine(c.body.stmts, n)) return t;
                    }
                }
                return nullptr;
            };
            for (const auto& st : s.body->stmts) {
                if (st.kind != Stmt::Kind::param) continue;
                if (const Stmt* t = toolLine(s.body->stmts, st.name)) {
                    return Error{f->path, t->pos,
                                 std::format("the rule \"{}\" has a tool line \"{}\" and, at {}:{}, a param \"{}\": a tool and a param can't share a "
                                             "name",
                                             name, st.name, f->path, st.pos.line, st.name)};
                }
            }
            // A field declared with a type in a case of a switch in the
            // rule's export block: an artifact's fields don't depend on the
            // configuration (DSL-013).
            std::function<const Stmt*(const std::vector<Stmt>&, bool)> typedInCase = [&](const std::vector<Stmt>& stmts, bool inExport) -> const Stmt* {
                for (const auto& st : stmts) {
                    if (inExport && st.kind == Stmt::Kind::switch_) {
                        for (const auto& c : st.cases) {
                            for (const auto& in : c.body.stmts) {
                                if (in.kind == Stmt::Kind::assign && !in.type.name.empty()) return &in;
                            }
                            if (const Stmt* t = typedInCase(c.body.stmts, true)) return t;
                        }
                        continue;
                    }
                    const bool exportHere = inExport || (st.kind == Stmt::Kind::block && st.keyword == "export");
                    if (st.body) {
                        if (const Stmt* t = typedInCase(st.body->stmts, exportHere)) return t;
                    }
                    for (const auto& c : st.cases) {
                        if (const Stmt* t = typedInCase(c.body.stmts, exportHere)) return t;
                    }
                }
                return nullptr;
            };
            if (const Stmt* t = typedInCase(s.body->stmts, false)) {
                return Error{f->path, t->pos,
                             std::format("the field \"{}\" of the rule \"{}\" is declared with a type in a case of a switch: an artifact's fields "
                                         "don't depend on the configuration, so declare it before the switch and assign or add to it in the case",
                                         t->target.empty() ? std::string() : t->target[0], name)};
            }
            out.rules.push_back(std::move(def));
        } else if (s.kind == Stmt::Kind::host) {
            out.hosts.push_back(HostDef{s.name, f->path, s.pos, &s, f, std::nullopt, std::nullopt});
        } else if (s.kind == Stmt::Kind::block && s.keyword == "syslib") {
            SysLibDef d;
            d.name = s.label ? DottedName(*s.label) : std::string();
            d.file = f->path;
            d.pos = s.pos;
            d.stmt = &s;
            d.ast = f;
            if (d.name.empty()) return Error{f->path, s.pos, "a system library needs a name: syslib <name> { libs = [...] }"};
            bool libsSet = false, pkgconfigSet = false;
            for (const auto& st : s.body->stmts) {
                bool assign = st.kind == Stmt::Kind::assign && st.op == "=" && st.target.size() == 1;
                if (assign && st.target[0] == "pkgconfig") {
                    // Described by a pkg-config module (PKGCONFIG-002).
                    auto v = Evaluate(*st.value, Scope(), EvalContext(f->path), ValueType::Of(ValueType::Kind::string));
                    if (auto* e = std::get_if<EvalError>(&v)) return *e;
                    d.pkgconfig = std::get<Value>(v).Plain();
                    if (d.pkgconfig.empty()) return Error{f->path, st.value->pos, std::format("the system library \"{}\" names no pkg-config module", d.name)};
                    pkgconfigSet = true;
                    continue;
                }
                if (!assign || st.target[0] != "libs") {
                    return Error{f->path, st.pos,
                                 "a system library sets libs, the names its libraries are linked by, as libs = [\"ssl\"], or pkgconfig, the "
                                 "pkg-config module that describes it, as pkgconfig = \"glib-2.0\""};
                }
                auto v = Evaluate(*st.value, Scope(), EvalContext(f->path), ValueType::ListOf(ValueType::Of(ValueType::Kind::string)));
                if (auto* e = std::get_if<EvalError>(&v)) return *e;
                for (const auto& l : std::get<Value>(v).items) d.libs.push_back(l.Plain());
                libsSet = true;
            }
            if (libsSet && pkgconfigSet) {
                return Error{f->path, s.pos, std::format("the system library \"{}\" sets both libs and pkgconfig: it is described by one of them", d.name)};
            }
            if (d.libs.empty() && !pkgconfigSet) {
                return Error{f->path, s.pos,
                             std::format("the system library \"{}\" needs libs, the names its libraries are linked by, or pkgconfig, the pkg-config "
                                         "module that describes it",
                                         d.name)};
            }
            out.syslibs.push_back(std::move(d));
        } else if (s.kind == Stmt::Kind::block && s.keyword == "toolchain") {
            // A toolchain definition (DSL-023); its base is resolved, and its
            // settings checked against its kind, with the workspace's others.
            ToolchainDef d;
            d.name = s.label ? DottedName(*s.label) : std::string();
            d.file = f->path;
            d.pos = s.pos;
            if (d.name.empty() || !s.base) {
                return Error{f->path, s.pos, "a toolchain definition needs a name and a base: toolchain <name> : <base> { ... }"};
            }
            d.base = DottedName(*s.base);
            d.base_pos = s.base->pos;
            for (const auto& st : s.body->stmts) {
                bool assign = st.kind == Stmt::Kind::assign && st.op == "=" && st.target.size() == 1;
                const std::string key = assign ? st.target[0] : std::string();
                const bool listKey = key == "artifacts" || key == "boms" || key == "exclusions";  // JAVA-001 rule 4
                if (key != "version" && key != "cc" && key != "cxx" && key != "cl" && key != "clang_tidy" && key != "task" && key != "target" &&
                    key != "packages" && key != "modules" && !listKey && key != "repository" && key != "lock" && key != "target_framework" &&
                    key != "source") {
                    return Error{f->path, st.pos,
                                 std::format("the toolchain \"{}\" sets {}; a toolchain definition sets version, cc, cxx, cl, clang_tidy, task, target, "
                                             "packages, modules, artifacts, boms, exclusions, repository, target_framework, source or lock",
                                             d.name, assign ? "\"" + key + "\"" : std::string("something other than a setting"))};
                }
                if (d.settings.contains(key)) return Error{f->path, st.pos, std::format("the toolchain \"{}\" sets {} twice", d.name, key)};
                // A java toolchain's artifacts, boms and exclusions: lists
                // of strings, each entry with its position (JAVA-001 rule 4).
                if (listKey) {
                    auto v = Evaluate(*st.value, Scope(), EvalContext(f->path), ValueType::ListOf(ValueType::Of(ValueType::Kind::string)));
                    if (auto* e = std::get_if<EvalError>(&v)) return *e;
                    ToolchainDef::Setting set;
                    set.pos = st.value->pos;
                    const Value& list = std::get<Value>(v);
                    for (std::size_t k = 0; k < list.items.size(); ++k) {
                        set.list.push_back(list.items[k].Plain());
                        set.list_pos.push_back(st.value->kind == Expr::Kind::list && k < st.value->args.size() ? st.value->args[k]->pos : st.value->pos);
                    }
                    d.settings.emplace(key, std::move(set));
                    continue;
                }
                std::string value;
                // A dotnet toolchain's packages: a list of <id>/<version>
                // entries (DOTNET-001 rule 5), checked against its kind
                // once its base is resolved.
                if (key == "packages" && st.value->kind == Expr::Kind::list) {
                    auto v = Evaluate(*st.value, Scope(), EvalContext(f->path), ValueType::ListOf(ValueType::Of(ValueType::Kind::string)));
                    if (auto* e = std::get_if<EvalError>(&v)) return *e;
                    ToolchainDef::Setting set{"", st.value->pos, {}, {}, true};
                    for (const auto& item : std::get<Value>(v).items) set.list.push_back(item.Plain());
                    if (set.list.empty()) return Error{f->path, st.value->pos, std::format("the toolchain \"{}\" has an empty packages", d.name)};
                    d.settings.emplace(key, std::move(set));
                    continue;
                }
                if (key == "task" && st.value->kind != Expr::Kind::string) {
                    // A task name, as task = poky_sdk.
                    value = DottedName(*st.value);
                    if (value.empty()) return Error{f->path, st.value->pos, std::format("the task of the toolchain \"{}\" is a task name", d.name)};
                } else {
                    auto v = Evaluate(*st.value, Scope(), EvalContext(f->path), ValueType::Of(ValueType::Kind::string));
                    if (auto* e = std::get_if<EvalError>(&v)) return *e;
                    value = std::get<Value>(v).Plain();
                }
                if (value.empty()) {
                    return Error{f->path, st.value->pos,
                                 std::format("the toolchain \"{}\" has an empty {}", d.name, key)};
                }
                // A python toolchain's packages file or a perl toolchain's
                // modules file, relative to the rules file like any path
                // written there (PYTHON-001 rule 3, PERL-001 rule 4,
                // DSL-002), and inside the workspace.
                // A dotnet toolchain's lock file likewise (DOTNET-001 rule 5).
                if (key == "packages" || key == "modules" || key == "lock") {
                    std::string dir = filepath::Dir(f->path).str();
                    std::string p = filepath::IsAbs(value) ? value : filepath::Clean(filepath::Join(dir, value)).str();
                    if (filepath::IsAbs(p) || p == ".." || p.starts_with("../")) {
                        return Error{f->path, st.value->pos,
                                     std::format("the {} file \"{}\" of the toolchain \"{}\" lies outside the workspace", key, value, d.name)};
                    }
                    value = p;
                }
                d.settings.emplace(key, ToolchainDef::Setting{value, st.value->pos, {}, {}, false});
            }
            out.toolchains.push_back(std::move(d));
        } else if (s.kind == Stmt::Kind::block && s.keyword == "preset" && f->path.starts_with("<builtin>/")) {
            // A builtin preset (DSL-032), which CollectPresets collects.
        } else if (f->kind == FileKind::rules) {
            return Error{f->path, s.pos, "a .rules file may contain only rule, host, syslib and toolchain blocks"};
        }
    }
    return out;
}

// A glob pattern against a "/"-separated path: * and ? within a part, **
// across parts.
bool GlobMatch(std::string_view pat, std::string_view path) {
    if (pat.empty()) return path.empty();
    if (pat.starts_with("**")) {
        std::string_view rest = pat.substr(2);
        if (rest.starts_with("/")) rest = rest.substr(1);
        for (std::size_t k = 0; k <= path.size(); ++k) {
            if ((k == 0 || path[k - 1] == '/') && GlobMatch(rest, path.substr(k))) return true;
        }
        return false;
    }
    if (pat[0] == '*') {
        for (std::size_t k = 0; k <= path.size(); ++k) {
            if (GlobMatch(pat.substr(1), path.substr(k))) return true;
            if (k < path.size() && path[k] == '/') break;
        }
        return false;
    }
    if (path.empty()) return false;
    if (pat[0] == '?' ? path[0] != '/' : pat[0] == path[0]) return GlobMatch(pat.substr(1), path.substr(1));
    return false;
}

namespace {

// A file block's value that reads a result (DSL-008): read when a rule
// needs it, with the results whose use lines have run.
struct LaterValue {
    const Expr* expr;
    Scope scope;
};

// The use final preset.<name> line that applied a value (DSL-020), and for
// one of a config or exec block, its configuration (DSL-027).
struct FinalUse {
    std::string file;
    Pos pos;
    std::string config;
};

// One assignment to a task value: name = value or name += value, written in
// file at pos. Values keep their file, which errors and jolt inspect name,
// and the directory a string becomes a path relative to: the file's, the
// task's for a builtin rule file (DSL-002), and the component's for a class
// (DSL-010), wherever the value is converted.
struct Piece {
    std::string op;
    Value value;
    std::string file;
    std::string dir;
    Pos pos;
    bool typed = false;  // already of the parameter's type, as values that provides adds
    ValueOrigin from{};  // for jolt inspect only (ENGINE-009)
    std::shared_ptr<const LaterValue> later{};  // value isn't read yet
    // For a value a rule provides: the use line that provided it (DSL-008).
    std::string use_file{};
    Pos use_pos{};
    // A final preset's value: its use final preset line (DSL-020).
    std::shared_ptr<const FinalUse> fin{};
    // A configuration's preset value: the use preset line of the config
    // block that applies it, final or not (DSL-027, DSL-035), for errors.
    std::shared_ptr<const FinalUse> via{};
};

struct TaskValue {
    std::vector<Piece> pieces;
    Pos first;  // of the first assignment in the task
    std::string first_file;
    bool from_task = false;
};

// A use rule line, an export block or a file block of the task, with the
// file it is written in, the directory its relative paths resolve against
// and the names it sees (DSL-010).
struct Use {
    std::string rule;
    const Stmt* stmt;
    std::string file;
    std::string dir;
    Scope scope;
    // An override's use block (DSL-028): the presets of its workspace,
    // which its use preset lines name.
    PresetLookup presets{};
    bool override_ = false;
    // The use blocks of overrides of the task for this use line, which apply
    // after its own block, in the order the overrides apply (DSL-028), and
    // those of the tasks deriving from the task that has it (DSL-019).
    std::vector<Use> amends{};
    // The task of the chain of bases whose body has the use line: the base
    // task's name, empty for the task's own (DSL-019).
    std::string level{};
};

struct ExportRef {
    const Stmt* stmt;
    std::string file;
    std::string dir;
    Scope scope;
};

class TaskEvaluator {
public:
    TaskEvaluator(const TaskDef& t, const BoundParams& params, const Config& config, const RuleLookup& rules, const HostLookup& hosts,
                  EvalContext ctx, const Value& deps, std::string prefix, const PresetLookup& presets, bool inspect,
                  const ConfigPresets& configPresets)
        : t_(t), params_(params), rules_(rules), hosts_(hosts), presets_(presets), configPresets_(configPresets), ctx_(std::move(ctx)), deps_(deps),
          prefix_(std::move(prefix)), inspect_(inspect) {
        ctx_.file = t.file;
        ctx_.config = &config;
        ctx_.session_own = &ownSession_;  // ENGINE-016
        ctx_.session_task = t.name;
        // The task's own jobs, whose outputs "<dir>" / <source> places at
        // their paths in the job's output outside an export block (DSL-039).
        ctx_.own_output = [this](const std::string& producer) {
            if (std::any_of(out_.jobs.begin(), out_.jobs.end(), [&](const DeclaredJob& j) { return j.id == producer; })) return true;
            return std::any_of(out_.creating.begin(), out_.creating.end(), [&](const CreatingForEach& c) { return c.creating == producer; });
        };
        config_ = &config;
        taskDir_ = fileDir(t.file);
    }

    TaskEvaluation Run() {
        auto declared = DeclaredParams(t_);
        if (auto* e = std::get_if<Error>(&declared)) throw Fail{*e};
        holds(t_.guards);  // its reads are the task instance's (DSL-013)
        collectFamilies();
        // The configuration's presets apply first, also their final presets,
        // which the task's use preset lines then don't apply again (DSL-027).
        std::map<std::string, std::vector<Piece>> configPieces = configPresetPieces();
        // The symbols of its results, which its file blocks read when a rule
        // needs their values (DSL-008).
        for (const auto& part : PartsOf(t_)) {
            std::function<void(const Stmt&)> scan = [&](const Stmt& st) {
                if (st.kind == Stmt::Kind::use && !st.result.empty()) resultNames_.insert(st.result);
                for (const auto& c : st.cases) {
                    for (const auto& inner : c.body.stmts) scan(inner);
                }
            };
            for (const Stmt* st : part.stmts) scan(*st);
        }
        // Each part of its body, in the file it is written in, with the names
        // it sees: ${name} and its class's params for a generated task (DSL-010),
        // if the cases of switches it is in apply (DSL-013).
        for (const auto& part : PartsOf(t_)) {
            if (!holds(part.guards)) continue;
            Scope scope = ParamScope(params_, std::get<std::vector<ParamDecl>>(declared));
            auto values = PartValues(part, config_, ctx_);
            if (auto* e = std::get_if<Error>(&values)) throw Fail{*e};
            for (auto& [k, v] : std::get<std::vector<std::pair<std::string, Value>>>(values)) {
                partNames_.insert(k);
                scope.Set(k, std::move(v));
            }
            file_ = part.file;
            dir_ = PathDir(part);
            componentFiles_ = part.component_files;
            inheritedPart_ = part.inherited;
            level_ = part.inherited ? part.base_task : std::string();
            overridePart_ = part.override_;
            partOrigin_ = part.inherited             ? ValueOrigin{"base_task", part.base_task, {}, {}, false}
                          : !part.class_name.empty() ? ValueOrigin{"class", part.class_name, {}, {}, false}
                          : !part.component.empty()  ? ValueOrigin{"component", part.component, {}, {}, false}
                          : part.override_           ? ValueOrigin{"override", t_.name, {}, {}, false}
                                                     : ValueOrigin{"task", t_.name, {}, {}, false};
            // Its lets, each visible from the statement after it (DSL-029).
            if (auto e = BlockLets(part.stmts, scope, part.file)) throw Fail{*e};
            for (const Stmt* s : part.stmts) {
                if (part.override_) collectOverride(*s, scope, part.presets);
                else collectOne(*s, scope);
            }
        }
        file_ = t_.file;
        dir_ = taskDir_;
        componentFiles_ = false;
        resultSymbols(std::get<std::vector<ParamDecl>>(declared));
        oneUnassignedTree();
        shadowedDependencies(std::get<std::vector<ParamDecl>>(declared));
        // Preset values first, then the task's own (DSL-020). They aren't the
        // task's own assignments, so a value no rule declares is ignored.
        for (auto& [name, pieces] : presetPieces_) {
            auto& tv = values_[name];
            tv.pieces.insert(tv.pieces.begin(), pieces.begin(), pieces.end());
        }
        // The configuration's presets before everything else (DSL-027).
        for (auto& [name, pieces] : configPieces) {
            auto& tv = values_[name];
            tv.pieces.insert(tv.pieces.begin(), pieces.begin(), pieces.end());
        }
        finalPresetValues();
        std::map<std::string, std::pair<ValueType, std::string>> ruleParams;  // param -> type, rule
        undeclaredNames();
        for (const auto& u : uses_) runRule(u, ruleParams);
        // A file block's reads of results are checked once the use lines
        // have run, also those whose value no job needs (DSL-008).
        for (const auto& b : fileBlocks_) {
            for (const auto& [n, piece] : b.assignments) {
                if (piece.later) resultReads(*piece.later->expr, piece.later->scope, piece.file);
            }
        }
        // Each field from the task's block for the job's kind, its block
        // for every job, the job's own block, or the default (DSL-014).
        for (std::size_t k = 0; k < out_.jobs.size(); ++k) {
            auto& job = out_.jobs.Mut()[k];
            std::vector<const ResourceFields*> order;
            if (auto it = taskResources_.find(job.kind); it != taskResources_.end()) order.push_back(&it->second);
            // A cxx.pch job needs a compile's resources unless the task
            // sets its own (CXX-016 rule 10).
            else if (auto c = taskResources_.find("cxx.compile"); job.kind == "cxx.pch" && c != taskResources_.end()) order.push_back(&c->second);
            if (auto it = taskResources_.find(""); it != taskResources_.end()) order.push_back(&it->second);
            if (auto it = jobResources_.find(k); it != jobResources_.end()) order.push_back(&it->second);
            for (auto it = order.rbegin(); it != order.rend(); ++it) {
                if ((*it)->cpus) job.resources.cpus = *(*it)->cpus;
                if ((*it)->memory) job.resources.memory = *(*it)->memory;
                if ((*it)->timeout) job.resources.timeout = *(*it)->timeout;
            }
        }
        for (const auto& [kind, fields] : taskResources_) {
            Resources r;
            std::vector<const ResourceFields*> order;
            if (!kind.empty()) order.push_back(&fields);
            if (auto it = taskResources_.find(""); it != taskResources_.end()) order.push_back(&it->second);
            for (auto it = order.rbegin(); it != order.rend(); ++it) {
                if ((*it)->cpus) r.cpus = *(*it)->cpus;
                if ((*it)->memory) r.memory = *(*it)->memory;
                if ((*it)->timeout) r.timeout = *(*it)->timeout;
            }
            out_.created_resources[kind] = r;
        }
        for (const auto& [name, v] : values_) {
            if (v.from_task && !ruleParams.contains(name) && !readNames_.contains(name)) {
                fail(v.first_file, v.first, std::format("no rule used by the task \"{}\" declares \"{}\"", t_.name, name));
            }
        }
        for (auto& [name, v] : values_) {
            if (v.pieces.empty()) continue;
            if (auto it = ruleParams.find(name); it != ruleParams.end()) {
                out_.values[name] = combine(name, v, it->second.first, builtinTreeFiles_.contains(name) && it->second.second == "tree");
            }
        }
        // File blocks set only per_file params, and match a source (DSL-012).
        for (const auto& b : fileBlocks_) {
            bool any = false;
            // The task's sources: the values of the params sources of its
            // rules, as cxx.sources for the builtin C/C++ rules (DSL-012, DSL-008).
            for (const auto& [name, v] : out_.values) {
                // And the resource scripts of the builtin C/C++ rules (CXX-017).
                if (!(name.ends_with(".sources") || name.ends_with(".resources")) || v.kind != Value::Kind::list) continue;
                for (const auto& src : v.items) {
                    if (src.kind == Value::Kind::path && matches(b.pattern, src)) any = true;
                }
            }
            // And those a rule received from its use block (DSL-012).
            for (const auto& src : received_) {
                if (src.kind == Value::Kind::path && matches(b.pattern, src)) any = true;
            }
            // A component's file block applies to the generated tasks whose
            // sources it matches (DSL-012).
            if (b.component) out_.component_files.push_back(TaskEvaluation::ComponentFile{b.file, b.pos, b.pattern, any});
            if (!any && b.component) continue;
            for (const auto& [name, piece] : b.assignments) {
                if (!perFile_.contains(name)) {
                    fail(piece.file, piece.pos,
                         std::format("\"{}\" can't vary per file: no rule used by the task declares it per_file", name));
                }
            }
            if (!any) fail(b.file, b.pos, std::format("the file pattern \"{}\" matches none of the task's sources", b.pattern));
        }
        if (inspect_) perFileValues();
        // Export blocks for artifacts no rule defines.
        for (const auto& e : exports_) {
            if (!applied_.contains(e.stmt)) exportBlock(*e.stmt, e.scope, e.file, e.dir, /*from_task=*/true);
        }
        layoutArtifacts();  // DSL-037
        return std::move(out_);
    }

private:
    const TaskDef& t_;
    const BoundParams& params_;
    const RuleLookup& rules_;
    const HostLookup& hosts_;
    const PresetLookup& presets_;
    const ConfigPresets& configPresets_;  // DSL-027
    // The values of the presets the task uses, in the order they apply, by
    // name; they go before the task's own (DSL-020).
    std::map<std::string, std::vector<Piece>> presetPieces_;
    // The += values of the final presets applied to the task, by address,
    // in the order their use lines apply: the configuration's, then the
    // task's; they go after everything else (DSL-020 rule 14, DSL-027).
    std::vector<std::pair<std::string, Piece>> configFinalAppends_, finalAppends_;
    std::set<std::string> finalPresets_;  // the presets applied to the task as final (DSL-020 rule 17)
    std::string applyingConfig_;          // the configuration whose presets are being applied (DSL-027)
    std::shared_ptr<const FinalUse> applyingUse_;  // and the use line of its config block being applied
    // The first value a final preset gives each address (DSL-020 rule 16).
    std::map<std::string, Piece> finalSets_;

    // The final preset a use final preset.<name> line applies, written in file.
    static std::shared_ptr<const FinalUse> finalAt(const Stmt& s, const std::string& file) {
        return s.final_ ? std::make_shared<const FinalUse>(FinalUse{file, s.pos, {}}) : nullptr;
    }

    // The error for an = after a final preset's = at an address (DSL-020
    // rule 13, DSL-027 rule 11).
    // A value of a configuration's preset names the configuration's use
    // line that applies it, which may be inherited from a base (DSL-035).
    [[noreturn]] void replacesFinal(const std::string& address, const Piece& final_, const Piece& other) const {
        fail(other.file, other.pos,
             std::format("{} is set by a final preset with = on {} line {}, applied by the use final preset line on {} line {}{}; nothing applied "
                         "after it may set {} with =, as this = on {} line {}{} does",
                         address, final_.file, final_.pos.line, final_.fin->file, final_.fin->pos.line,
                         final_.fin->config.empty() ? std::string() : std::format(" of the configuration \"{}\"", final_.fin->config), address,
                         other.file, other.pos.line,
                         other.via ? std::format(", applied by the use preset line on {} line {}", other.via->file, other.via->pos.line)
                                   : std::string()));
    }

    // The values of final presets (DSL-020 rules 13 and 14): an = after a
    // final preset's = at an address is an error; their += values go last.
    void finalPresetValues() {
        for (auto& [address, piece] : configFinalAppends_) values_[address].pieces.push_back(piece);
        for (auto& [address, piece] : finalAppends_) values_[address].pieces.push_back(piece);
        for (const auto& [address, tv] : values_) {
            const Piece* fin = nullptr;
            for (const auto& p : tv.pieces) {
                if (p.fin && !finalSets_.contains(address)) finalSets_.emplace(address, p);
                if (fin && p.op == "=") replacesFinal(address, *fin, p);
                if (p.fin && p.op == "=" && !fin) fin = &p;
            }
            if (!fin) continue;
            for (const auto& b : fileBlocks_) {
                for (const auto& [n, piece] : b.assignments) {
                    if (n == address && piece.op == "=") replacesFinal(address, *fin, piece);
                }
            }
        }
    }
    EvalContext ctx_;
    const Config* config_;
    std::map<std::string, TaskValue> values_;
    std::vector<Use> uses_;
    // The use blocks with the locals their statements see (DSL-029).
    std::deque<Use> blockUses_;
    // The task's results (DSL-008): the use line of each symbol, and the
    // value of each whose use line has run, a map of the names its rule
    // provides to what its provides lines give them.
    std::map<std::string, const Use*> resultUses_;
    std::map<std::string, Value> results_;
    std::set<std::string> resultNames_;  // the symbols, before the use lines are collected
    // What the provides lines of the rule running now give each name, in
    // the order the names are first provided, when its use is assigned.
    std::vector<std::pair<std::string, TaskValue>> provided_;
    std::vector<ExportRef> exports_;    // the task's export blocks
    // Whether each artifact is a session artifact, as its first export
    // block says, and where that block is (ENGINE-016 rule 1).
    struct ExportKind {
        bool session = false;
        std::string file;
        Pos pos;
    };
    std::map<std::string, ExportKind> exportKinds_;
    std::set<std::string> ownSession_;  // the task's session artifacts, which no expression reads (ENGINE-016)
    // The artifacts laid out with the placement operators, each with the
    // first export block that places a file in it (DSL-037).
    std::map<std::string, std::pair<std::string, Pos>> layoutAt_;

    // A field of an artifact whose files only the coverage jobs of a test
    // task read (COVERAGE-001), staged where their own artifacts place
    // them: not laid out (DSL-037).
    static bool coverageOnly(const std::string& art, const std::string& field) {
        if (art == "coverage") return field == "sources";
        return (art == "bin" || art == "archive" || art == "shared") && (field == "notes" || field == "sources");
    }

    // The artifacts whose export blocks place files with the placement
    // operators (DSL-037 rules 4 to 7): each gets an artifact.layout job,
    // which waits for the jobs that produce its files and writes its tree,
    // and the fields that the task's dependents read name the files at
    // their places in that job's output. Two files that evaluation knows
    // are placed at one path are an error naming both and the export block.
    void layoutArtifacts() {
        for (const auto& [art, at] : layoutAt_) {
            auto found = out_.exports.find(art);
            if (found == out_.exports.end()) continue;
            ArtifactFields& fields = found->second;
            const std::string id = std::format("{}{}#{}", prefix_, LayoutKind, art);
            std::vector<LayoutEntry> entries;
            std::map<std::string, std::string> known;  // place -> source, of files
            auto entryOf = [&](const Value& p) {
                LayoutEntry e = EntryOf(p);
                if (std::find(entries.begin(), entries.end(), e) != entries.end()) return e;
                if (auto place = KnownFilePlace(e)) {
                    auto [it, added] = known.emplace(*place, SourceText(e));
                    if (!added) {
                        fail(at.first, at.second,
                             std::format("the artifact \"{}\" places both {} and {} at {}: each file of an artifact has a place of its own", art, it->second,
                                         SourceText(e), *place));
                    }
                }
                entries.push_back(e);
                return e;
            };
            std::function<void(Value&)> rewrite = [&](Value& v) {
                if (v.kind == Value::Kind::path) {
                    // A workspace file keeps its default place, unless an
                    // element of a layout param places it (DSL-039 rule 4).
                    if (v.producer.empty() && !v.place) return;
                    const LayoutEntry e = entryOf(v);
                    v = Value::Generated(id, SourcePlace(e));
                    return;
                }
                for (auto& i : v.items.Mut()) rewrite(i);
                for (auto& [k, i] : v.entries.Mut()) rewrite(i);
            };
            for (auto& [field, v] : fields) {
                if (coverageOnly(art, field)) continue;
                if (v.kind == Value::Kind::path || !v.items.empty() || !v.entries.empty()) rewrite(v);
            }
            DeclaredJob j;
            j.kind = LayoutKind;
            j.rule = LayoutKind;
            j.file = at.first;
            j.pos = at.second;
            j.id = id;
            std::vector<Value> inputs;
            for (const auto& e : entries) {
                // A pattern's input is the output directory its files are
                // in (DSL-037 rule 3).
                const Value in = e.pattern ? Value::Generated(e.source.producer, PatternDir(e)) : e.source;
                // A workspace directory's input is its files (DSL-039 rule 4).
                if (in.producer.empty()) {
                    const std::string abs = inWorkspace(ctx_.workspace, in.text);
                    if (auto type = typeAt(ctx_.disk, abs); type && type->IsDir()) {
                        for (const auto& f : filesBelow(ctx_.disk, abs, true)) {
                            Value file = Value::Path(in.text.empty() ? f : in.text + "/" + f);
                            if (std::find(inputs.begin(), inputs.end(), file) == inputs.end()) inputs.push_back(std::move(file));
                        }
                        continue;
                    }
                }
                if (std::find(inputs.begin(), inputs.end(), in) == inputs.end()) inputs.push_back(in);
            }
            j.inputs = ValueList(std::move(inputs));
            j.fields["artifact"] = Value::String(art);
            j.fields["entries"] = EntriesValue(entries);
            out_.jobs.push_back(std::move(j));
        }
    }
    // The addresses of the builtin rule.tree's files param, which takes a
    // map or a layout (DSL-039 rule 5).
    std::set<std::string> builtinTreeFiles_;
    std::set<const Stmt*> applied_;     // those applied after the rule export that defines their artifact
    std::string file_;                  // of the part of the task's body being collected
    std::string dir_;                   // its relative paths' directory (PathDir)
    bool inheritedPart_ = false;        // that part is a base task's (DSL-019)
    std::string level_;                 // the base task whose part it is, empty for the task's own (DSL-019)
    bool overridePart_ = false;         // that part is an override's (DSL-028)
    ValueOrigin partOrigin_;            // what that part is, for jolt inspect (ENGINE-009)
    bool componentFiles_ = false;       // that part is a component's file blocks
    std::map<std::string, std::map<std::string, ValueType>> fieldTypes_;  // of export fields set from typed params
    std::map<std::string, ValueType> paramTypes_;  // of the rule running now
    // file "<pattern>" { ... } blocks of the task, in written order (DSL-012).
    struct FileBlock {
        std::string pattern;  // relative to the task's directory
        std::string file;
        Pos pos;
        bool component = false;  // a component's, which applies only where it matches
        std::vector<std::pair<std::string, Piece>> assignments;  // param, value
    };
    std::vector<FileBlock> fileBlocks_;
    // The task's directory, which a workspace source's path is matched
    // relative to (DSL-012).
    std::string taskDir_;
    // The indices of the file blocks that match a source, by its producer
    // and path, found once per source; they are found again if file blocks
    // were added since (matchingCount_).
    std::map<std::pair<std::string, std::string>, std::vector<std::size_t>> matching_;
    std::size_t matchingCount_ = 0;
    std::set<std::string> perFile_;          // addresses of params some rule used by the task declares per_file
    std::map<std::string, std::string> perFileHere_;  // those of the rule running now: short name -> address
    // Where the use block of the rule running now sets each param it sets, by short name.
    std::map<std::string, std::pair<std::string, Pos>> blockPos_;
    // The types of the task-scope addresses of the params of the rules the
    // task uses (DSL-008).
    std::map<std::string, ValueType> addressTypes_;
    // Task-scope names that the right sides of the task's use blocks read,
    // which count as declared (DSL-008).
    std::set<std::string> readNames_;
    // How the rule running now fills each param, by short name, so that its
    // per-file values can be found (DSL-012).
    struct ParamSource {
        std::vector<Piece> inherited;       // the task-scope pieces its use block inherited
        std::vector<Piece> preset;          // the values of its use block's presets (DSL-020)
        // Its use block's assignments to it, and the values use <result>
        // lines add to it (stmt null), in the block's order (DSL-008).
        struct BlockEntry {
            const Stmt* stmt;
            Piece piece{};
            const Use* block = nullptr;  // the block stmt is in, its use line's or an override's (DSL-028); null for the use line's
        };
        std::vector<BlockEntry> block;
        std::set<std::string> reads;        // the task-scope names their right sides read
        std::optional<Value> fallback;      // its default, when += in the block appends to it
        bool defaulted = false;             // it has its default: the block set nothing for the whole task
        bool inherits = true;               // its use block's inherit lets its task-scope values through (DSL-008)
    };
    std::map<std::string, ParamSource> sources_;
    std::map<std::string, ValueOrigin> paramOrigins_;  // where the task-wide values of its params came from, by short name
    const Use* use_ = nullptr;  // the use line of the rule running now
    // The header of each use of rule.cxx.embed of the task so far, with
    // its use line (CXX-014).
    std::map<std::string, std::pair<std::string, Pos>> embedHeaders_;
    // The output path of each template of the use of rule.cmake.template
    // running now, with the template as its errors name it (CMAKE-004).
    std::map<std::string, std::string> templateOutputs_;
    const RuleDef* def_ = nullptr;  // the rule running now
    // The images the rule.oci.pull of the task's use lines so far pull, by
    // the name a Dockerfile's FROM names them by, with the archive its job
    // produces and its use line (DOCKER-001, DOCKER-002).
    struct PulledImage {
        std::string name;
        Value archive;
        std::string file;
        Pos pos;
    };
    std::vector<PulledImage> pulled_;
    bool built_ = false;  // a rule.oci.build of the task's use lines so far ran
    // The use lines of rule.sbom and rule.sbom.license so far, by rule: a
    // task uses each at most once (SBOM-001 rule 12).
    std::map<std::string, std::pair<std::string, Pos>> sbomUses_;
    // The last use rule.cmake and use rule.meson line of the task so far, by
    // rule: its jobs and whether it was opaque, which rule.cmake.test and
    // rule.meson.test run the tests of (CMAKE-003 rule 1, MESON-003 rule 1).
    struct NativeUse {
        std::vector<std::size_t> jobs;
        bool opaque = false;
        std::string file;
        Pos pos;
    };
    std::map<std::string, NativeUse> nativeUses_;
    // The rule's params before the one a use block's right side is read
    // for, which a param's default may read (DSL-008).
    const Scope* earlier_ = nullptr;
    // The task-scope addresses of the params of the rules the task uses (DSL-008).
    std::set<std::string> declaredAddresses_;
    std::vector<Value> received_;  // the values of the params sources of the rules that ran
    // For each per_file param of the rule running now that a per-file re-read
    // needs, the params declared before it, built once for all its sources.
    std::map<std::string, Scope> earlierCache_;
    // The params of the rule running now, while its body runs.
    const Scope* ruleScope_ = nullptr;
    // The header sources of the builtin C/C++ rule running now (CXX-012):
    // the files of its sources whose cxx.language isn't set and whose
    // extension is a header's, in sources order. They get no job.
    std::vector<Value> headerSources_;
    // The files of its sources whose extension is a header's, header
    // sources or not, in sources order: candidates of its other jobs
    // (CXX-012 rule 2).
    std::vector<Value> headerCandidates_;
    // The state a rule that has per_file params ran with, so that jolt
    // inspect finds their per-file values as its jobs got them (ENGINE-009).
    struct RanRule {
        const Use* use;
        RuleDef def;
        std::map<std::string, ParamSource> sources;
        std::map<std::string, ValueType> paramTypes;
        std::map<std::string, ValueOrigin> origins;
        std::map<std::string, TaskValue> values;
        std::map<std::string, std::string> perFileHere;
        Scope scope;  // its params
        std::vector<Value> received;  // the values of its param sources
        std::map<std::string, Scope> earlier{};  // earlierCache_ while it is entered
    };
    std::vector<RanRule> ranRules_;
    const Value& deps_;
    // The candidate headers of the compiles declared last, with the
    // task's own headers they were made from (IDENT-002).
    std::optional<std::pair<std::vector<Value>, cxx::CandidateHeaders>> candidates_;
    // The locks of java toolchains, read and checked once, by toolchain:
    // the lock, or why it can't be used (JAVA-001 rule 6).
    std::map<std::string, std::variant<java::Lock, std::string>> javaLocks_;
    // A list of <groupId>:<artifactId> entries as the lock of the
    // configuration's java toolchain keys them, <groupId>:<artifactId>:
    // <version>[:<classifier>]; an entry the lock doesn't hold stays as it
    // is (its java.compile job reported it).
    Value javaMavenKeys(const Value& v) {
        const Toolchain* jt = config_ ? config_->JavaToolchain() : nullptr;
        if (!jt || jt->lock.empty() || v.kind != Value::Kind::list) return v;
        const auto& checked = javaLock(*jt);
        const auto* lock = std::get_if<java::Lock>(&checked);
        if (!lock) return v;
        std::vector<Value> out;
        for (const auto& item : v.items) {
            const java::LockEntry* e = lock->entries.contains(item.Plain()) ? &lock->entries.at(item.Plain()) : lock->Find(item.Plain());
            out.push_back(e ? Value::String(e->coordinate.Key()) : item);
        }
        Value r = v;
        r.items = std::move(out);
        return r;
    }
    const std::variant<java::Lock, std::string>& javaLock(const Toolchain& t) {
        auto it = javaLocks_.find(t.name);
        if (it == javaLocks_.end()) {
            it = javaLocks_.emplace(t.name, java::CheckLock(readFile(ctx_.disk, inWorkspace(ctx_.workspace, t.lock)), t.name, t.lock, t.artifacts.list, t.boms.list,
                                                            t.exclusions.list))
                     .first;
        }
        return it->second;
    }
    // Its jobs' arguments and fields, the same in most of its jobs, made one
    // value each whose storage they share.
    ValueInterner interned_;
    // The lists its rules' expressions joined, which their for each blocks
    // join again for each element.
    JoinedLists joined_;
    void intern(DeclaredJob& j) {
        if (!j.run.empty()) {
            for (auto& a : j.run.Mut()) interned_.Intern(a);
            shareRun(j);
        }
        for (auto& [name, v] : j.fields) interned_.Intern(v);
    }
    // The arguments that its jobs of a kind begin with, as one list they
    // share: a task's compiles have the same arguments before those of
    // their source, an argument for each include directory among them, and
    // each would hold its own vector of them. What the second job of a
    // kind begins with as the first does is that list, and a later job
    // that begins with it is that list and then its own arguments, in runs
    // (JoinLater): the same arguments in the same order, which who reads
    // them by their runs doesn't copy. The first job keeps its vector.
    struct SharedRun {
        CowVector<Value> first;  // the first job's, until the second is seen
        CowVector<Value> lead;   // what they begin with
    };
    std::map<std::string, SharedRun> sharedRuns_;
    void shareRun(DeclaredJob& j) {
        // Fewer aren't kept in runs (KeepLastLater), and aren't worth it.
        if (j.run.size() < KeepLastLater) return;
        const std::vector<Value>& run = j.run.Get();
        SharedRun& s = sharedRuns_[j.kind];
        if (s.lead.empty()) {
            if (s.first.empty()) {
                s.first = j.run;
                return;
            }
            const std::vector<Value>& first = s.first.Get();
            std::size_t n = 0;
            while (n < first.size() && n < run.size() && Identical(first[n], run[n])) ++n;
            if (n < KeepLastLater / 2) {
                s.first = j.run;  // this one's, for the next
                return;
            }
            s.lead = CowVector<Value>(std::vector<Value>(run.begin(), run.begin() + static_cast<std::ptrdiff_t>(n)));
            s.first.clear();
        }
        const std::vector<Value>& lead = s.lead.Get();
        if (run.size() < lead.size()) return;
        for (std::size_t k = 0; k < lead.size(); ++k) {
            if (!Identical(lead[k], run[k])) return;
        }
        j.run = JoinLater({s.lead, CowVector<Value>(std::vector<Value>(run.begin() + static_cast<std::ptrdiff_t>(lead.size()), run.end()))});
    }
    std::string prefix_;
    bool inspect_ = false;  // for jolt inspect: find per_file (ENGINE-009)
    TaskEvaluation out_;
    // The fields resources blocks set (DSL-014): the task's, by job kind
    // ("" for every job), and each job's own, by its index in out_.jobs.
    struct ResourceFields {
        std::optional<std::int64_t> cpus, memory, timeout;
    };
    std::map<std::string, ResourceFields> taskResources_;
    std::set<std::string> partNames_;  // names its class gives its body (DSL-010)
    std::map<std::size_t, ResourceFields> jobResources_;
    // The cxx.pch jobs the rule running now declared, by language, which
    // become jobs of the task once a compile uses them (CXX-016 rule 4).
    struct PendingPch {
        DeclaredJob job;
        std::optional<ResourceFields> resources;
        std::string id;  // once declared
    };
    std::map<std::string, PendingPch> pendingPch_;

    [[noreturn]] void fail(const std::string& file, Pos pos, std::string msg) const { throw Fail{Error{file, pos, std::move(msg)}}; }

    // The directory relative paths and glob patterns written in a rule
    // file, a host program's or a preset's file resolve against: the file's
    // own, but a builtin rule file has none, so the task's recipe directory
    // (DSL-002). A part of the task's body has dir_ (PathDir).
    std::string ownDir(const std::string& file) const { return file.starts_with("<builtin>/") ? taskDir_ : fileDir(file); }

    // The context of an expression written in file, its relative paths and
    // glob patterns relative to dir.
    EvalContext contextAt(const std::string& file, const std::string& dir) const {
        EvalContext c = ctx_;
        c.file = file;
        c.path_dir = dir;
        if (file.ends_with(".rules")) c.direct = nullptr;  // a rule reads deps, never a task by name (DSL-009)
        return c;
    }

    Value eval(const Expr& e, const Scope& scope, const std::string& file, const std::string& dir, std::optional<ValueType> t = std::nullopt) {
        auto r = Evaluate(e, scope, contextAt(file, dir), t);
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        return std::get<Value>(r);
    }

    // A value given to a param whose type is known only when a rule reads
    // it, as a task-scope assignment's: a single identifier keeps its name,
    // which an enum type that lists it takes as its value (DSL-041 rule 3).
    Value evalPiece(const Expr& e, const Scope& scope, const std::string& file, const std::string& dir) {
        EvalContext c = contextAt(file, dir);
        c.bare_names = true;
        auto r = Evaluate(e, scope, c);
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        return std::get<Value>(r);
    }

    bool holds(const std::vector<Guard>& guards) const {
        if (guards.empty()) return true;
        auto r = GuardsHold(guards, *config_, ctx_);
        if (auto* e = std::get_if<Error>(&r)) throw Fail{*e};
        return std::get<bool>(r);
    }

    // The case of a switch that applies (DSL-013).
    const Body* matchingCase(const Stmt& s, const Scope& scope, const std::string& file, const std::string& dir) {
        auto r = MatchSwitch(s, scope, contextAt(file, dir));
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        return std::get<const Body*>(r);
    }

    // ---- locals (DSL-029)

    // The families of the rules the task uses, in any part and case, which a
    // local can't be named like.
    std::map<std::string, std::string> families_;
    void collectFamilies() {
        std::function<void(const Stmt&)> scan = [&](const Stmt& st) {
            if (st.kind == Stmt::Kind::use && st.target.size() >= 2 && st.target[0] == "rule") {
                if (auto def = rules_(joined(st.target, 1))) families_.try_emplace(def->family, def->name);
            }
            for (const auto& c : st.cases) {
                for (const auto& inner : c.body.stmts) scan(inner);
            }
        };
        for (const auto& part : PartsOf(t_)) {
            for (const Stmt* st : part.stmts) scan(*st);
        }
    }

    // A let in the task's body or a block of it: a name the task's
    // statements can read is an error, as is one a local of an enclosing
    // block has (DSL-029).
    void defineLocal(const Stmt& s, Scope& scope, const std::string& file, const std::string& dir, const Scope* reads = nullptr) {
        auto other = [&](const std::string& n) -> std::string {
            if (n == "deps" || n == "exports" || n == "config") return std::format("\"{}\"", n);
            for (const auto& [k, v] : params_) {
                if (k == n) return std::format("the param \"{}\"", n);
            }
            if (partNames_.contains(n)) return std::format("the param \"{}\"", n);
            if (resultNames_.contains(n)) return std::format("the result \"{}\"", n);
            if (const DirectDeps* dd = ctx_.direct) {
                for (const auto& [task, where] : dd->entries) {
                    if (task == n || task.starts_with(n + ".")) return std::format("the dependency \"{}\"", task);
                }
                for (const auto& [task, arts] : dd->artifacts) {
                    if (task == n || task.starts_with(n + ".")) return std::format("the dependency \"{}\"", task);
                }
            }
            if (auto f = families_.find(n); f != families_.end()) return std::format("the family \"{}\" of rule.{}", n, f->second);
            return {};
        };
        if (auto e = DefineLocal(s, scope, contextAt(file, dir), other, reads)) throw Fail{*e};
    }

    // An assignment to a visible local, which can't be changed (DSL-029).
    void changesLocal(const Stmt& s, const Scope& scope, const std::string& file) const {
        if (s.target.size() != 1) return;
        if (const LetSite* l = scope.Local(s.target[0])) {
            fail(file, s.pos,
                 std::format("\"{}\" is a local, defined by its let on {} line {}, and a local can't be changed", s.target[0], l->file, l->pos.line));
        }
    }

    // ---- the task body

    // One statement of the task's body, written in file_.
    void collectOne(const Stmt& s, Scope& scope) {
        switch (s.kind) {
        case Stmt::Kind::let_:
            defineLocal(s, scope, file_, dir_);
            break;
        case Stmt::Kind::assign: {
            std::string name = joined(s.target);
            changesLocal(s, scope, file_);
            if (name == "requires" || name == "local") break;  // instantiation reads them (DSL-007, DIST-006)
            if (name == "env") {
                Value v = eval(*s.value, scope, file_, dir_, ValueType::ListOf(ValueType::Of(ValueType::Kind::string)));
                if (s.op == "=") out_.env.clear();
                for (const auto& item : v.items) {
                    // The sandbox sets these itself (DSL-003, SANDBOX-001 rule 9).
                    static const std::set<std::string> sandboxSets = {"PATH", "HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ",
                                                                      "PYTHONDONTWRITEBYTECODE", "USER", "LOGNAME", "SystemRoot",
                                                                      "NUMBER_OF_PROCESSORS", "LOCALAPPDATA"};
                    if (sandboxSets.contains(item.Plain())) {
                        fail(file_, s.pos,
                             std::format("env names \"{}\", which the sandbox sets in every job; env lists variables of the client's environment "
                                         "for the task's jobs",
                                         item.Plain()));
                    }
                    out_.env.push_back(item.Plain());
                }
                break;
            }
            auto& tv = values_[name];
            if (!tv.from_task) {
                tv.first = s.pos;
                tv.first_file = file_;
            }
            // Only the task's own assignments must be declared by its rules
            // (DSL-019), and those of overrides, also of a base's (DSL-028).
            if (!inheritedPart_ || overridePart_) tv.from_task = true;
            tv.pieces.push_back(Piece{s.op, evalPiece(*s.value, scope, file_, dir_), file_, dir_, s.value->pos, false, originAt(partOrigin_, file_, s.pos)});
            break;
        }
        case Stmt::Kind::inherit:
            fail(file_, s.pos, "\"inherit\" belongs in a rule's use block, as use rule.cxx.library { inherit none }");
        case Stmt::Kind::use:
            // Only a use of a rule has a result (DSL-008).
            if (!s.result.empty() && (s.target.size() < 2 || s.target[0] != "rule")) {
                fail(file_, s.pos, std::format("only a use of a rule has a result, as {} = use rule.pb, not {} = use {}", s.result, s.result,
                                               joined(s.target)));
            }
            if (auto preset = UsedPreset(s)) {
                std::vector<std::string> chain;
                applyPreset(*preset, file_, s.pos, chain, presetPieces_, nullptr, finalAt(s, file_), &finalAppends_, &finalPresets_);
                break;
            }
            // A capability belongs in a rule or a use block (SANDBOX-004).
            if (UsesCapability(s)) throw Fail{MisplacedCapability(file_, s)};
            // A task grants a host program in a use block (DSL-015).
            if (UsesHost(s)) throw Fail{MisplacedHost(file_, s)};
            if (UsesConfig(s)) break;  // the instance's configuration already (DSL-007)
            if (s.target.size() < 2 || s.target[0] != "rule") {
                fail(file_, s.pos, std::format("a task uses rules, as use rule.cxx.library, not \"{}\"", joined(s.target)));
            }
            // A use line of a rule that a task of its chain of bases uses
            // amends that use line's block (DSL-019 rule 3).
            if (amendInherited(s, scope)) break;
            uses_.push_back(Use{joined(s.target, 1), &s, file_, dir_, scope});
            uses_.back().level = level_;
            break;
        case Stmt::Kind::param:
            break;  // bound already (DSL-004)
        case Stmt::Kind::switch_:
            if (const Body* b = matchingCase(s, scope, file_, dir_)) {
                // A case is a block: its lets are visible in it only (DSL-029).
                Scope in = scope;
                if (auto e = BlockLets(b->stmts, in, file_)) throw Fail{*e};
                for (const auto& inner : b->stmts) collectOne(inner, in);
            }
            break;
        case Stmt::Kind::block:
            if (s.keyword == "export" && s.label && DottedName(*s.label) == "env") {
                envBlock(s, scope);  // DSL-016
                break;
            }
            if (s.keyword == "export") {
                exports_.push_back(ExportRef{&s, file_, dir_, scope});
                break;
            }
            if (s.keyword == "file") {
                fileBlock(s, scope);
                break;
            }
            if (s.keyword == "resources") {
                std::string kind = s.label ? DottedName(*s.label) : std::string();
                if (s.label && (kind.empty() || (kind != "job" && !cxx::IsPrimitive(kind)))) {
                    fail(file_, s.pos, std::format("there is no job kind \"{}\"; resources names a primitive, as cxx.link, or job",
                                                   s.label ? FormatExpr(*s.label) : std::string()));
                }
                auto fields = resourcesBlock(s, scope, file_, dir_);
                auto& to = taskResources_[kind];
                if (fields.cpus) to.cpus = fields.cpus;
                if (fields.memory) to.memory = fields.memory;
                if (fields.timeout) to.timeout = fields.timeout;
                break;
            }
            fail(file_, s.pos, std::format("\"{}\" blocks in tasks aren't implemented yet", s.keyword));
        case Stmt::Kind::for_each:
            // A statement of a rule's body (DSL-003, DSL-008).
            fail(file_, s.pos,
                 "for each belongs in a rule's body, not in a task's: a task computes a list with a comprehension, as "
                 "[for x in xs: expr], or a map with {for x in xs: key = value}");
        default:
            fail(file_, s.pos, "this statement isn't allowed in a task");
        }
    }

    // A use rule.<name> line of a task, or of a base in its chain, for a rule
    // that a task earlier in the chain uses: it amends that use line's
    // block, which then applies as if its statements were written at the
    // end of that block (DSL-019 rule 3). An error if that task uses the
    // rule more than once, or if the line is assigned or has no block.
    // False if no earlier task uses the rule.
    bool amendInherited(const Stmt& s, const Scope& scope) {
        const std::string rule = joined(s.target, 1);
        std::vector<Use*> found;
        for (auto& u : uses_) {
            if (u.rule == rule && u.level != level_) found.push_back(&u);
        }
        if (found.empty()) return false;
        if (found.size() > 1) {
            std::string lines;
            for (std::size_t k = 0; k < found.size(); ++k) {
                lines += std::format("{}{} line {}", k == 0 ? "" : k + 1 == found.size() ? " and " : ", ", found[k]->file, found[k]->stmt->pos.line);
            }
            fail(file_, s.pos,
                 std::format("\"use {}\": the task \"{}\" inherits more than one use line of rule.{}, at {}, so a use block can't amend one of them",
                             joined(s.target), t_.name, rule, lines));
        }
        const Use& base = *found.front();
        if (!s.result.empty()) {
            fail(file_, s.pos,
                 std::format("\"{} = use {}\": the task \"{}\" inherits the use line of rule.{} on {} line {}, and a derived task doesn't use a rule "
                             "again; amend it with use {} {{ ... }}",
                             s.result, joined(s.target), t_.name, rule, base.file, base.stmt->pos.line, joined(s.target)));
        }
        if (!s.body) {
            fail(file_, s.pos,
                 std::format("\"use {}\": the task \"{}\" already uses rule.{}, by the use line it inherits on {} line {}; amend that use line with "
                             "use {} {{ ... }}",
                             joined(s.target), t_.name, rule, base.file, base.stmt->pos.line, joined(s.target)));
        }
        found.front()->amends.push_back(Use{rule, &s, file_, dir_, scope});
        return true;
    }

    // One statement of an override of the task (DSL-028), written in file_,
    // as CollectOverrides allowed it: values and requires as in the task's
    // body; a use preset line applies where it stands, with the presets of
    // the override's workspace; a use rule.<name> line names a rule the task
    // uses once, and its block applies after the task's own use block of it.
    void collectOverride(const Stmt& s, Scope& scope, const PresetLookup& presets) {
        if (auto preset = UsedPreset(s)) {
            std::vector<std::string> chain;
            std::map<std::string, std::vector<Piece>> pieces;
            applyPreset(*preset, file_, s.pos, chain, pieces, &presets, finalAt(s, file_), &finalAppends_, &finalPresets_);
            for (auto& [name, ps] : pieces) {
                auto& tv = values_[name];
                tv.pieces.insert(tv.pieces.end(), ps.begin(), ps.end());
            }
            return;
        }
        // A switch's case that applies holds override statements (DSL-013).
        if (s.kind == Stmt::Kind::switch_) {
            if (const Body* b = matchingCase(s, scope, file_, dir_)) {
                Scope in = scope;
                if (auto e = BlockLets(b->stmts, in, file_)) throw Fail{*e};
                for (const auto& inner : b->stmts) collectOverride(inner, in, presets);
            }
            return;
        }
        if (s.kind != Stmt::Kind::use) {
            collectOne(s, scope);  // values, requires and resources blocks, as in the task's body
            return;
        }
        const std::string rule = joined(s.target, 1);
        std::vector<Use*> found;
        for (auto& u : uses_) {
            if (u.rule == rule) found.push_back(&u);
        }
        if (found.empty()) {
            fail(file_, s.pos,
                 std::format("\"use {}\": the task \"{}\" doesn't use the rule \"{}\", and an override can't add a rule to a task; it amends the "
                             "use blocks of the rules the task uses",
                             joined(s.target), t_.name, rule));
        }
        // Those that apply in the instance's configuration, its switches' cases chosen.
        if (found.size() > 1) {
            std::string lines;
            for (std::size_t k = 0; k < found.size(); ++k) {
                lines += std::format("{}{} line {}", k == 0 ? "" : k + 1 == found.size() ? " and " : ", ", found[k]->file, found[k]->stmt->pos.line);
            }
            fail(file_, s.pos,
                 std::format("\"use {}\": the task \"{}\" uses the rule \"{}\" more than once, at {}, so an override's use block can't amend "
                             "one of them",
                             joined(s.target), t_.name, rule, lines));
        }
        found.front()->amends.push_back(Use{rule, &s, file_, dir_, scope, presets, true});
    }

    // export env { NAME = "value"  LIST += ["entry"] } (DSL-016). ${root} is
    // where the task's outputs are staged, a placeholder until a job runs.
    void envBlock(const Stmt& s, const Scope& scope) {
        static const std::set<std::string> sandboxSets = {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ",
                                                          "USER", "LOGNAME", "SystemRoot", "NUMBER_OF_PROCESSORS", "LOCALAPPDATA"};
        Scope inner(&scope);
        inner.Set("root", Value::Placeholder("root"));
        for (const auto& st : s.body->stmts) {
            if (st.kind != Stmt::Kind::assign || st.target.size() != 1) {
                fail(file_, st.pos, "an export env block holds NAME = \"value\" and NAME += [\"entry\"] statements");
            }
            const std::string& name = st.target[0];
            if (sandboxSets.contains(name)) fail(file_, st.pos, std::format("{} is set by the sandbox and can't be exported", name));
            if (name == "PATH" && st.op == "=") fail(file_, st.pos, "PATH can only be added to, as PATH += [\"${root}/bin\"]");
            EnvExport e;
            e.name = name;
            e.op = st.op;
            e.file = file_;
            e.pos = st.pos;
            if (st.op == "=") {
                e.values.push_back(eval(*st.value, inner, file_, dir_, ValueType::Of(ValueType::Kind::string)));
            } else {
                e.values = eval(*st.value, inner, file_, dir_, ValueType::ListOf(ValueType::Of(ValueType::Kind::string))).items;
            }
            out_.env_exports.push_back(std::move(e));
        }
    }

    // file "<pattern>" { name = value  name += value ... } (DSL-012).
    void fileBlock(const Stmt& s, const Scope& scope) {
        FileBlock b;
        b.pos = s.pos;
        b.file = file_;
        b.component = componentFiles_;
        if (!s.label || s.label->kind != Expr::Kind::string) fail(file_, s.pos, "a file block names a pattern: file \"src/a.cpp\" { ... }");
        b.pattern = eval(*s.label, scope, file_, dir_, ValueType::Of(ValueType::Kind::string)).Plain();
        fileAssignments(s.body->stmts, scope, b);
        fileBlocks_.push_back(std::move(b));
    }

    // A file block's assignments, also in the cases of its switches that
    // apply (DSL-013).
    void fileAssignments(const std::vector<Stmt>& stmts, const Scope& outer, FileBlock& b) {
        // The block's lets, visible in it only (DSL-029).
        Scope scope = outer;
        if (auto e = BlockLets(stmts, scope, file_)) throw Fail{*e};
        for (const auto& st : stmts) {
            if (st.kind == Stmt::Kind::let_) {
                defineLocal(st, scope, file_, dir_);
                continue;
            }
            if (st.kind == Stmt::Kind::switch_) {
                if (const Body* c = matchingCase(st, scope, file_, dir_)) fileAssignments(c->stmts, scope, b);
                continue;
            }
            if (st.kind != Stmt::Kind::assign) fail(file_, st.pos, "a file block holds assignments, as cxx.defines += [\"X\"]");
            // A param is addressed by <family>.<name> there, as in task scope (DSL-012).
            if (st.target.size() == 1) {
                fail(file_, st.pos,
                     std::format("\"{}\" is a short name, and a file block sets a param by its task-scope address <family>.<name>, as cxx.{}",
                                 st.target[0], st.target[0]));
            }
            // A value that reads a result is read when a rule needs it (DSL-008).
            std::vector<std::pair<std::string, Pos>> names;
            wholeDottedNames(*st.value, names);
            bool later = false;
            for (const auto& [d, pos] : names) later = later || (resultNames_.contains(d.substr(0, d.find('.'))) && !scope.Find(d.substr(0, d.find('.'))));
            if (later) {
                b.assignments.emplace_back(joined(st.target), Piece{st.op, Value(), file_, dir_, st.value->pos, false, originAt(partOrigin_, file_, st.pos),
                                                                    std::make_shared<const LaterValue>(LaterValue{st.value.get(), scope})});
                continue;
            }
            b.assignments.emplace_back(joined(st.target),
                                       Piece{st.op, evalPiece(*st.value, scope, file_, dir_), file_, dir_, st.value->pos, false, originAt(partOrigin_, file_, st.pos)});
        }
    }

    // Whether a source matches a file block's pattern: a workspace file by
    // its path relative to the task's directory, a generated one by its path
    // in its producer's output directory.
    bool matches(const std::string& pattern, const Value& src) const {
        std::string rel = src.text;
        if (src.producer.empty() && !taskDir_.empty()) {
            if (!rel.starts_with(taskDir_ + "/")) return false;
            rel = rel.substr(taskDir_.size() + 1);
        }
        return GlobMatch(pattern, rel);
    }

    // The indices of the file blocks that match a source, in written order.
    const std::vector<std::size_t>& matchingBlocks(const Value& src) {
        if (matchingCount_ != fileBlocks_.size()) {
            matching_.clear();
            matchingCount_ = fileBlocks_.size();
        }
        auto key = std::pair{src.producer, src.text};
        auto it = matching_.find(key);
        if (it == matching_.end()) {
            std::vector<std::size_t> found;
            for (std::size_t k = 0; k < fileBlocks_.size(); ++k) {
                if (matches(fileBlocks_[k].pattern, src)) found.push_back(k);
            }
            it = matching_.emplace(std::move(key), std::move(found)).first;
        }
        return it->second;
    }

    // A value of the param name (at address) of the rule running now
    // outside its allowed values is an evaluation error at the assignment
    // that gives it (DSL-008 rule 39), for every rule: in its use block the
    // param is named by its short name and its address, in task scope by
    // its address.
    void checkAllowed(const std::string& name, const std::string& address, const Value& v, const std::vector<Value>& allowed,
                      const std::string& file, Pos pos) const {
        // none, the value of an optional param without one, isn't one of its values (DSL-033).
        if (v.IsNone() || std::find(allowed.begin(), allowed.end(), v) != allowed.end()) return;
        std::string list;
        for (const auto& a : allowed) list += (list.empty() ? "" : ", ") + a.String();
        std::string param = address;
        if (auto ps = sources_.find(name); ps != sources_.end() && !ps->second.block.empty()) param = std::format("{} ({})", name, address);
        fail(file, pos, std::format("the task \"{}\": {} can't be {}; it is one of {}", t_.name, param, v.String(), list));
    }

    // The same for a value outside the param's range, naming the limit in
    // words (DSL-043 rule 6); none isn't checked against it (rule 7).
    void checkRange(const std::string& name, const std::string& address, const Value& v, const IntRange& range, const std::string& file,
                    Pos pos) const {
        if (v.kind != Value::Kind::integer || range.Contains(v.i)) return;
        std::string param = address;
        if (auto ps = sources_.find(name); ps != sources_.end() && !ps->second.block.empty()) param = std::format("{} ({})", name, address);
        fail(file, pos, std::format("the task \"{}\": {} can't be {}; it is {}", t_.name, param, v.i, range.Words()));
    }

    // A per_file param's value for one source: the rule's value with the
    // matching file blocks applied in written order, which set it by its
    // address (DSL-012); nothing if none match. They are task-scope values
    // for the source, so its use block treats them as task scope: its
    // inherit may keep them out, = replaces them and += builds on them
    // (DSL-012 rule 11). A param whose use block reads task-scope values
    // (defines = cxx.defines) gets the per-file values of those for the
    // source: its right sides are read again with them (DSL-012, DSL-008).
    // last, if given, is set to the last file block that changed it, for
    // jolt inspect (ENGINE-009).
    std::optional<Value> perFileValue(const std::string& name, const std::string& address, const Value& src, const Scope& scope,
                                      const FileBlock** last = nullptr) {
        if (fileBlocks_.empty()) return std::nullopt;
        const Value* base = scope.Find(name);
        if (!base) return std::nullopt;
        static const ParamSource none;
        auto found = sources_.find(name);
        const ParamSource& ps = found == sources_.end() ? none : found->second;
        static const ValueOrigin unknown;
        auto origin = paramOrigins_.find(name);
        const ValueOrigin& baseOrigin = origin == paramOrigins_.end() ? unknown : origin->second;
        const std::vector<std::size_t>& blocks = matchingBlocks(src);
        if (blocks.empty()) return std::nullopt;
        // The file blocks' values at its own address reach it unless its use
        // block's inherit keeps them out, or the block reads that address
        // and so has them already (DSL-012 rule 11).
        const bool own = ps.inherits && !ps.reads.contains(address);
        // A use block that sets it with = replaces them, so they don't change
        // its value for jolt inspect (ENGINE-009).
        bool replaced = false;
        for (const auto& p : ps.preset) replaced = replaced || p.op == "=";
        for (const auto& entry : ps.block) replaced = replaced || (entry.stmt ? entry.stmt->op : entry.piece.op) == "=";
        bool reread = false;
        bool ownSet = false;
        for (std::size_t k : blocks) {
            const auto& b = fileBlocks_[k];
            for (const auto& [n, piece] : b.assignments) {
                if (ps.reads.contains(n)) reread = true;
                if (own && n == address) ownSet = true;
                if ((ps.reads.contains(n) || (own && !replaced && n == address)) && last) *last = &b;
            }
        }
        // A use block that sets it (its assignments, use <result> lines or
        // presets) applies to them as to the task-scope value it inherits,
        // so its value is found again with them (DSL-012 rule 11).
        if (ownSet && (!ps.block.empty() || !ps.preset.empty())) reread = true;
        TaskValue tv;
        bool any = false;
        if (reread) {
            const ValueType& type = paramTypes_.at(name);
            const Stmt* decl = nullptr;
            for (const auto& s : def_->stmt->body->stmts) {
                if (s.kind == Stmt::Kind::param && s.name == name) {
                    decl = &s;
                    break;
                }
            }
            // The params before it, which a default its right sides read may
            // read, as when the rule's params are filled (DSL-008); built once
            // per param, not per source. scope is always the rule's params,
            // never a loop's, so the cache holds for every caller.
            auto cached = earlierCache_.find(name);
            if (cached == earlierCache_.end()) {
                Scope e;
                e.Set("deps", deps_);
                for (const auto& s : def_->stmt->body->stmts) {
                    if (s.kind != Stmt::Kind::param) continue;
                    if (s.name == name) break;
                    if (const Value* v = scope.Find(s.name)) e.Set(s.name, *v);
                    if (const auto* allowed = scope.Allowed(s.name)) e.SetAllowed(s.name, *allowed);
                    if (const auto* range = scope.Range(s.name)) e.SetRange(s.name, *range);
                }
                cached = earlierCache_.emplace(name, std::move(e)).first;
            }
            const Scope& earlier = cached->second;
            const ValueOrigin byDefault{"default", {}, def_->file, decl ? decl->pos : Pos{}, false};
            TaskValue fresh;
            fresh.pieces = ps.inherited;
            // Its file blocks' values come after the task-scope ones it
            // inherited, before its use block's (DSL-012 rule 11).
            if (own) {
                for (std::size_t k : blocks) {
                    for (const auto& [n, piece] : fileBlocks_[k].assignments) {
                        if (n == address) fresh.pieces.push_back(read(piece));
                    }
                }
            }
            fresh.pieces.insert(fresh.pieces.end(), ps.preset.begin(), ps.preset.end());
            if (ps.fallback) fresh.pieces.insert(fresh.pieces.begin(), Piece{"=", *ps.fallback, def_->file, ownDir(def_->file), {}, /*typed=*/true, byDefault});
            earlier_ = &earlier;
            for (const auto& entry : ps.block) {
                if (!entry.stmt) {
                    fresh.pieces.push_back(entry.piece);
                    continue;
                }
                const Stmt* st = entry.stmt;
                const Use& in = entry.block ? *entry.block : *use_;
                Scope rs = readScope(*st->value, in, name, type, &src);
                // An unset address that no file block sets for src gives no value.
                if (std::string a = addressRead(*st->value, in.scope); !a.empty() && !rs.Find(a)) continue;
                fresh.pieces.push_back(Piece{st->op, evalPiece(*st->value, rs, in.file, in.dir), in.file, in.dir, st->value->pos, false, blockOrigin(in, st->pos)});
            }
            earlier_ = nullptr;
            // += of a value only a file block sets appends to the default.
            if (ps.defaulted && !fresh.pieces.empty() && fresh.pieces.front().op == "+=") {
                fresh.pieces.insert(fresh.pieces.begin(), Piece{"=", *base, def_->file, ownDir(def_->file), {}, /*typed=*/true, byDefault});
            }
            if (fresh.pieces.empty()) fresh.pieces.push_back(Piece{"=", *base, use_->file, use_->dir, {}, /*typed=*/true, baseOrigin});
            tv.pieces.push_back(Piece{"=", combine(address, fresh, type), t_.file, taskDir_, {}, /*typed=*/true, originOf(fresh)});
            any = true;
        } else {
            tv.pieces.push_back(Piece{"=", *base, t_.file, taskDir_, {}, /*typed=*/true, baseOrigin});
        }
        // Without a use block that sets it, the file blocks that set its own
        // address apply to its value.
        if (own && !reread) {
            for (std::size_t k : blocks) {
                for (const auto& [n, piece] : fileBlocks_[k].assignments) {
                    if (n != address) continue;
                    tv.pieces.push_back(read(piece));
                    any = true;
                }
            }
            // The += values of final presets come after the file blocks'
            // (DSL-020 rule 14): taken off the end of the task-wide value
            // and appended again.
            if (any) {
                std::vector<const Piece*> tail;
                std::size_t n = 0;
                for (const auto* list : {&configFinalAppends_, &finalAppends_}) {
                    for (const auto& [a, piece] : *list) {
                        if (a != address || piece.value.kind != Value::Kind::list) continue;
                        tail.push_back(&piece);
                        n += piece.value.items.size();
                    }
                }
                Value& head = tv.pieces.front().value;
                if (!tail.empty() && head.kind == Value::Kind::list && head.items.size() >= n) {
                    bool ends = true;
                    std::size_t at = head.items.size() - n;
                    for (const Piece* t : tail) {
                        for (const auto& x : t->value.items) ends = ends && head.items.at(at++).Plain() == x.Plain();
                    }
                    if (ends) {
                        head.items.erase(head.items.end() - static_cast<std::ptrdiff_t>(n), head.items.end());
                        for (const Piece* t : tail) tv.pieces.push_back(*t);
                    }
                }
            }
        }
        if (!any) return std::nullopt;
        Value v = combine(address, tv, paramTypes_.at(name));
        // Its allowed values, checked at the file block's assignment that
        // gives it, or else at the use block's (DSL-008 rule 39).
        // Its range is checked at the same place (DSL-043 rule 6).
        const auto* allowed = scope.Allowed(name);
        const auto* range = scope.Range(name);
        if (allowed || range) {
            std::pair<std::string, Pos> at{t_.file, {}};
            for (const auto& entry : ps.block) {
                if (entry.stmt && entry.stmt->value) at = {entry.block ? entry.block->file : use_->file, entry.stmt->value->pos};
            }
            for (std::size_t k : blocks) {
                for (const auto& [n, piece] : fileBlocks_[k].assignments) {
                    if (n == address || ps.reads.contains(n)) at = {piece.file, piece.pos};
                }
            }
            if (allowed) checkAllowed(name, address, v, *allowed, at.first, at.second);
            if (range) checkRange(name, address, v, *range, at.first, at.second);
        }
        return v;
    }

    // For jolt inspect (ENGINE-009): each source the task's rules received
    // that a file block matches, with the per_file params whose value for it
    // differs from the task-wide one, and the last file block that changed
    // each. The values are found as the rule's jobs get them (perFileValue),
    // with the state the rule ran with, for the sources that rule received;
    // a param that several rules declare is listed with the first one whose
    // value differs.
    void perFileValues() {
        if (fileBlocks_.empty() || ranRules_.empty()) return;
        std::map<std::string, std::map<std::string, PerFileValue>> differ;  // by source, then by address
        for (auto& ran : ranRules_) {
            const RuleDef* running = std::exchange(def_, &ran.def);
            enter(ran);
            std::set<std::string> seen;
            for (const auto& src : ran.received) {
                if (src.kind != Value::Kind::path || !seen.insert(src.String()).second) continue;
                auto& here = differ[src.String()];
                for (const auto& [p, address] : ran.perFileHere) {
                    if (here.contains(address)) continue;
                    const FileBlock* last = nullptr;
                    auto v = perFileValue(p, address, src, ran.scope, &last);
                    if (!v || !last || *v == *ran.scope.Find(p)) continue;
                    here.emplace(address, PerFileValue{address, std::move(*v), last->file, last->pos});
                }
            }
            enter(ran);  // swaps back
            def_ = running;
        }
        std::set<std::string> seen;
        for (const auto& src : received_) {
            if (src.kind != Value::Kind::path || !seen.insert(src.String()).second) continue;
            auto it = differ.find(src.String());
            if (it == differ.end()) continue;
            PerFileValues pf{src, {}};
            for (auto& [address, v] : it->second) pf.params.push_back(std::move(v));
            if (!pf.params.empty()) out_.per_file.push_back(std::move(pf));
        }
    }

    // Swaps the state of the rule running now with a rule's that ran.
    void enter(RanRule& ran) {
        std::swap(use_, ran.use);
        std::swap(sources_, ran.sources);
        std::swap(paramTypes_, ran.paramTypes);
        std::swap(paramOrigins_, ran.origins);
        std::swap(values_, ran.values);
        std::swap(earlierCache_, ran.earlier);
    }

    static ValueOrigin originAt(ValueOrigin o, const std::string& file, Pos pos) {
        o.file = file;
        o.pos = pos;
        return o;
    }

    // Where a task value came from (ENGINE-009): its last piece, and whether
    // the pieces since the last = (the first piece counts as one) built it
    // too.
    static ValueOrigin originOf(const TaskValue& tv) {
        ValueOrigin o = tv.pieces.back().from;
        std::size_t from = 0;
        for (std::size_t k = 0; k < tv.pieces.size(); ++k) {
            if (tv.pieces[k].op == "=") from = k;
        }
        o.others = tv.pieces.size() - from > 1;
        return o;
    }

    // The final value of a task value for a parameter of type t: each piece
    // converted in its own file, then = replaces and += appends.
    Value combine(const std::string& name, const TaskValue& tv, const ValueType& declared, bool treeFiles = false) {
        std::optional<Value> v;
        // The builtin rule.tree's files, and no other param, takes a
        // map<string, path> or a layout (FILES-001 rule 1, DSL-039 rule 5):
        // a layout if its value is one.
        ValueType t = declared;
        if (treeFiles && std::any_of(tv.pieces.begin(), tv.pieces.end(), [](const Piece& p) { return p.value.kind == Value::Kind::list; })) {
            t = ValueType::Of(ValueType::Kind::layout);
        }
        const bool listLike = t.kind == ValueType::Kind::list || t.kind == ValueType::Kind::layout;
        for (const auto& p : tv.pieces) {
            Value piece = p.value;
            // A placement given to a param that doesn't place files (DSL-039
            // rule 3), named with its location.
            if (t.kind != ValueType::Kind::layout && IsLayout(piece)) {
                fail(p.file, p.pos,
                     std::format("{} is a {}, which doesn't place files, and its value is placed with \"/\" or as: placements belong in a param of "
                                 "type layout, as rule.tree's files, or in a field of an export block",
                                 name, t.String()));
            }
            // A source of rule.tree read from an artifact's field that lists
            // one file, as app.bin.program, is that file (FILES-001 rule 3).
            if (name == "tree.files" && piece.kind == Value::Kind::map) {
                for (auto& [key, src] : piece.entries.Mut()) {
                    if (src.kind == Value::Kind::list && src.items.size() == 1 && src.items[0].kind == Value::Kind::path) src = Value(src.items[0]);
                }
            }
            if (!p.typed) {
                // A name the param's enum type doesn't list (DSL-041 rule 4),
                // where it is written.
                if (auto m = FindEnumMisfit(p.op == "+=" && t.kind == ValueType::Kind::list && piece.kind != Value::Kind::list ? Value::List({piece}) : piece, t)) {
                    throw Fail{EnumMisfitError(*m, std::format("the task \"{}\": {}", t_.name, name), p.file, p.pos)};
                }
                auto r = Coerce(std::move(piece), t, p.pos, contextAt(p.file, p.dir));
                if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
                piece = std::get<Value>(r);
            }
            if (p.op == "=" || !v) {
                if (p.op == "+=" && !listLike) fail(p.file, p.pos, std::format("\"+=\" adds to a list, and \"{}\" is a {}", name, t.String()));
                v = std::move(piece);
            } else {
                if (!listLike) fail(p.file, p.pos, std::format("\"+=\" adds to a list, and \"{}\" is a {}", name, t.String()));
                v->items.Append(piece.items);
            }
        }
        // Two places of the whole layout that evaluation knows are one
        // path (DSL-039 rule 6), at the last piece.
        if (t.kind == ValueType::Kind::layout && tv.pieces.size() > 1) {
            const Piece& last = tv.pieces.back();
            auto r = Coerce(*v, t, last.pos, contextAt(last.file, last.dir));
            if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        }
        return *v;
    }


    // A value an earlier use line provided into task scope reaches a param
    // of a later rule of the family by its address (DSL-008), and must be
    // of the param's type like any value (DSL-002): oci.digest, the path of
    // the file rule.oci.pull writes the digest in, never becomes the digest
    // string of a later rule.oci.pull (DOCKER-002). Only a provided value
    // that the param's value keeps counts, not one the use block replaces.
    void providedTypes(const TaskValue& tv, const ValueType& t, const std::string& address, const std::string& param, const RuleDef& def,
                       const Use& u) {
        for (std::size_t k = 0; k < tv.pieces.size(); ++k) {
            const Piece& p = tv.pieces[k];
            if (p.from.kind != "provided") continue;
            bool replaced = false;
            for (std::size_t n = k + 1; n < tv.pieces.size(); ++n) replaced = replaced || tv.pieces[n].op == "=";
            if (replaced) continue;
            Value v = p.value;
            if (p.op == "+=" && t.kind == ValueType::Kind::list && v.kind != Value::Kind::list) v = Value::List({v});
            if (std::holds_alternative<Value>(Coerce(std::move(v), t, p.pos, contextAt(p.file, p.dir)))) continue;
            fail(u.file, u.stmt->pos,
                 std::format("the param \"{}\" ({}) of rule.{} is a {}, and would receive {}, a {} that rule.{} provides on {}:{}; set {} in "
                             "this use block, leave it out with inherit, or assign the earlier use to a result",
                             param, address, def.name, t.String(), address, p.value.TypeName(), p.from.name, p.use_file, p.use_pos.line, param));
        }
    }

    // rule.cxx.config's params are set in its use block only, and have no
    // task-scope address: cxx.defines stays the defines of the task's
    // compiles, which rule.cxx.library and rule.cxx.executable declare, and
    // a task that uses rule.cxx.config alone declares none of cxx.defines,
    // cxx.values and so on (CXX-020 rule 2, DSL-008 rules 14 and 15).
    static bool unaddressed(const RuleDef& def) { return def.name == "cxx.config" && def.file.starts_with("<builtin>/"); }

    // rule.oci.pull's name, digest and platform identify the image it pulls:
    // they come only from its use block and their defaults, never from
    // task scope, so neither a task-scope oci.name nor what an earlier
    // unassigned rule.oci.pull provided reaches them (DSL-008 rules 8 and
    // 21, DOCKER-002 rule 9).
    static bool ownBlockOnly(const RuleDef& def, const std::string& param) {
        if (unaddressed(def)) return true;  // CXX-020 rule 2
        // rule.helm.pull's params too (K8S-005 rule 1).
        if (def.name == "helm.pull" && def.file.starts_with("<builtin>/")) return param == "chart" || param == "version" || param == "digest";
        return def.name == "oci.pull" && def.file.starts_with("<builtin>/") && (param == "name" || param == "digest" || param == "platform");
    }

    // rule.oci.push's archive, once an earlier use line of the task, a
    // rule.oci.pull or rule.oci.build, provided oci.archive: it defaults to
    // the archive of the task's own image artifact, not to its dependencies'
    // images, and the provided path never reaches it (DOCKER-003 rule 3).
    bool ownImageDefault(const RuleDef& def, const std::string& param) const {
        if (def.name != "oci.push" || !def.file.starts_with("<builtin>/") || param != "archive") return false;
        auto it = values_.find("oci.archive");
        return it != values_.end() &&
               std::any_of(it->second.pieces.begin(), it->second.pieces.end(), [](const Piece& p) { return p.from.kind == "provided"; });
    }
    Value ownImageArchive(const ValueType& type, const std::string& file, Pos pos) const {
        Value v = Value::List({});
        if (auto img = out_.exports.find("image"); img != out_.exports.end()) {
            if (auto a = img->second.find("archive"); a != img->second.end()) v = a->second;
        }
        auto r = Coerce(std::move(v), type, pos, contextAt(file, ownDir(file)));
        if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
        return std::get<Value>(r);
    }

    // The params of builtin rules that name the root of a project rather
    // than a file or directory to read take workspace paths only (DSL-008
    // rule 36): a path that a job produces, of the task or of a dependency,
    // is an error naming the rule, the param and where it is given.
    static bool takesWorkspacePathsOnly(const RuleDef& def, const std::string& param) {
        if (!def.file.starts_with("<builtin>/")) return false;
        static const std::set<std::pair<std::string, std::string>> only{
            {"go.executable", "module"},   {"go.test", "module"},   {"protobuf.go", "module"},   {"flatbuffers.go", "module"},
            {"rust.executable", "workspace"}, {"rust.test", "workspace"}, {"oci.build", "source"}};
        return only.contains({def.name, param});
    }

    static bool isBuiltin(const RuleDef& def, const std::string& name) { return def.name == name && def.file.starts_with("<builtin>/"); }

    // A precompiled header in a task with C++20 modules is an error naming
    // the task, where it sets the param and both params (CXX-016 rule 2).
    void pchWithModules(const Use& u, const RuleDef& def, const Scope& scope) {
        const Value* modules = scope.Find("modules");
        if (!modules || modules->kind != Value::Kind::boolean || !modules->b) return;
        for (const char* key : {"pch", "c_pch"}) {
            const Value* v = scope.Find(key);
            if (!v || v->kind != Value::Kind::path) continue;
            std::string file = t_.file;
            Pos pos = u.stmt->pos;
            if (auto b = blockPos_.find(key); b != blockPos_.end()) {
                file = b->second.first;
                pos = b->second.second;
            } else if (auto tv = values_.find(Address(def, key)); tv != values_.end() && !tv->second.first_file.empty()) {
                file = tv->second.first_file;
                pos = tv->second.first;
            }
            fail(file, pos,
                 std::format("the task \"{}\" sets {} = \"{}\" with {} = true: a precompiled header and C++20 modules don't go together; "
                             "set {} = none or {} = false",
                             t_.name, Address(def, key), v->text, Address(def, "modules"), Address(def, key), Address(def, "modules")));
        }
    }

    // The builtin rules whose sources may hold header sources (CXX-012).
    static bool cxxSourcesRule(const RuleDef& def) {
        return isBuiltin(def, "cxx.library") || isBuiltin(def, "cxx.executable") || isBuiltin(def, "cxx.tidy");
    }

    // The header sources of the rule whose params are scope (CXX-012 rule
    // 1): the files of its sources with a header's extension whose
    // language, with the file blocks that match them (DSL-012), is "".
    // candidates gets every file of its sources with a header's extension,
    // whatever its language (rule 2).
    std::vector<Value> headerSourcesOf(const Scope& scope, std::vector<Value>& candidates) {
        std::vector<Value> out;
        candidates.clear();
        const Value* sources = scope.Find("sources");
        if (!sources || sources->kind != Value::Kind::list) return out;
        const Value* language = scope.Find("language");
        auto address = perFileHere_.find("language");
        for (const auto& src : sources->items) {
            if (src.kind != Value::Kind::path || !cxx::IsHeaderSource(src.text)) continue;
            if (std::find(candidates.begin(), candidates.end(), src) == candidates.end()) candidates.push_back(src);
            std::optional<Value> own;
            if (address != perFileHere_.end()) own = perFileValue("language", address->second, src, scope);
            const Value* lang = own ? &*own : language;
            if (lang && !lang->Plain().empty()) continue;
            if (std::find(out.begin(), out.end(), src) == out.end()) out.push_back(src);
        }
        return out;
    }

    // The sources of rule.tree's files as its use block writes them, before
    // they become paths: a workspace path that is absolute or leads above
    // the workspace root is an error naming the task, the key, the source
    // and the line of the entry (FILES-001 rule 3).
    // A list of several paths, as an artifact's field that lists several
    // programs, is no source either.
    void treeSourcesInWorkspace(const Value& v, const Expr& written, const std::string& file, const std::string& dir) const {
        if (v.kind != Value::Kind::map) return;
        for (const auto& [key, src] : v.entries) {
            Pos pos = written.pos;
            if (written.kind == Expr::Kind::map) {
                for (const auto& en : written.entries) {
                    if (en.key == key) pos = en.pos;
                }
            }
            if (src.kind == Value::Kind::list && src.items.size() != 1) {
                fail(file, pos,
                     std::format("the task \"{}\": tree.files maps \"{}\" to a list of {} paths, {}; a source is one file or directory", t_.name, key,
                                 src.items.size(), src.String()));
            }
            if (src.kind != Value::Kind::string || !src.IsPlainString()) continue;
            const std::string rel = src.Plain();
            if (ResolvePath(dir, rel)) continue;
            fail(file, pos,
                 std::format("the task \"{}\": tree.files maps \"{}\" to the source \"{}\", which lies outside the workspace; a source is a path in the "
                             "workspace, a dependency's artifact or an earlier result",
                             t_.name, key, rel));
        }
    }

    // Where the entry key of the map param of the rule running now is
    // written: in the last assignment of its use block that writes a map
    // holding it, or else nothing.
    std::optional<std::pair<std::string, Pos>> mapEntryAt(const std::string& param, const std::string& key) const {
        auto it = sources_.find(param);
        if (it == sources_.end()) return std::nullopt;
        for (auto b = it->second.block.rbegin(); b != it->second.block.rend(); ++b) {
            if (!b->stmt || !b->stmt->value || b->stmt->value->kind != Expr::Kind::map) continue;
            for (const auto& en : b->stmt->value->entries) {
                if (en.key == key) return std::pair{b->block ? b->block->file : use_->file, en.pos};
            }
        }
        return std::nullopt;
    }

    // A path in v that a job produces, if there is one.
    static const Value* producedPath(const Value& v) {
        if (v.kind == Value::Kind::path && !v.producer.empty()) return &v;
        for (const auto& seg : v.segments) {
            if (seg.kind == Segment::Kind::path && !seg.producer.empty()) return &v;
        }
        for (const auto& item : v.items) {
            if (const Value* p = producedPath(item)) return p;
        }
        for (const auto& [k, item] : v.entries) {
            if (const Value* p = producedPath(item)) return p;
        }
        return nullptr;
    }

    void workspaceOnly(const TaskValue& tv, const Value& v, const std::string& param, const std::string& address, const RuleDef& def, const Use& u) {
        if (!takesWorkspacePathsOnly(def, param) || !producedPath(v)) return;
        // Where the produced path is given: the last piece that holds one.
        std::string file = u.file;
        Pos pos = u.stmt->pos;
        for (const auto& p : tv.pieces) {
            if (!producedPath(p.value)) continue;
            file = p.file;
            pos = p.pos;
        }
        fail(file, pos,
             std::format("the param \"{}\" ({}) of rule.{} names the root of a project and takes workspace paths only, and receives {}, a "
                         "path that a job produces; give it a directory of the workspace",
                         param, address, def.name, producedPath(v)->String()));
    }

    // A direct dependency read as <task>.<artifact>.<field> can't share its
    // name, or its first part, with a name the task body reads: a param of
    // the task or of a rule it uses, a class's value, deps, exports or
    // config (DSL-009).
    void shadowedDependencies(const std::vector<ParamDecl>& own) {
        const DirectDeps* dd = ctx_.direct;
        if (!dd) return;
        std::map<std::string, std::string> readable;  // name -> what it is, for the error
        for (const char* n : {"deps", "exports", "config"}) readable.emplace(n, std::format("the name \"{}\"", n));
        for (const auto& p : own) readable.emplace(p.name, std::format("the param \"{}\" of the task", p.name));
        for (const auto& n : partNames_) readable.emplace(n, std::format("the value \"{}\" of its class", n));
        for (const auto& u : uses_) {
            auto def = rules_(u.rule);
            if (!def) continue;  // reported when the rule runs
            if (unaddressed(*def)) continue;  // CXX-020 rule 2
            for (const auto& s : def->stmt->body->stmts) {
                if (s.kind == Stmt::Kind::param) readable.emplace(Address(*def, s.name), std::format("the param \"{}\" of rule.{}", Address(*def, s.name), def->name));
            }
        }
        for (const auto& [name, where] : dd->entries) {
            for (const std::string& n : {name, name.substr(0, name.find('.'))}) {
                auto it = readable.find(n);
                if (it == readable.end()) continue;
                fail(where.first, where.second,
                     std::format("the dependency \"{}\" of \"{}\" has the name of {}, so {}.<artifact>.<field> can't read it; rename the task",
                                 name, t_.name, it->second, n));
            }
        }
    }

    // A task publishes the tree artifact of one unassigned use rule.tree
    // (FILES-001 rule 7): a second is an error naming the task and both
    // use lines.
    void oneUnassignedTree() const {
        const Use* first = nullptr;
        for (const auto& u : uses_) {
            if (u.rule != "tree" || !u.stmt->result.empty() || u.override_) continue;
            if (!first) {
                first = &u;
                continue;
            }
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.tree without a result on {}:{} and {}:{}, and publishes one tree artifact; assign the "
                             "others to results, as t = use rule.tree",
                             t_.name, first->file, first->stmt->pos.line, u.file, u.stmt->pos.line));
        }
    }

    // ---- results (DSL-008)

    // Each result's symbol can't be a name the task body reads (a param of
    // the task, a value of its class, deps, exports or config), the family
    // of a rule the task uses, a direct dependency's name or its first part,
    // or another result's symbol: an error naming both and the use line.
    void resultSymbols(const std::vector<ParamDecl>& own) {
        for (const auto& u : uses_) {
            const std::string& sym = u.stmt->result;
            if (sym.empty()) continue;
            auto clash = [&](const std::string& what) {
                fail(u.file, u.stmt->pos, std::format("the result \"{}\" has the name of {}; rename the result", sym, what));
            };
            if (auto it = resultUses_.find(sym); it != resultUses_.end()) {
                clash(std::format("the result on {}:{}", it->second->file, it->second->stmt->pos.line));
            }
            resultUses_.emplace(sym, &u);
            if (sym == "deps" || sym == "exports" || sym == "config") clash(std::format("the name \"{}\"", sym));
            for (const auto& p : own) {
                if (p.name == sym) clash(std::format("the param \"{}\" of the task", sym));
            }
            if (partNames_.contains(sym)) clash(std::format("the value \"{}\" of its class", sym));
            for (const auto& other : uses_) {
                auto def = rules_(other.rule);
                if (def && def->family == sym) clash(std::format("the family \"{}\" of rule.{}, which the task uses", sym, def->name));
            }
            if (const DirectDeps* dd = ctx_.direct) {
                for (const auto& [name, where] : dd->entries) {
                    // Both locations: the use line, and the requires entry (DSL-009).
                    if (name == sym || name.substr(0, name.find('.')) == sym) {
                        clash(std::format("the dependency \"{}\" required at {}:{}", name, where.first, where.second.line));
                    }
                }
            }
        }
    }

    // The names of a result's fields, for errors: "sources" and "headers".
    static std::string fieldNames(const Value& result) {
        if (result.entries.empty()) return "none";
        std::string out;
        for (std::size_t k = 0; k < result.entries.size(); ++k) {
            if (k > 0) out += k + 1 == result.entries.size() ? " and " : ", ";
            out += "\"" + result.entries[k].first + "\"";
        }
        return out;
    }

    // Reading a result whose use line hasn't run is an error naming it, and
    // reading a field it doesn't have is an error naming the field and the
    // fields it has, both where it is read (DSL-008). In a task's export
    // block (exported), the error names the block, which is applied with
    // the rule that defines its artifact (DSL-009).
    void resultReads(const Expr& e, const Scope& scope, const std::string& file, const Stmt* exported = nullptr) const {
        std::vector<std::pair<std::string, Pos>> names;
        wholeDottedNames(e, names);
        for (const auto& [d, pos] : names) {
            const std::string sym = d.substr(0, d.find('.'));
            auto use = resultUses_.find(sym);
            if (use == resultUses_.end() || scope.Find(sym)) continue;
            auto bound = results_.find(sym);
            if (bound == results_.end()) readBeforeUse(sym, file, pos, exported);
            if (d.find('.') == std::string::npos) continue;
            const std::string field = d.substr(sym.size() + 1, d.find('.', sym.size() + 1) - sym.size() - 1);
            bool has = false;
            for (const auto& [n, v] : bound->second.entries) has = has || n == field;
            if (!has) {
                fail(file, pos, std::format("the result \"{}\" has no field \"{}\"; its fields are {}", sym, field, fieldNames(bound->second)));
            }
        }
    }

    [[noreturn]] void readBeforeUse(const std::string& sym, const std::string& file, Pos pos, const Stmt* exported = nullptr) const {
        const Use& at = *resultUses_.at(sym);
        if (exported) {
            fail(file, pos,
                 std::format("the export block at {}:{} reads the result \"{}\" before its use line at {}:{}: a task's export block is applied "
                             "right after the export block of the rule that defines its artifact, and that rule is used before the result's use line",
                             file, exported->pos.line, sym, at.file, at.stmt->pos.line));
        }
        fail(file, pos,
             std::format("the result \"{}\" is read before its use line at {}:{} has run: a result is read in the use lines after its own", sym,
                         at.file, at.stmt->pos.line));
    }

    // A file block's piece with its value read: one that reads a result is
    // read now, with the results whose use lines have run (DSL-008).
    Piece read(const Piece& p) {
        if (!p.later) return p;
        Piece out = p;
        out.later = nullptr;
        resultReads(*p.later->expr, p.later->scope, p.file);
        Scope rs(&p.later->scope);
        addResults(*p.later->expr, p.later->scope, rs);
        out.value = evalPiece(*p.later->expr, rs, p.file, p.dir);
        return out;
    }

    // Binds into the results an expression reads that have run, unless
    // base names them.
    void addResults(const Expr& e, const Scope& base, Scope& into) const {
        if (results_.empty()) return;
        std::vector<std::pair<std::string, Pos>> names;
        wholeDottedNames(e, names);
        for (const auto& [d, pos] : names) {
            const std::string sym = d.substr(0, d.find('.'));
            if (base.Find(sym)) continue;
            if (auto it = results_.find(sym); it != results_.end() && !into.Find(sym)) into.Set(sym, it->second);
        }
    }

    // use <result> in the use block of the rule running now: appends each
    // field of the result that is a param of the rule to that param, as
    // <field> += <result>.<field> there would (DSL-008).
    void useResult(const Stmt& s, const Use& u, const RuleDef& def, const std::set<std::string>& params, std::map<std::string, TaskValue>& local) {
        const std::string sym = s.target.size() == 1 ? s.target[0] : std::string();
        if (s.target.size() != 1 || !resultUses_.contains(sym)) {
            fail(u.file, s.pos,
                 std::format("\"{}\" isn't a result of the task \"{}\": a use block uses presets, capabilities, host programs and results, as "
                             "use pb after pb = use rule.pb",
                             joined(s.target), t_.name));
        }
        auto bound = results_.find(sym);
        if (bound == results_.end()) readBeforeUse(sym, u.file, s.pos);
        bool any = false;
        for (const auto& [field, v] : bound->second.entries) {
            if (!params.contains(field)) continue;
            any = true;
            Piece piece{"+=", v, u.file, u.dir, s.pos, false, blockOrigin(u, s.pos)};
            local[field].pieces.push_back(piece);
            sources_[field].block.push_back({nullptr, std::move(piece)});
            blockPos_.try_emplace(field, u.file, s.pos);
        }
        if (!any) {
            fail(u.file, s.pos,
                 std::format("use {} adds nothing to rule.{}: the rule declares none of the fields of the result \"{}\", which are {}", sym, def.name,
                             sym, fieldNames(bound->second)));
        }
    }

    // A provides line that names a value by a dotted name, in a rule's
    // body, also in its loops and switches (DSL-008).
    static const Stmt* dottedProvides(const std::vector<Stmt>& stmts) {
        for (const auto& s : stmts) {
            if (s.kind == Stmt::Kind::provides && s.name.find('.') != std::string::npos) return &s;
            if (s.kind == Stmt::Kind::for_each && s.body) {
                if (const Stmt* p = dottedProvides(s.body->stmts)) return p;
            }
            if (s.kind == Stmt::Kind::switch_) {
                for (const auto& c : s.cases) {
                    if (const Stmt* p = dottedProvides(c.body.stmts)) return p;
                }
            }
        }
        return nullptr;
    }

    // use preset.<name> (DSL-020): the values of the presets it uses, then
    // its own, each evaluated in the preset's file, added to into by
    // task-scope address; chain holds the presets being applied, for cycles.
    // The presets are found with lookup, those of the task's workspace if
    // it is null.
    //
    // With fin, the preset is applied as a final preset (DSL-020 rules 12
    // to 15): its += values go to appends, to be appended after everything
    // else, and its name to finals; a preset in finals was applied as final
    // already, and isn't applied again (rule 17). A use final preset line in
    // its body applies the preset it names as final.
    void applyPreset(const std::string& name, const std::string& file, Pos pos, std::vector<std::string>& chain,
                     std::map<std::string, std::vector<Piece>>& into, const PresetLookup* lookup = nullptr,
                     std::shared_ptr<const FinalUse> fin = nullptr, std::vector<std::pair<std::string, Piece>>* appends = nullptr,
                     std::set<std::string>* finals = nullptr) {
        if (finals && finals->contains(name)) return;
        if (!lookup) lookup = &presets_;
        if (std::find(chain.begin(), chain.end(), name) != chain.end()) {
            std::string cycle;
            for (const auto& n : chain) cycle += std::format("\"{}\" -> ", n);
            fail(file, pos, std::format("a cycle of presets using each other: {}\"{}\"", cycle, name));
        }
        std::optional<PresetDef> p = *lookup ? (*lookup)(name) : std::nullopt;
        if (!p) fail(file, pos, std::format("there is no preset named \"preset.{}\"", name));
        if (fin && finals) finals->insert(name);
        chain.push_back(name);
        EvalContext c = contextAt(p->file, ownDir(p->file));
        c.direct = nullptr;  // a preset reads no task by name
        // Its lets, visible in its body only (DSL-029).
        Scope locals;
        if (auto e = BlockLets(p->stmt->body->stmts, locals, p->file)) throw Fail{*e};
        for (const auto& s : p->stmt->body->stmts) {
            if (auto inner = UsedPreset(s)) {
                std::shared_ptr<const FinalUse> f = fin;
                if (!f && s.final_) f = std::make_shared<const FinalUse>(FinalUse{p->file, s.pos, applyingConfig_});
                applyPreset(*inner, p->file, s.pos, chain, into, lookup, f, appends, finals);
                continue;
            }
            if (s.kind == Stmt::Kind::let_) {
                if (auto e = DefineLocal(s, locals, c)) throw Fail{*e};
                continue;
            }
            if (s.target.size() == 1) {
                if (const LetSite* l = locals.Local(s.target[0])) {
                    fail(p->file, s.pos, std::format("\"{}\" is a local, defined by its let on {} line {}, and a local can't be changed", s.target[0], l->file, l->pos.line));
                }
            }
            // A preset's value is of the param the task gives it to: a
            // single name may be a name of its enum type (DSL-041 rule 2).
            EvalContext bare = c;
            bare.bare_names = true;
            auto r = Evaluate(*s.value, locals, bare);
            if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
            Piece piece{s.op, std::get<Value>(r), p->file, ownDir(p->file), s.value->pos, false, ValueOrigin{"preset", name, p->file, s.pos, false}};
            piece.fin = fin;
            piece.via = applyingUse_;
            if (fin && s.op == "+=" && appends) appends->emplace_back(joined(s.target), std::move(piece));
            else into[joined(s.target)].push_back(std::move(piece));
        }
        chain.pop_back();
    }

    // The values of the presets of the configuration's use preset lines, in
    // their order, by task-scope address (DSL-027). A preset that doesn't
    // exist, or a value at an address no rule declares and no use block
    // reads, is the error CheckConfigPresets gives, naming the
    // configuration.
    std::map<std::string, std::vector<Piece>> configPresetPieces() {
        std::map<std::string, std::vector<Piece>> out;
        if (auto e = CheckConfigPresets(config_->name, config_->presets, configPresets_)) throw Fail{*e};
        applyingConfig_ = config_->name;
        for (const auto& u : config_->presets) {
            std::vector<std::string> chain;
            auto use = std::make_shared<const FinalUse>(FinalUse{u.file, u.pos, config_->name});
            applyingUse_ = use;
            applyPreset(u.name, u.file, u.pos, chain, out, &configPresets_.lookup, u.final_ ? use : nullptr, &configFinalAppends_, &finalPresets_);
        }
        applyingUse_.reset();
        applyingConfig_.clear();
        return out;
    }

    // ---- rules

    // The short names of the params a rule declares (DSL-008).
    static std::set<std::string> paramNames(const RuleDef& def) {
        std::set<std::string> out;
        for (const auto& s : def.stmt->body->stmts) {
            if (s.kind == Stmt::Kind::param) out.insert(s.name);
        }
        return out;
    }

    // The param an assignment in a use rule.<name> block sets, by its short
    // name (DSL-008); one the rule doesn't declare is an error naming it.
    std::string useBlockName(const Stmt& s, const Use& u, const RuleDef& def, const std::set<std::string>& params) const {
        std::string name = joined(s.target);
        if (s.target.size() == 1 && params.contains(name)) return name;
        if (s.target.size() == 2 && s.target[0] == def.family && params.contains(s.target[1])) {
            fail(u.file, s.pos,
                 std::format("a use block names the params of rule.{} by their short names: {}, not {}", def.name, s.target[1], name));
        }
        fail(u.file, s.pos, std::format("the rule \"{}\" used by the task \"{}\" declares no param \"{}\"", def.name, t_.name, name));
    }

    // The task-scope values the right side of a use block's assignment reads
    // by their addresses, as cxx.defines (DSL-008): dotted names the task
    // assigns or earlier rules provided, and that the use line's scope
    // doesn't name.
    std::set<std::string> taskScopeReads(const Expr& e, const Scope& scope) const {
        std::set<std::string> names, out;
        dottedNames(e, names);
        for (const auto& n : names) {
            if (n.find('.') != std::string::npos && values_.contains(n) && !scope.Find(n)) out.insert(n);
        }
        return out;
    }

    // The address a right side reads when it is just a dotted name, as
    // cxx.defines, that the use line's scope, the configuration and the
    // task's direct dependencies don't name; "" otherwise (DSL-008).
    std::string addressRead(const Expr& rhs, const Scope& scope) const {
        std::string d = DottedName(rhs);
        return taskScopeName(d, scope) ? d : std::string();
    }

    // Whether a dotted name read on a right side names task scope: the use
    // line's scope, the configuration and the task's direct dependencies
    // don't name it (DSL-008).
    bool taskScopeName(const std::string& d, const Scope& scope) const {
        if (d.find('.') == std::string::npos || d.starts_with("config.") || scope.Find(d) || scope.Find(d.substr(0, d.find('.')))) return false;
        // host.<name>: a host program as a tool param's value (DSL-008).
        if (d.starts_with("host.") && d.find('.', 5) == std::string::npos) return false;
        // syslib.<name>: a system library in the requires of a check call
        // (CXX-019 rule 2).
        if (d.starts_with("syslib.") && d.find('.', 7) == std::string::npos) return false;
        if (resultUses_.contains(d.substr(0, d.find('.')))) return false;  // a result (DSL-008)
        if (const DirectDeps* dd = ctx_.direct) {
            for (const auto& [task, arts] : dd->artifacts) {
                if (d == task || d.starts_with(task + ".")) return false;
            }
        }
        return true;
    }

    // The whole dotted names an expression reads, as cxx.defines, with
    // where each is read; not their leading parts.
    static void wholeDottedNames(const Expr& e, std::vector<std::pair<std::string, Pos>>& out) {
        if (e.kind == Expr::Kind::task_ref) return;  // names a task (DSL-008)
        if (std::string d = DottedName(e); !d.empty()) {
            // Where the name starts: its first part.
            const Expr* first = &e;
            while (!first->args.empty() && first->args[0]) first = first->args[0].get();
            out.emplace_back(d, first->pos);
            return;
        }
        // The callee of a check call, cc.has_header, names a function (DSL-044).
        for (std::size_t k = IsCheckCall(e) ? 1 : 0; k < e.args.size(); ++k) {
            if (e.args[k]) wholeDottedNames(*e.args[k], out);
        }
        for (const auto& p : e.parts) {
            if (p.expr) wholeDottedNames(*p.expr, out);
        }
        for (const auto& en : e.entries) {
            if (en.value) wholeDottedNames(*en.value, out);
        }
    }

    // Reading a task-scope address that no rule the task uses declares, and
    // that the task, its file blocks and the rules before this one don't
    // set, is an error naming it and where it is read (DSL-008). A name
    // whose leading parts are such an address reads a field of its value.
    void undeclaredReads(const Expr& rhs, const Use& u) const {
        std::vector<std::pair<std::string, Pos>> names;
        wholeDottedNames(rhs, names);
        for (const auto& [d, pos] : names) {
            if (!taskScopeName(d, u.scope)) continue;
            bool known = false;
            for (std::size_t dot = d.find('.'); !known && dot != std::string::npos; dot = d.find('.', dot + 1)) {
                known = knownAddress(d.substr(0, d.find('.', dot + 1)));
            }
            // A dependency's session artifact is read only by the client
            // (ENGINE-016 rule 3).
            if (!known && d.starts_with("deps.") && ctx_.session_deps) {
                const std::string art = d.substr(5, d.find('.', 5) == std::string::npos ? std::string::npos : d.find('.', 5) - 5);
                if (auto it = ctx_.session_deps->find(art); it != ctx_.session_deps->end()) {
                    fail(u.file, pos, SessionReadError("deps", art, t_.name, it->second));
                }
            }
            if (!known) fail(u.file, pos, std::format("no rule used by the task \"{}\" declares \"{}\"", t_.name, d));
        }
    }

    // Whether a rule the task uses declares an address, or the task, a file
    // block of it or an earlier rule sets it.
    bool knownAddress(const std::string& address) const {
        if (declaredAddresses_.contains(address) || values_.contains(address)) return true;
        for (const auto& b : fileBlocks_) {
            for (const auto& [n, piece] : b.assignments) {
                if (n == address) return true;
            }
        }
        return false;
    }

    // The default of the param name of the rule running now, which an unset
    // address read inside an expression reads as: the value the param gets
    // without the block, so its default is evaluated with the params before
    // it in scope. Without a default, the rule needs a value, named where
    // the address is read (file, pos) (DSL-008).
    Value receivingDefault(const std::string& name, const std::string& file, Pos pos) {
        Scope none;
        none.Set("deps", deps_);
        for (const auto& s : def_->stmt->body->stmts) {
            if (s.kind != Stmt::Kind::param || s.name != name) continue;
            if (!s.value) break;
            auto ty = TypeFromAst(s.type, def_->file, s.name, true, true);
            if (auto* e = std::get_if<EvalError>(&ty)) throw Fail{*e};
            return eval(*s.value, earlier_ ? *earlier_ : none, def_->file, ownDir(def_->file), std::get<ValueType>(ty));
        }
        fail(file, pos,
             std::format("the rule \"{}\" needs a value for \"{}\", which the task \"{}\" doesn't set", def_->name, Address(*def_, name), t_.name));
    }

    // Whether the task never sets a task-scope value, and no rule provided it.
    bool unset(const std::string& address) const {
        auto it = values_.find(address);
        return it == values_.end() || it->second.pieces.empty();
    }

    // The final value of a task value of a type, or as written if its type
    // isn't known: then = replaces and += appends to a list.
    Value combineAs(const std::string& name, const TaskValue& tv, const std::optional<ValueType>& t) {
        if (t) return combine(name, tv, *t);
        std::optional<Value> v;
        for (const auto& p : tv.pieces) {
            if (p.op == "=" || !v) {
                v = p.value;
            } else {
                if (v->kind != Value::Kind::list || p.value.kind != Value::Kind::list) {
                    fail(p.file, p.pos, std::format("\"+=\" adds to a list, and \"{}\" isn't one", name));
                }
                for (const auto& item : p.value.items) v->items.push_back(item);
            }
        }
        return *v;
    }

    // The scope of the right side of a use block's assignment: the use
    // line's, with the task-scope values it reads by their addresses
    // (DSL-008), and with src, those values for that source (DSL-012). A
    // value is of the type of the params at its address, or, if no rule the
    // task uses declares it and the right side is just its address, of the
    // param it is assigned to. Inside an expression, an address a rule the
    // task uses declares and nothing sets reads as the default of the param
    // receiving it (DSL-008).
    Scope readScope(const Expr& rhs, const Use& u, const std::string& receiver, const std::optional<ValueType>& receiving,
                    const Value* src = nullptr) {
        Scope out(&u.scope);
        addResults(rhs, u.scope, out);
        const std::string whole = DottedName(rhs);
        std::set<std::string> names = taskScopeReads(rhs, u.scope);
        if (std::string a = addressRead(rhs, u.scope); !a.empty()) names.insert(a);
        std::vector<std::pair<std::string, Pos>> reads;
        wholeDottedNames(rhs, reads);
        for (const auto& [d, pos] : reads) {
            if (declaredAddresses_.contains(d) && taskScopeName(d, u.scope)) names.insert(d);
        }
        for (const auto& name : names) {
            TaskValue tv;
            if (auto it = values_.find(name); it != values_.end()) tv = it->second;
            if (src) {
                // Inside an expression, a file block's value for an address
                // the task never sets builds on the value the task-wide read
                // gives: the receiving param's default (DSL-008).
                const bool unsetInExpr = tv.pieces.empty() && name != whole && declaredAddresses_.contains(name);
                for (std::size_t k : matchingBlocks(*src)) {
                    for (const auto& [n, piece] : fileBlocks_[k].assignments) {
                        if (n != name) continue;
                        if (unsetInExpr && tv.pieces.empty()) {
                            Pos at = use_->stmt->pos;
                            for (const auto& [d, pos] : reads) {
                                if (d == name) {
                                    at = pos;
                                    break;
                                }
                            }
                            // Of the receiving param's type, as the task-wide
                            // read gives it, not converted to the address's.
                            tv.pieces.push_back(Piece{"=", receivingDefault(receiver, u.file, at), def_->file, ownDir(def_->file), {}, true,
                                                      ValueOrigin{"default", {}, def_->file, {}, false}});
                        }
                        tv.pieces.push_back(read(piece));
                    }
                }
            }
            if (tv.pieces.empty()) {
                // A bare read gives no value, which its callers handle.
                if (name != whole && declaredAddresses_.contains(name)) {
                    Pos at = use_->stmt->pos;
                    for (const auto& [d, pos] : reads) {
                        if (d == name) {
                            at = pos;
                            break;
                        }
                    }
                    out.Set(name, receivingDefault(receiver, u.file, at));
                }
                continue;
            }
            std::optional<ValueType> type;
            if (auto it = addressTypes_.find(name); it != addressTypes_.end()) type = it->second;
            else if (name == whole) type = receiving;
            out.Set(name, combineAs(name, tv, type));
        }
        return out;
    }

    // A name the task assigns in task scope that isn't the address
    // <family>.<name> of a param of a rule it uses, or a name a use block
    // sets that its rule doesn't declare, is an error naming it and its
    // location (DSL-008). It is reported before any rule runs, so that a
    // rule missing a value doesn't hide it, as when a short name is set
    // outside a use block.
    void undeclaredNames() {
        std::set<std::string> declared;
        std::vector<std::pair<const Use*, std::optional<RuleDef>>> defs;
        for (const auto& u : uses_) {
            auto def = rules_(u.rule);
            // Reported here, so that the addresses of the rules after it
            // are all known before any read is checked (DSL-008).
            if (!def) fail(u.file, u.stmt->pos, std::format("there is no rule named \"rule.{}\"", u.rule));
            for (const auto& s : def->stmt->body->stmts) {
                if (s.kind != Stmt::Kind::param || unaddressed(*def)) continue;  // CXX-020 rule 2
                declared.insert(Address(*def, s.name));
                declaredAddresses_.insert(Address(*def, s.name));
                auto ty = TypeFromAst(s.type, def->file, s.name, true, true);  // an error is reported when the rule runs
                if (auto* t = std::get_if<ValueType>(&ty)) addressTypes_.try_emplace(Address(*def, s.name), *t);
            }
            defs.emplace_back(&u, std::move(def));
        }
        // A task-scope name a use block's right side reads counts as declared.
        for (const auto& use : uses_) {
            for (const Use* u : blocksOf(use)) {
                for (const auto& s : u->stmt->body->stmts) {
                    if (s.kind != Stmt::Kind::assign) continue;
                    for (const auto& n : taskScopeReads(*s.value, u->scope)) readNames_.insert(n);
                }
            }
        }
        // So does one an export block of the task reads (DSL-009).
        for (const auto& e : exports_) exportBlockReads(e.stmt->body->stmts, e.scope);
        for (const auto& [name, v] : values_) {
            if (v.from_task && !declared.contains(name) && !readNames_.contains(name)) {
                fail(v.first_file, v.first, std::format("no rule used by the task \"{}\" declares \"{}\"", t_.name, name));
            }
        }
        for (const auto& [use, def] : defs) {
            const auto params = paramNames(*def);
            for (const Use* u : blocksOf(*use)) {
                for (const auto& s : u->stmt->body->stmts) {
                    if (s.kind == Stmt::Kind::assign) useBlockName(s, *u, *def, params);  // others are reported when the rule runs
                }
            }
        }
    }

    // The task-scope names the right sides of an export block's
    // assignments read, in every case of its switches (DSL-009, DSL-013).
    void exportBlockReads(const std::vector<Stmt>& stmts, const Scope& scope) {
        for (const auto& st : stmts) {
            if (st.kind == Stmt::Kind::assign && st.value) {
                for (const auto& n : taskScopeReads(*st.value, scope)) readNames_.insert(n);
            }
            for (const auto& c : st.cases) exportBlockReads(c.body.stmts, scope);
        }
    }

    // Where a value set in a use block came from, for jolt inspect: the use
    // block, or the override whose use block it is (ENGINE-009, DSL-028).
    ValueOrigin blockOrigin(const Use& b, Pos pos) const {
        if (b.override_) return ValueOrigin{"override", t_.name, b.file, pos, false};
        return ValueOrigin{"use_block", {}, b.file, pos, false};
    }

    // A use line's block, if it has one, then the use blocks of the task's
    // overrides for it (DSL-028), which apply as if written at its end.
    static std::vector<const Use*> blocksOf(const Use& u) {
        std::vector<const Use*> out;
        if (u.stmt->body) out.push_back(&u);
        for (const auto& a : u.amends) out.push_back(&a);
        return out;
    }

    // The final presets' values of a rule's params (DSL-020 rules 13, 14
    // and 16): a param whose address a final preset applied to the task
    // sets can't be set with = in the use block, or kept out by its inherit;
    // after a final preset of the block has set a param with =, the block
    // can't set it with =; and the block's final presets' += values are
    // appended after its own statements.
    void finalParams(const RuleDef& def, const std::set<std::string>& params, std::map<std::string, TaskValue>& local,
                     const std::vector<std::pair<std::string, Piece>>& appends, const std::string& inheritFile, Pos inheritPos) {
        for (const auto& p : params) {
            const std::string address = Address(def, p);
            if (auto f = finalSets_.find(address); f != finalSets_.end() && !ownBlockOnly(def, p)) {
                const Piece& fin = f->second;
                auto where = [&](const std::string& what, const std::string& file, Pos pos) {
                    fail(file, pos,
                         std::format("the param {} of rule.{} gets the values of a final preset, set on {} line {} and applied by the use final preset "
                                     "line on {} line {}{}; the use block can't {} on {} line {}",
                                     p, def.name, fin.file, fin.pos.line, fin.fin->file, fin.fin->pos.line,
                                     fin.fin->config.empty() ? std::string() : std::format(" of the configuration \"{}\"", fin.fin->config), what, file,
                                     pos.line));
                };
                auto ps = sources_.find(p);
                if (ps != sources_.end() && !ps->second.inherits) where("keep them out with inherit", inheritFile, inheritPos);
                if (ps != sources_.end()) {
                    for (const auto& entry : ps->second.block) {
                        if (!entry.stmt || entry.stmt->op != "=") continue;
                        const Use& b = entry.block ? *entry.block : *use_;
                        where("set it with =", b.file, entry.stmt->pos);
                    }
                }
            }
            auto it = local.find(p);
            if (it == local.end()) continue;
            const Piece* fin = nullptr;
            for (const auto& piece : it->second.pieces) {
                if (fin && piece.op == "=") replacesFinal(address, *fin, piece);
                if (piece.fin && piece.op == "=" && !fin) fin = &piece;
            }
        }
        for (const auto& [address, piece] : appends) {
            for (const auto& p : params) {
                if (Address(def, p) == address) local[p].pieces.push_back(piece);
            }
        }
    }

    void runRule(const Use& u, std::map<std::string, std::pair<ValueType, std::string>>& declared) {
        auto def = rules_(u.rule);
        if (!def) fail(u.file, u.stmt->pos, std::format("there is no rule named \"rule.{}\"", u.rule));
        out_.rules.push_back(def->name);
        // A rule provides into its own family only, by short names (DSL-008).
        if (const Stmt* p = dottedProvides(def->stmt->body->stmts)) {
            const std::string family = p->name.substr(0, p->name.find('.'));
            if (family == def->family) {
                fail(def->file, p->pos,
                     std::format("the rule \"{}\" provides \"{}\": a rule provides by short names, as provide {}", def->name, p->name,
                                 p->name.substr(p->name.find('.') + 1)));
            }
            fail(def->file, p->pos,
                 std::format("the rule \"{}\" provides \"{}\", a value of another family: a rule provides into its own family, by short names, "
                             "and a rule of another family receives what it provides through a result, as pb = use rule.{} and sources = pb.sources "
                             "in its use block",
                             def->name, p->name, def->name));
        }
        provided_.clear();

        paramTypes_.clear();
        perFileHere_.clear();
        blockPos_.clear();
        use_ = &u;
        def_ = &*def;
        sources_.clear();
        paramOrigins_.clear();
        earlierCache_.clear();
        const std::set<std::string> params = paramNames(*def);
        std::map<std::string, ValueType> types;  // of its params, by short name
        RuleRun run{*def, {}, {}, {}, {}};
        RuleParams inspected{def->name, {}};  // for jolt inspect (ENGINE-009)
        // Block pieces read when filled: the piece, its statement and its block.
        struct Pending {
            std::size_t piece;
            const Stmt* stmt;
            const Use* block;
        };
        std::map<std::string, std::vector<Pending>> pending;
        earlier_ = nullptr;
        for (const auto& s : def->stmt->body->stmts) {
            if (s.kind != Stmt::Kind::param) continue;
            if (ReservedNamePart(s.name)) throw Fail{EvalError{def->file, s.pos, ReservedNameMessage("a param", s.name)}};  // DSL-033
            auto ty = TypeFromAst(s.type, def->file, s.name, true, true);  // T? too (DSL-033)
            if (auto* e = std::get_if<EvalError>(&ty)) throw Fail{*e};
            types.emplace(s.name, std::get<ValueType>(ty));
        }
        // inherit none, or inherit [names]: the params whose task-scope
        // values the use block inherits; every one without it (DSL-008).
        std::optional<std::set<std::string>> inherits;
        Pos inheritPos;
        std::string inheritFile;
        const std::vector<const Use*> blocks = blocksOf(u);
        for (const Use* b : blocks) {
            for (const auto& s : b->stmt->body->stmts) {
                if (s.kind != Stmt::Kind::inherit) continue;
                if (inherits) {
                    fail(b->file, s.pos,
                         std::format("a use block has one inherit statement, and this one follows the one at {}:{}", inheritFile, inheritPos.line));
                }
                inheritPos = s.pos;
                inheritFile = b->file;
                inherits.emplace();
                for (const auto& n : s.names.value_or(std::vector<std::string>{})) {
                    if (!params.contains(n)) {
                        fail(b->file, s.pos, std::format("inherit names \"{}\", which the rule \"rule.{}\" doesn't declare", n, def->name));
                    }
                    inherits->insert(n);
                }
            }
        }
        // The values for this rule only, by short name: the task-scope
        // values at its params' addresses that it inherits, which include
        // what earlier rules provided, plus its use block (DSL-008).
        std::map<std::string, TaskValue> local;
        for (const auto& p : params) {
            // Also its file blocks' values, which are task-scope values for
            // the files they match (DSL-012).
            sources_[p].inherits = (!inherits || inherits->contains(p)) && !ownBlockOnly(*def, p);
            if (!sources_[p].inherits) continue;
            if (auto it = values_.find(Address(*def, p)); it != values_.end()) {
                local[p] = it->second;
                // rule.oci.push's archive never receives the oci.archive an
                // earlier rule.oci.pull or rule.oci.build provided: it
                // defaults to the task's own image instead (DOCKER-003).
                if (ownImageDefault(*def, p)) std::erase_if(local[p].pieces, [](const Piece& piece) { return piece.from.kind == "provided"; });
                sources_[p].inherited = local[p].pieces;
                if (local[p].pieces.empty()) local.erase(p);
            }
        }
        // use preset.<name> in the block: the preset's values at the
        // task-scope addresses of this rule's params, as if written
        // first in the block, in the order of its use preset lines; values of
        // other addresses are ignored, and task scope is unchanged (DSL-020).
        // A final preset's += values come after the block's own statements
        // and those of the blocks that amend it (DSL-020 rule 14).
        std::vector<std::pair<std::string, Piece>> blockAppends;
        if (!blocks.empty()) {
            std::map<std::string, std::vector<Piece>> presets;
            // A preset applied to the task as final isn't applied again (DSL-020 rule 17).
            std::set<std::string> finals = finalPresets_;
            for (const Use* b : blocks) {
                // An override's use block names its own workspace's presets (DSL-028).
                const PresetLookup* lookup = b->presets ? &b->presets : nullptr;
                for (const auto& s : b->stmt->body->stmts) {
                    if (auto preset = UsedPreset(s)) {
                        std::vector<std::string> chain;
                        applyPreset(*preset, b->file, s.pos, chain, presets, lookup, finalAt(s, b->file), &blockAppends, &finals);
                    }
                }
            }
            for (const auto& p : params) {
                if (unaddressed(*def)) break;  // CXX-020 rule 2: a preset sets task-scope addresses
                auto it = presets.find(Address(*def, p));
                if (it == presets.end()) continue;
                for (const auto& piece : it->second) local[p].pieces.push_back(piece);
                sources_[p].preset = it->second;
            }
        }
        // The lets of each block (DSL-029): the statements after a let read
        // the block's scope with its local, evaluated where the let stands.
        std::map<const Stmt*, const Use*> withLocals;
        for (const Use* in : blocks) {
            const auto& stmts = in->stmt->body->stmts;
            if (std::none_of(stmts.begin(), stmts.end(), [](const Stmt& s) { return s.kind == Stmt::Kind::let_; })) continue;
            Use cur = *in;
            cur.amends.clear();
            if (auto e = BlockLets(stmts, cur.scope, in->file)) throw Fail{*e};
            for (const auto& s : stmts) {
                if (s.kind == Stmt::Kind::let_) {
                    Scope rs = readScope(*s.value, cur, std::string(), std::nullopt);
                    defineLocal(s, cur.scope, in->file, in->dir, &rs);
                    continue;
                }
                blockUses_.push_back(cur);
                withLocals[&s] = &blockUses_.back();
            }
        }
        // The use line's block, then the overrides' use blocks for it
        // (DSL-028), each statement read in the block it is written in.
        for (const Use* block : blocks) {
            for (const auto& s : block->stmt->body->stmts) {
                if (s.kind == Stmt::Kind::let_) continue;
                const Use* in = withLocals.contains(&s) ? withLocals.at(&s) : block;
                const Use& b = *in;
                if (s.kind == Stmt::Kind::inherit || UsedPreset(s)) continue;
                // use caps.<name>: the capability for this rule's jobs only (SANDBOX-004).
                if (UsesCapability(s)) {
                    capability(s, b.file, run);
                    continue;
                }
                // use host.<name>: the host program for this rule's jobs only (DSL-015).
                if (UsesHost(s)) {
                    grant(s, b.file, run);
                    continue;
                }
                // use <result>: its fields that are params of the rule (DSL-008).
                if (s.kind == Stmt::Kind::use) {
                    useResult(s, b, *def, params, local);
                    continue;
                }
                if (s.kind != Stmt::Kind::assign) {
                    fail(b.file, s.pos, "a use block holds only assignments and use preset, use caps, use host and use <result> lines, as defines += [\"X\"]");
                }
                std::string name = useBlockName(s, b, *def, params);
                // Its right side reads the task body: results, and
                // task-scope values of any family (DSL-008).
                resultReads(*s.value, b.scope, b.file);
                undeclaredReads(*s.value, b);
                auto& src = sources_[name];
                src.block.push_back({&s, {}, in == &u ? nullptr : in});
                for (const auto& n : taskScopeReads(*s.value, b.scope)) src.reads.insert(n);
                // Also an address a rule declares and the task doesn't set,
                // read inside an expression, which a file block may set for
                // some sources, as readScope reads it (DSL-012, DSL-008).
                {
                    std::vector<std::pair<std::string, Pos>> reads;
                    wholeDottedNames(*s.value, reads);
                    for (const auto& [d, pos] : reads) {
                        if (declaredAddresses_.contains(d) && taskScopeName(d, b.scope)) src.reads.insert(d);
                    }
                }
                // An address the task never sets gives no value, so the
                // param keeps what it inherited, or its default; a file
                // block may still set it for some sources (DSL-008, DSL-012).
                if (std::string address = addressRead(*s.value, b.scope); !address.empty()) {
                    src.reads.insert(address);
                    if (unset(address)) continue;
                }
                // Its value is read when the param is filled, with the
                // params before it in scope for a default it reads (DSL-008).
                pending[name].push_back(Pending{local[name].pieces.size(), &s, in});
                local[name].pieces.push_back(Piece{s.op, Value(), b.file, b.dir, s.value->pos, false, blockOrigin(b, s.pos)});
                blockPos_.try_emplace(name, b.file, s.pos);
            }
        }
        // A param only a preset of the block sets is found where the preset sets it.
        for (const auto& [p, ps] : sources_) {
            if (!ps.preset.empty()) blockPos_.try_emplace(p, ps.preset.front().file, ps.preset.front().pos);
        }
        finalParams(*def, params, local, blockAppends, inheritFile, inheritPos);

        // The rule's params, filled by short name; their task-scope address
        // is <family>.<name> (DSL-008). A default may read deps, the
        // artifacts of the task's dependencies, as googletest.run's program
        // does (CXX-007).
        Scope scope;
        scope.Set("deps", deps_);
        std::vector<Value> receivedHere;  // its param sources
        for (const auto& s : def->stmt->body->stmts) {
            if (s.kind != Stmt::Kind::param) continue;
            const ValueType& type = types.at(s.name);
            const std::string address = Address(*def, s.name);
            if (auto it = declared.find(address); !unaddressed(*def) && it != declared.end() && it->second.first.Key() != type.Key()) {
                fail(def->file, s.pos,
                     std::format("the rules \"{}\" and \"{}\" both declare \"{}\", as {} and {}", it->second.second, def->name, address,
                                 it->second.first.String(), type.String()));
            }
            if (!unaddressed(*def)) declared.emplace(address, std::pair{type, def->name});  // CXX-020 rule 2
            if (isBuiltin(*def, "tree") && s.name == "files") builtinTreeFiles_.insert(address);
            paramTypes_[s.name] = type;
            if (auto pd = pending.find(s.name); pd != pending.end()) {
                earlier_ = &scope;
                for (const auto& [k, st, b] : pd->second) {
                    local[s.name].pieces[k].value = evalPiece(*st->value, readScope(*st->value, *b, s.name, type), b->file, b->dir);
                    if (isBuiltin(*def, "tree") && s.name == "files") treeSourcesInWorkspace(local[s.name].pieces[k].value, *st->value, b->file, b->dir);  // FILES-001
                }
                earlier_ = nullptr;
            }
            Value v;
            ValueOrigin origin{"default", {}, def->file, s.pos, false};
            // Where the value is written, for a tool param's errors (DSL-008).
            std::pair<std::string, Pos> written{def->file, s.value ? s.value->pos : s.pos};
            auto it = local.find(s.name);
            if (it != local.end() && !it->second.pieces.empty()) {
                // += in the use block with nothing inherited appends to the
                // param's default (DSL-008).
                TaskValue tv = it->second;
                auto& ps = sources_[s.name];
                if (ps.inherited.empty() && tv.pieces.front().op == "+=" && s.value) {
                    ps.fallback = ownImageDefault(*def, s.name) ? ownImageArchive(type, def->file, s.value->pos) : eval(*s.value, scope, def->file, ownDir(def->file), type);
                    tv.pieces.insert(tv.pieces.begin(), Piece{"=", *ps.fallback, def->file, ownDir(def->file), s.value->pos, /*typed=*/true, ValueOrigin{"default", {}, def->file, s.pos, false}});
                }
                providedTypes(tv, type, address, s.name, *def, u);
                v = combine(address, tv, type, isBuiltin(*def, "tree") && s.name == "files");
                origin = originOf(tv);
                for (const auto& p : tv.pieces) {
                    if (p.op == "=") written = {p.file, p.pos};
                }
                workspaceOnly(tv, v, s.name, address, *def, u);
            } else if (s.value) {
                v = ownImageDefault(*def, s.name) ? ownImageArchive(type, def->file, s.value->pos) : eval(*s.value, scope, def->file, ownDir(def->file), type);
                sources_[s.name].defaulted = true;
            } else if (ownBlockOnly(*def, s.name)) {
                fail(u.file, u.stmt->pos,
                     std::format("the rule \"{}\" needs a value for \"{}\" in its use block: rule.oci.pull takes name, digest and platform only "
                                 "from its own use block, never from task scope ({}), as use rule.oci.pull {{ {} = ... }}",
                                 def->name, s.name, address, s.name));
            } else {
                fail(u.file, u.stmt->pos, std::format("the rule \"{}\" needs a value for \"{}\", which the task \"{}\" doesn't set", def->name, address, t_.name));
            }
            // A value outside the param's allowed values is an error where
            // it is assigned, for every rule, and a default outside them is
            // the error at the default (DSL-008 rule 39).
            std::optional<std::vector<Value>> allowed;
            if (s.allowed) {
                if (type.kind == ValueType::Kind::enum_) throw Fail{EnumWithAllowed(def->file, s.allowed->pos)};  // DSL-041 rule 6
                const Value list = eval(*s.allowed, Scope(), def->file, ownDir(def->file), ValueType::ListOf(type));
                allowed = static_cast<const std::vector<Value>&>(list.items);
                checkAllowed(s.name, address, v, *allowed, written.first, written.second);
            }
            // An enum type's names are what its param can be: the possible
            // values of a switch on it (DSL-041 rule 7).
            if (type.kind == ValueType::Kind::enum_) allowed = static_cast<const std::vector<Value>&>(EnumValues(type).items);
            // The same for its range (DSL-043 rule 6); a range that can't be
            // one is an error of the declaration, whatever the value (rule 3).
            auto ranged = RangeOf(s, type, def->file);
            if (auto* e = std::get_if<EvalError>(&ranged)) fail(e->path, e->pos, e->message);
            const std::optional<IntRange> range = std::get<std::optional<IntRange>>(ranged);
            if (range) checkRange(s.name, address, v, *range, written.first, written.second);
            if (s.name == "sources" && v.kind == Value::Kind::list) {
                received_.insert(received_.end(), v.items.begin(), v.items.end());
                receivedHere = v.items;
            }
            // By its task-scope address (ENGINE-009, DSL-008).
            paramOrigins_[s.name] = origin;
            inspected.params.push_back(RuleParamValue{address, v, std::move(origin)});
            // A tool param: its program, ${<name>}, for the rule's jobs
            // (DSL-008).
            if (type.kind == ValueType::Kind::tool) v = toolParam(s.name, v, written.first, written.second, run);
            scope.Set(s.name, std::move(v));
            if (allowed) scope.SetAllowed(s.name, *allowed);
            if (range) scope.SetRange(s.name, *range);
            if (s.per_file) {
                perFile_.insert(address);
                perFileHere_.emplace(s.name, address);
                // The values its use block reads vary per file into it (DSL-012).
                for (const auto& n : sources_[s.name].reads) perFile_.insert(n);
            }
        }
        out_.rule_params.push_back(std::move(inspected));
        if (!fileBlocks_.empty() && !perFileHere_.empty()) {
            if (inspect_) ranRules_.push_back(RanRule{use_, *def_, sources_, paramTypes_, paramOrigins_, values_, perFileHere_, scope, std::move(receivedHere)});
        }
        scope.Set("out", Value::Placeholder("out"));
        scope.Set("cpus", Value::Placeholder("cpus"));
        // ${toolchain.perl}: the interpreter of the configuration's perl
        // toolchain, as the job sees it (PERL-001 rule 10), unless a param
        // of the rule has the name.
        if (!scope.Find("toolchain")) scope.Set("toolchain", Value::Map({{"perl", Value::Placeholder("toolchain.perl")}}));
        scope.Set("deps", deps_);
        scope.Set("exports", exportsValue());
        {
            // Reset also when the rule's body fails: scope ends here.
            struct Reset {
                const Scope*& p;
                ~Reset() { p = nullptr; }
            } reset{ruleScope_};
            ruleScope_ = &scope;
            // A task that builds an image and pulls one publishes the built
            // image, whichever use line comes first (DOCKER-001 rule 6,
            // DOCKER-002 rule 3): a pull after the build leaves its image
            // artifact as the build made it.
            std::optional<ArtifactFields> builtImage;
            if (def->name == "oci.pull" && def->file.starts_with("<builtin>/") && built_) {
                if (auto img = out_.exports.find("image"); img != out_.exports.end()) builtImage = img->second;
            }
            // An assigned rule.tree publishes no tree artifact: it only
            // provides dir (FILES-001 rule 7).
            const bool assignedTree = isBuiltin(*def, "tree") && !u.stmt->result.empty();
            std::optional<ArtifactFields> tree;
            if (auto t = out_.exports.find("tree"); assignedTree && t != out_.exports.end()) tree = t->second;
            if (isBuiltin(*def, "cxx.tidy")) tidyChecks(u);  // CXX-010
            templateOutputs_.clear();  // CMAKE-004: per use of rule.cmake.template
            if (isBuiltin(*def, "cmake.test") || isBuiltin(*def, "meson.test")) nativeTestChecks(u, *def);  // CMAKE-003, MESON-003
            if (isBuiltin(*def, "sbom") || isBuiltin(*def, "sbom.license")) {  // SBOM-001 rule 12
                auto [first, added] = sbomUses_.emplace(def->name, std::pair(u.file, u.stmt->pos));
                if (!added) {
                    fail(u.file, u.stmt->pos, std::format("the task \"{}\" uses rule.{} twice: at {} line {} and {} line {}; a task uses it once", t_.name,
                                                          def->name, first->second.first, first->second.second.line, u.file, u.stmt->pos.line));
                }
            }
            struct ClearHeaders {
                std::vector<Value>& v;
                std::vector<Value>& c;
                ~ClearHeaders() {
                    v.clear();
                    c.clear();
                }
            } clearHeaders{headerSources_, headerCandidates_};
            struct ClearPch {
                std::map<std::string, PendingPch>& p;
                ~ClearPch() { p.clear(); }
            } clearPch{pendingPch_};
            pendingPch_.clear();
            if (cxxSourcesRule(*def) && !isBuiltin(*def, "cxx.tidy")) pchWithModules(u, *def, scope);  // CXX-016 rule 2
            if (cxxSourcesRule(*def)) {
                headerSources_ = headerSourcesOf(scope, headerCandidates_);  // CXX-012
                // Those of the rules that compile, for jolt compdb (rule 4).
                if (!isBuiltin(*def, "cxx.tidy")) {
                    for (const auto& h : headerSources_) {
                        auto& all = out_.header_sources;
                        if (std::find(all.begin(), all.end(), h) == all.end()) all.push_back(h);
                    }
                }
            }
            ruleBody(def->stmt->body->stmts, scope, run);
            if (isBuiltin(*def, "cmake") || isBuiltin(*def, "meson")) {
                NativeUse n{run.jobs, false, u.file, u.stmt->pos};
                n.opaque = std::any_of(run.jobs.begin(), run.jobs.end(), [&](std::size_t k) { return out_.jobs[k].kind == def->name; });
                nativeUses_[def->name] = std::move(n);
            }
            if (builtImage) out_.exports["image"] = std::move(*builtImage);
            if (assignedTree) {
                if (tree) out_.exports["tree"] = std::move(*tree);
                else out_.exports.erase("tree");
            }
        }
        // An assigned use's provides are the fields of its result (DSL-008).
        if (!u.stmt->result.empty()) {
            std::vector<std::pair<std::string, Value>> fields;
            for (const auto& [n, tv] : provided_) fields.emplace_back(n, combineAs(n, tv, std::nullopt));
            results_[u.stmt->result] = Value::Map(std::move(fields));
            provided_.clear();
        }
        // Every job the rule declares gets its capabilities, sorted, also
        // those declared before its use caps line (SANDBOX-004).
        std::sort(run.caps.begin(), run.caps.end());
        if (!run.jobs.empty()) {
            auto& jobs = out_.jobs.Mut();
            for (std::size_t k : run.jobs) jobs[k].caps = run.caps;
        }
        // A RUN step's secret mount needs the secret granted to
        // rule.oci.build (DOCKER-004 rule 7).
        for (const auto& use : std::exchange(secretUses_, {})) {
            if (std::find(run.caps.begin(), run.caps.end(), "secret." + use.id) != run.caps.end()) continue;
            std::string msg = std::format("RUN --mount=type=secret,id={0} mounts the secret \"{0}\", which the task \"{1}\" doesn't grant to "
                                          "rule.oci.build; grant it with use rule.oci.build {{ use caps.secret.{0} }}",
                                          use.id, t_.name);
            if (use.text) fail(use.file, u.stmt->pos, std::format("the Dockerfile of the task \"{}\", line {}: {}", t_.name, use.line, msg));
            fail(use.file, Pos{use.line, 1}, msg);
        }
        // rule.googletest.run runs the programs of the tasks the task
        // requires, and needs one (CXX-007).
        if (def->name == "googletest.run" && def->file.starts_with("<builtin>/") && run.jobs.empty()) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.googletest.run but requires no task with a program to run: none of its requires has a "
                             "bin artifact with a program, and it doesn't set program to a program it builds itself (program = [exe.program])",
                             t_.name));
        }
        // rule.cxx.tidy checks the task's C and C++ sources of the
        // workspace, and needs one (CXX-010 rule 1).
        if (isBuiltin(*def, "cxx.tidy") &&
            std::none_of(run.jobs.begin(), run.jobs.end(), [&](std::size_t k) { return out_.jobs[k].kind == "cxx.tidy"; })) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.cxx.tidy, but none of its cxx.sources is a C or C++ source of the workspace to check: "
                             "assembly sources, header sources and sources that another job generates aren't checked",
                             t_.name));
        }
        // rule.coverage.report merges the coverage artifacts of the tasks
        // the task requires, and needs one (COVERAGE-001 rule 10).
        if (def->name == "coverage.report" && def->file.starts_with("<builtin>/") &&
            std::none_of(deps_.entries.begin(), deps_.entries.end(), [](const auto& e) { return e.first == "coverage"; })) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.coverage.report, but none of the tasks it requires has a coverage artifact in the configuration "
                             "\"{}\": coverage is collected where a preset of the configuration sets cxx.coverage, go.coverage or rust.coverage to true",
                             t_.name, config_->name));
        }
        // rule.oci.pull: a rule.oci.build of a later use line of the task
        // finds the image it pulls under its name (DOCKER-001, DOCKER-002).
        // Two images of the task under one name would leave a FROM naming
        // it ambiguous, as when a second unassigned rule.oci.pull inherits
        // the first's oci.name (DSL-008): an error naming both use lines.
        if (def->name == "oci.pull" && def->file.starts_with("<builtin>/")) {
            for (std::size_t k : run.jobs) {
                const DeclaredJob& j = out_.jobs[k];
                if (j.kind != "oci.pull") continue;
                auto field = [&](const char* n) {
                    auto it = j.fields.find(n);
                    return it == j.fields.end() ? std::string() : it->second.Plain();
                };
                std::string name = field("name");
                if (name.empty()) name = field("image");
                auto archive = std::find_if(j.outputs.begin(), j.outputs.end(), [](const std::string& o) { return o.ends_with(".oci.tar"); });
                if (archive == j.outputs.end()) continue;
                for (const auto& p : pulled_) {
                    if (p.name != name) continue;
                    fail(u.file, u.stmt->pos,
                         std::format("the task \"{}\" pulls a second image named \"{}\", as rule.oci.pull on {}:{} does, so a FROM naming it "
                                     "would be ambiguous; give this use another name (name = \"...\"), or assign the earlier use to a result so "
                                     "that its name stays out of oci.name",
                                     t_.name, name, p.file, p.pos.line));
                }
                pulled_.push_back(PulledImage{name, Value::Generated(j.id, *archive), u.file, u.stmt->pos});
            }
        }
        // A task that pulls an image and builds one publishes one image
        // artifact, the built image's (DOCKER-001 rule 6, DOCKER-002 rule
        // 3): without the fields only the pull publishes, so that the built
        // image isn't found under the pulled image's name.
        if (def->name == "oci.build" && def->file.starts_with("<builtin>/")) {
            if (auto img = out_.exports.find("image"); img != out_.exports.end() && !pulled_.empty()) {
                img->second.erase("name");
                if (img->second.contains("rootfs")) img->second.erase("archive");
            }
            built_ = true;
        }
        // rule.http.put uploads at least one file, each under its own file
        // name, and a url that doesn't end with / is the target of one
        // file only (PUBLISH-001 rule 9).
        if (isBuiltin(*def, "http.put")) putChecks(u, *def, run);
        if (isBuiltin(*def, "cmake.template")) templateUseChecks(*def, run);  // CMAKE-004
        // rule.oci.push pushes the images of the tasks the task requires,
        // and needs one (DOCKER-003).
        if (def->name == "oci.push" && def->file.starts_with("<builtin>/") && run.jobs.empty()) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.oci.push but requires no task with an image to push: none of its requires has an "
                             "image artifact, and it doesn't set archive to an image it builds itself (archive = [img.archive])",
                             t_.name));
        }
    }

    // rule.cmake.test and rule.meson.test run the tests of the build of the
    // task's last earlier use rule.cmake or use rule.meson line, in its
    // default mode (CMAKE-003 rule 1, MESON-003 rule 1).
    void nativeTestChecks(const Use& u, const RuleDef& def) {
        const std::string tool = def.name.substr(0, def.name.find('.'));
        auto it = nativeUses_.find(tool);
        if (it == nativeUses_.end()) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.{}, which runs the tests of the build of an earlier use rule.{} line of the task, but no use "
                             "rule.{} line comes before it",
                             t_.name, def.name, tool, tool));
        }
        if (it->second.opaque) {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.{} after rule.{} on {}:{}, which sets {}.opaque = true: rule.{} needs {}.opaque = false, "
                             "as it runs the tests against the jobs of rule.{}'s default mode",
                             t_.name, def.name, tool, it->second.file, it->second.pos.line, tool, def.name, tool, tool));
        }
    }

    // native_build(<what>) in rule.cmake.test and rule.meson.test: of the
    // task's last earlier use rule.cmake or use rule.meson line, the
    // configure job's build directory (configured), the import job's result
    // (imported), and the configure job's srcdir and prefix_path.
    Value nativeBuild(const RuleDef& def, const std::string& what, Pos pos) const {
        const std::string tool = def.name.substr(0, def.name.find('.'));
        auto it = nativeUses_.find(tool);
        if (it == nativeUses_.end()) throw EvalError{def.file, pos, std::format("native_build: no use rule.{} line comes before", tool)};
        for (std::size_t k : it->second.jobs) {
            const DeclaredJob& j = out_.jobs[k];
            if (what == "configured" && j.kind == tool + ".configure") return Value::List({Value::Generated(j.id, "build/")});
            if (what == "imported" && j.kind == tool + ".import" && !j.outputs.empty()) return Value::List({Value::Generated(j.id, j.outputs.front())});
            if ((what == "srcdir" || what == "prefix_path") && j.kind == tool + ".configure") {
                auto f = j.fields.find(what);
                if (f != j.fields.end()) return f->second;
                return what == "srcdir" ? Value::Path(".") : Value::List({});
            }
        }
        throw EvalError{def.file, pos, std::format("native_build: rule.{} declared no job for \"{}\"", tool, what)};
    }

    // rule.cmake.template's param templates, as its errors name it and
    // where they find it: where the use block sets it, else where the
    // task does, else at the use line (CMAKE-004 rules 2 and 3).
    std::string templatesParam(const RuleDef& def) const {
        if (auto ps = sources_.find("templates"); ps != sources_.end() && !ps->second.block.empty()) return std::format("templates ({})", Address(def, "templates"));
        return Address(def, "templates");
    }
    [[noreturn]] void failAtTemplates(const RuleDef& def, const std::string& message) {
        if (auto b = blockPos_.find("templates"); b != blockPos_.end()) fail(b->second.first, b->second.second, message);
        if (auto v = values_.find(Address(def, "templates")); v != values_.end() && v->second.from_task) fail(v->second.first_file, v->second.first, message);
        fail(use_ ? use_->file : def.file, use_ ? use_->stmt->pos : def.stmt->pos, message);
    }

    // A cmake.template job's checks, as errors naming the task, the param
    // and where the task sets it (CMAKE-004 rules 2 and 3).
    template <typename ParamOf, typename FailAt>
    void templateChecks(const cxx::FieldValues& fields, const RuleDef& def, const ParamOf& paramOf, const FailAt& failAt) {
        std::string dir;
        if (auto d = fields.find("template_dir"); d != fields.end()) dir = d->second.Plain();
        if (auto e = cmake::tmpl::DirError(dir)) {
            failAt("template_dir", std::format("the task \"{}\": {} \"{}\" isn't a relative path with / as separator without empty, . or .. parts: it {}",
                                               t_.name, paramOf("template_dir"), dir, *e));
        }
        if (auto v = fields.find("values"); v != fields.end()) {
            for (const auto& [name, value] : v->second.entries) {
                if (cmake::tmpl::IsName(name)) continue;
                failAt("values", std::format("the task \"{}\": {} has the key \"{}\", which {}: a key is one or more of A-Z, a-z, 0-9, _, /, ., + and -",
                                             t_.name, paramOf("values"), name, name.empty() ? "is empty" : "holds another character"));
            }
        }
        const Value& tmpl = fields.at("template");
        std::string shown = tmpl.text;
        if (tmpl.producer.empty()) {
            if (const std::string taskDir = fileDir(t_.file); !taskDir.empty()) {
                auto [r, err] = filepath::Rel(taskDir, tmpl.text);
                if (!err) shown = r.str();
            }
        } else {
            shown = tmpl.String();
        }
        auto name = cmake::tmpl::OutputName(tmpl.text);
        if (!name) {
            failAtTemplates(def, std::format("the task \"{}\": {} lists the template \"{}\", whose name doesn't end in .in or .cmake: a template's name must "
                                             "end in .in or .cmake, which the expanded file's name leaves out",
                                             t_.name, templatesParam(def), shown));
        }
        const std::string out = cmake::tmpl::OutputPath(dir, *name);
        if (auto [it, added] = templateOutputs_.emplace(out, shown); !added) {
            failAtTemplates(def, std::format("the task \"{}\": {} lists the templates \"{}\" and \"{}\", which both give the file \"{}\"", t_.name,
                                             templatesParam(def), it->second, shown, out));
        }
    }

    // A cxx.config job's checks (CXX-020 rule 4), each an error naming the
    // task and the name, found where the use block writes the entry, or
    // else where it sets the param, or else at the use line.
    template <typename ParamKey>
    void configChecks(const cxx::FieldValues& fields, const ParamKey& paramKey, const std::string& file, Pos pos) {
        auto failParam = [&](const std::string& field, const std::string& key, const std::string& message) {
            if (const std::string param = paramKey(field); !param.empty()) {
                if (!key.empty()) {
                    if (auto at = mapEntryAt(param, key)) fail(at->first, at->second, message);
                }
                if (auto b = blockPos_.find(param); b != blockPos_.end()) fail(b->second.first, b->second.second, message);
            }
            if (use_) fail(use_->file, use_->stmt->pos, message);
            fail(file, pos, message);
        };
        if (auto e = cxx::config::Check(fields, t_.name)) failParam(e->field, e->key, e->message);
        // template_format says how the template is filled: set without
        // one, it is an error where the use block sets it.
        auto t = fields.find("template");
        const bool has = t != fields.end() && t->second.kind == Value::Kind::path;
        if (const std::string param = paramKey("template_format"); !has && !param.empty() && blockPos_.contains(param)) {
            failParam("template_format", {},
                      std::format("the task \"{}\": rule.cxx.config sets template_format without a template: template_format says how the "
                                  "config.h.in that template names is filled; set template, or leave template_format out",
                                  t_.name));
        }
    }

    // rule.cmake.template expands at least one template (CMAKE-004 rule 2).
    void templateUseChecks(const RuleDef& def, const auto& run) {  // run: a RuleRun, declared below
        templateOutputs_.clear();
        if (std::none_of(run.jobs.begin(), run.jobs.end(), [&](std::size_t k) { return out_.jobs[k].kind == cmake::tmpl::Kind; })) {
            failAtTemplates(def, std::format("the task \"{}\": {} is empty: it lists the templates to expand, as [\"config.h.in\"]", t_.name, templatesParam(def)));
        }
    }

    // The checks of rule.http.put that concern the whole of its files
    // (PUBLISH-001 rule 9), each an error at the param's location: in the
    // use block, or else where the task sets it.
    void putChecks(const Use& u, const RuleDef& def, const auto& run) {  // run: a RuleRun, declared below
        auto paramOf = [&](const std::string& key) {
            if (auto ps = sources_.find(key); ps != sources_.end() && !ps->second.block.empty()) return std::format("{} ({})", key, Address(def, key));
            return Address(def, key);
        };
        auto failAt = [&](const std::string& key, const std::string& message) {
            if (auto b = blockPos_.find(key); b != blockPos_.end()) fail(b->second.first, b->second.second, message);
            if (auto v = values_.find(Address(def, key)); v != values_.end() && v->second.from_task) fail(v->second.first_file, v->second.first, message);
            fail(u.file, u.stmt->pos, message);
        };
        std::vector<const DeclaredJob*> jobs;
        for (std::size_t k : run.jobs) {
            if (out_.jobs[k].kind == "http.put") jobs.push_back(&out_.jobs[k]);
        }
        if (jobs.empty()) failAt("files", std::format("the task \"{}\": {} is empty: it lists the files to upload", t_.name, paramOf("files")));
        const std::string url = jobs.front()->fields.at("url").Plain();
        if (jobs.size() > 1 && !url.ends_with("/")) {
            failAt("url", std::format("the task \"{}\": {} \"{}\" must end with / for more than one file: {} lists {} files, and each is uploaded to "
                                      "the directory url followed by its file name",
                                      t_.name, paramOf("url"), url, paramOf("files"), jobs.size()));
        }
        std::map<std::string, std::string> seen;  // by file name, the first file's path
        for (const auto* j : jobs) {
            const std::string& path = j->fields.at("file").text;
            auto [it, added] = seen.emplace(publish::FileName(path), path);
            if (!added) {
                failAt("files", std::format("the task \"{}\": {} lists \"{}\" and \"{}\", two files with the same file name \"{}\"", t_.name,
                                            paramOf("files"), it->second, path, it->first));
            }
        }
    }

    // rule.cxx.tidy runs clang-tidy, which an msvc toolchain doesn't have,
    // and can't read the module interfaces that C++ modules' compiles
    // produce: errors naming the task and its use line (CXX-010 rule 10).
    void tidyChecks(const Use& u) {
        if (const Toolchain* tc = config_->CxxToolchain(); tc && tc->kind == "msvc") {
            fail(u.file, u.stmt->pos,
                 std::format("the task \"{}\" uses rule.cxx.tidy, which runs clang-tidy with a gcc or clang toolchain, but the configuration \"{}\" "
                             "names the msvc toolchain \"{}\"",
                             t_.name, config_->name, tc->name));
        }
        if (auto it = values_.find("cxx.modules"); it != values_.end()) {
            TaskValue own;
            for (const auto& p : it->second.pieces) own.pieces.push_back(read(p));
            Value v = combineAs("cxx.modules", own, ValueType::Of(ValueType::Kind::boolean));
            if (v.kind == Value::Kind::boolean && v.b) {
                fail(u.file, u.stmt->pos,
                     std::format("the task \"{}\" uses rule.cxx.tidy and sets cxx.modules = true: clang-tidy can't read the module interfaces "
                                 "that the toolchain's compiles of C++ modules produce",
                                 t_.name));
            }
        }
    }

    // An oci.build job's checks where the task sets its params, and the
    // images its direct dependencies provide, by the names a Dockerfile's
    // FROM uses: an oci.pull image's name and an oci.build image's tags,
    // which Jolt adds as the field froms (DOCKER-001). A Dockerfile's error
    // names its line.
    template <typename FailAt, typename ParamOf>
    std::vector<std::pair<std::string, oci::Plan>> buildChecks(cxx::FieldValues& fields, const std::map<std::string, Pos>& fieldPos, FailAt& failAt,
                                                               ParamOf& paramOf, bool tagsGiven,
                          Pos jobPos, const std::string& file) {
        std::vector<std::pair<std::string, Value>> froms;
        std::set<std::string> seen;
        // The images rule.oci.pull of the task's earlier use lines pull,
        // whose jobs the build waits for (DOCKER-001).
        for (const auto& p : pulled_) {
            if (seen.insert(p.name).second) froms.emplace_back(p.name, p.archive);
        }
        // The direct dependency that publishes each image name: two that
        // publish the same name are an error naming the image and both
        // (DOCKER-001 rule 5).
        std::map<std::string, std::string> publishedBy;
        // The ONBUILD triggers an oci.build dependency declares for its
        // image, by its names (DOCKER-005).
        std::vector<std::pair<std::string, Value>> onbuild;
        // The platforms a dependency provides each image name for: its
        // platform, or the platforms of its index (DOCKER-006), and which.
        struct Provided {
            std::string task;
            std::vector<std::string> platforms;
            bool index = false;
        };
        std::map<std::string, Provided> provided;
        if (ctx_.direct) {
            for (const auto& [task, arts] : ctx_.direct->artifacts) {
                for (const auto& [art, fieldsOf] : arts.entries) {
                    if (art != "image") continue;
                    std::optional<Value> archive;
                    std::vector<std::string> names;
                    std::optional<Value> triggers;
                    Provided prov{task, {}, false};
                    for (const auto& [name, v] : fieldsOf.entries) {
                        if (name == "onbuild" && v.kind == Value::Kind::list) triggers = v;
                        if (name == "platform" && v.IsPlainString() && prov.platforms.empty()) prov.platforms.push_back(v.Plain());
                        if (name == "platforms" && v.kind == Value::Kind::list && !v.items.empty()) {
                            prov.platforms.clear();
                            for (const auto& x : v.items) prov.platforms.push_back(x.Plain());
                            prov.index = true;
                        }
                        if (name == "archive") {
                            if (v.kind == Value::Kind::path) archive = v;
                            else if (v.kind == Value::Kind::list && !v.items.empty()) archive = v.items.front();
                        } else if (name == "name" && v.IsPlainString()) {
                            names.push_back(v.Plain());
                        } else if (name == "tags" && v.kind == Value::Kind::list) {
                            for (const auto& t : v.items) names.push_back(t.Plain());
                        }
                    }
                    if (!archive) continue;
                    for (const auto& n : names) {
                        if (auto [other, fresh] = publishedBy.emplace(n, task); !fresh && other->second != task) {
                            fail(use_->file, use_->stmt->pos,
                                 std::format("the task \"{}\" requires both \"{}\" and \"{}\", which both publish an image named \"{}\", so a "
                                             "FROM naming it would be ambiguous; give one of them another name or tag",
                                             t_.name, other->second, task, n));
                        }
                        // An image the task pulls under the name of a
                        // dependency's image: a FROM naming it would be
                        // ambiguous.
                        for (const auto& p : pulled_) {
                            if (p.name != n) continue;
                            fail(p.file, p.pos,
                                 std::format("rule.oci.pull pulls the image \"{}\" under the name of an image the dependency \"{}\" provides, so a "
                                             "FROM naming it would be ambiguous; give the pull another name (name = \"...\")",
                                             n, task));
                        }
                        if (seen.insert(n).second) {
                            froms.emplace_back(n, *archive);
                            if (triggers && !triggers->items.empty()) onbuild.emplace_back(n, *triggers);
                            provided.emplace(n, prov);
                        }
                    }
                }
            }
        }
        fields["froms"] = Value::Map(froms);
        if (!onbuild.empty()) fields["onbuild"] = Value::Map(onbuild);
        oci::WorkspaceFiles wf;
        wf.is_file = [this](const std::string& p) { return isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
        wf.is_dir = [this](const std::string& p) { return isDirectory(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
        const std::string taskDir = fileDir(t_.file);
        auto checked = oci::CheckBuild(fields, t_.name, taskDir, config_->attrs.at("os").Plain() + "/" + config_->attrs.at("arch").Plain(), tagsGiven, wf, paramOf);
        if (auto* e = std::get_if<oci::FieldError>(&checked)) failAt(e->field, e->message);
        const oci::BuildJob& j = std::get<oci::BuildJob>(checked);
        // The platform and tags as their defaults resolve them here, from
        // the configuration and the task's name, in the job's own fields: a
        // worker runs the job with neither (DIST-001), and gives it the same
        // fingerprint as a local build, which covers them either way.
        fields["platform"] = Value::String(j.platform);
        // The configuration's platform, which BUILDPLATFORM names (DOCKER-006).
        fields["build_platform"] = Value::String(config_->attrs.at("os").Plain() + "/" + config_->attrs.at("arch").Plain());
        {
            std::vector<Value> tags;
            for (const auto& t : j.tags) tags.push_back(Value::String(t));
            fields["tags"] = Value::List(std::move(tags));
        }
        std::string text = j.source;
        if (!j.text) {
            text = readFile(ctx_.disk, inWorkspace(ctx_.workspace, j.source)).value_or("");
        }
        dockerfile_ = j.text ? t_.file : j.source;
        dockerfileText_ = j.text;
        auto at = [&](const oci::DockerfileError& e) {
            if (j.text) failAt("source", std::format("the Dockerfile of {}{}: {}", paramOf("source"), e.line > 0 ? std::format(", line {}", e.line) : "", e.message));
            if (e.line == 0 && !j.target.empty()) failAt("target", e.message);
            fail(j.source, Pos{e.line > 0 ? e.line : 1, 1}, e.message);
        };
        std::set<std::string> images;
        for (const auto& [n, v] : froms) images.insert(n);
        // Each COPY and ADD source matches files of the context; a symbolic
        // link is listed by its own path, never followed (CACHE-004).
        // A context in a job's output has files known only when the job
        // runs, which checks them (DOCKER-001 rule 1).
        const bool producedContext = !j.context_output.producer.empty();
        std::vector<std::string> listing =
            producedContext ? std::vector<std::string>{} : filesBelow(ctx_.disk, j.context.empty() ? ctx_.workspace : inWorkspace(ctx_.workspace, j.context), true);
        std::sort(listing.begin(), listing.end());
        // .dockerignore excludes files of the context (DOCKER-005).
        if (auto ignore = oci::IgnoreFile(j, wf.is_file)) listing = oci::Unignored(listing, readFile(ctx_.disk, inWorkspace(ctx_.workspace, *ignore)).value_or(""));
        // One plan per platform of an index, in their order (DOCKER-006);
        // one for the job's platform otherwise.
        std::vector<std::pair<std::string, oci::Plan>> plans;
        const std::vector<std::string> each = j.platforms.empty() ? std::vector<std::string>{""} : j.platforms;
        for (const std::string& platform : each) {
            oci::BuildJob pj = j;
            if (!platform.empty()) pj.platform = platform;
            pj.build_platform = fields["build_platform"].Plain();
            auto plan = oci::PlanBuild(text, pj, images);
            if (auto* e = std::get_if<oci::DockerfileError>(&plan)) at(*e);
            const oci::Plan& pl = std::get<oci::Plan>(plan);
            // A FROM names the image a dependency provides for the stage's
            // platform (DOCKER-006 rule 4): an index's image of it, or an
            // image of it; a platform without a variant is any variant's.
            for (std::size_t k : pl.built) {
                auto si = pl.stage_images.find(k);
                if (si == pl.stage_images.end()) continue;
                const std::string& sp = pl.stages[k].platform;
                for (const auto& name : si->second) {
                    auto it = provided.find(name);
                    if (it == provided.end() || it->second.platforms.empty()) continue;
                    const auto& ps = it->second.platforms;
                    auto matches = [&](const std::string& have) {
                        return have == sp || (std::count(sp.begin(), sp.end(), '/') == 1 && have.starts_with(sp + "/")) ||
                               (std::count(have.begin(), have.end(), '/') == 1 && sp.starts_with(have + "/"));
                    };
                    if (std::any_of(ps.begin(), ps.end(), matches)) continue;
                    std::string list;
                    for (const auto& x : ps) list += (list.empty() ? "" : ", ") + x;
                    at(oci::DockerfileError{pl.stages[k].line, std::format("FROM {}: no dependency provides the image \"{}\" for the platform {}; \"{}\" "
                                                                           "provides it for {}",
                                                                           name, name, sp, it->second.task, list)});
                }
            }
            if (!producedContext) {
                auto files = oci::ContextFiles(pl, listing);
                if (auto* e = std::get_if<oci::DockerfileError>(&files)) at(*e);
            }
            plans.emplace_back(platform, std::get<oci::Plan>(std::move(plan)));
        }
        // The ONBUILD triggers the image records, for the tasks that build
        // on it (DOCKER-005).
        if (auto triggers = oci::OnBuildTriggers(plans.front().second); !triggers.empty()) {
            std::vector<Value> list;
            for (const auto& t : triggers) list.push_back(Value::String(t));
            out_.exports["image"]["onbuild"] = Value::List(std::move(list));
        }
        (void)fieldPos;
        (void)jobPos;
        (void)file;
        return plans;
    }

    struct RuleRun {
        const RuleDef& def;
        std::vector<std::size_t> jobs;  // indexes into out_.jobs
        std::vector<std::string> tools;
        std::vector<std::string> hosts;
        std::vector<std::string> caps;  // its capabilities (SANDBOX-004)
        std::vector<std::string> granted{};  // host programs its use block grants (DSL-015)
        // Its tool params' programs (DSL-008): the host programs and tools
        // their placeholders, ${host.<name>} and ${tool:<key>}, name. A job
        // gets those its command uses.
        std::set<std::string> param_hosts{};
        std::set<std::string> param_tools{};
        // Its for each blocks over outputs("<dir>/<pattern>") so far
        // (DSL-031), by index into out_.creating: outputs(<ext>) stands for
        // their jobs' outputs with a path until they are created.
        std::vector<std::size_t> creating{};
    };

    // A tool param's value (DSL-008), written in file at pos: as if the rule
    // had use host.<name>, or a tool line naming the task. Returns the
    // placeholder of its program, which ${<name>} reads in the rule's body.
    Value toolParam(const std::string& name, const Value& v, const std::string& file, Pos pos, RuleRun& run) {
        if (v.b) {
            auto hostDef = hosts_(v.text);
            if (!hostDef) {
                fail(file, pos, std::format("the param \"{}\" of rule.{} names the host program \"host.{}\", which isn't defined", name, run.def.name, v.text));
            }
            hostDirs(*hostDef);
            run.param_hosts.insert(v.text);
            return Value::Placeholder("host." + v.text);
        }
        DepRef d;
        d.task = v.text;
        if (v.producer == "exec") d.exec = true;
        else if (!v.producer.empty()) d.config = v.producer;
        d.file = file;
        d.pos = pos;
        // Its key among the task's tools: the param's name, unless another
        // rule's tool of that name runs another program.
        auto same = [&](const ToolRef& t) { return t.dep.task == d.task && t.dep.exec == d.exec && t.dep.config == d.config && t.dep.bindings.empty(); };
        std::string key = name;
        for (int n = 2;; ++n) {
            auto it = std::find_if(out_.tools.begin(), out_.tools.end(), [&](const ToolRef& t) { return t.name == key; });
            if (it == out_.tools.end()) {
                out_.tools.push_back(ToolRef{key, d, name});
                break;
            }
            if (same(*it)) break;
            key = std::format("{}#{}", name, n);
        }
        run.param_tools.insert(key);
        return Value::Placeholder("tool:" + key);
    }

    // The host programs and tools of the rule's tool params that a job's
    // command uses get to the job (DSL-008).
    static void toolParamsUsed(DeclaredJob& j, const RuleRun& run) {
        if (run.param_hosts.empty() && run.param_tools.empty()) return;
        auto add = [](std::vector<std::string>& to, const std::string& n) {
            if (std::find(to.begin(), to.end(), n) == to.end()) to.push_back(n);
        };
        auto scan = [&](const Value& a) {
            for (const auto& seg : a.segments) {
                if (seg.kind != Segment::Kind::placeholder) continue;
                if (seg.text.starts_with("host.") && run.param_hosts.contains(seg.text.substr(5))) add(j.hosts, seg.text.substr(5));
                if (seg.text.starts_with("tool:")) {
                    std::size_t dot = seg.text.find('.');
                    std::string key = seg.text.substr(5, dot == std::string::npos ? std::string::npos : dot - 5);
                    if (run.param_tools.contains(key)) add(j.tools, key);
                }
            }
        };
        for (const auto& a : j.run) scan(a);
        for (const auto& [f, lines] : j.files) {
            for (const auto& l : lines) scan(l);
        }
    }

    // use host.<name> in a task's use block (DSL-015).
    void grant(const Stmt& s, const std::string& file, RuleRun& run) {
        if (s.target.size() != 2) fail(file, s.pos, "a use block grants host programs, as use host.sh");
        auto hostDef = hosts_(s.target[1]);
        if (!hostDef) fail(file, s.pos, std::format("there is no host program named \"host.{}\"", s.target[1]));
        hostDirs(*hostDef);
        if (std::find(run.granted.begin(), run.granted.end(), s.target[1]) == run.granted.end()) run.granted.push_back(s.target[1]);
    }

    // use caps.<name> in a rule's body or a task's use block (SANDBOX-004).
    void capability(const Stmt& s, const std::string& file, RuleRun& run) {
        std::string name;
        if (auto e = UnknownCapability(file, s, name)) throw Fail{*e};
        if (std::find(run.caps.begin(), run.caps.end(), name) == run.caps.end()) run.caps.push_back(name);
    }

    // A let in a rule's body or a block of it (DSL-029): it can't have the
    // name of a param of the rule, deps, exports, config or a tool.
    void ruleLocal(const Stmt& s, Scope& scope, RuleRun& run) {
        auto other = [&](const std::string& n) -> std::string {
            if (n == "deps" || n == "exports" || n == "config") return std::format("\"{}\"", n);
            if (paramNames(run.def).contains(n)) return std::format("the param \"{}\" of rule.{}", n, run.def.name);
            if (std::find(run.tools.begin(), run.tools.end(), n) != run.tools.end()) return std::format("the tool \"{}\"", n);
            return {};
        };
        if (auto e = DefineLocal(s, scope, ruleContext(run), other)) throw Fail{*e};
    }

    // ---- for each over outputs("<dir>/<pattern>") (DSL-031)

    // The for each whose jobs this evaluation declares, by its index among
    // the task's (out_.creating), and the files they are declared for.
    struct CreateFor {
        std::size_t index;
        const std::vector<std::string>* files;
    };
    std::optional<CreateFor> createFor_;
    std::vector<std::size_t> created_;  // the jobs it declared, by index into out_.jobs
    std::string createdPrefix_;          // their ids' prefix, while its body is evaluated
    std::size_t createdCount_ = 0;

    // The id of the next job the rule declares: <rule>#<n>, or for a job
    // that a for each creates, its creating job's id, the for each's index
    // and the job's number, which don't change the ids of the jobs declared
    // after the for each.
    std::string jobId(const RuleRun& run) {
        if (!createdPrefix_.empty()) return std::format("{}{}", createdPrefix_, createdCount_++);
        return std::format("{}{}#{}", prefix_, run.def.name, out_.jobs.size());
    }

    // The pattern of a for each's list outputs(<pattern>), if the list is
    // outputs() of a string with * or ** (DSL-031 rule 1).
    std::optional<std::string> createdPattern(const Expr& e, const Scope& scope, RuleRun& run) {
        if (e.kind != Expr::Kind::call || e.args.size() != 2 || e.args[0]->kind != Expr::Kind::name || e.args[0]->text != "outputs") return std::nullopt;
        auto r = Evaluate(*e.args[1], scope, ruleContext(run));
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        const Value& v = std::get<Value>(r);
        if (!v.IsPlainString() || !IsCreatedPattern(v.Plain())) return std::nullopt;
        return v.Plain();
    }

    // What the body of a for each over outputs(<pattern>) may not hold
    // (DSL-031 rule 3): params, tool, use, export and provide lines, and a
    // for each over outputs(<pattern>) written in place; also in its
    // switches' cases and its for each blocks.
    void checkCreatedBody(const std::vector<Stmt>& stmts, const std::string& file, const std::string& pattern) {
        for (const auto& s : stmts) {
            auto bad = [&](const std::string& what) {
                fail(file, s.pos,
                     std::format("{} can't be in the body of the for each over outputs(\"{}\"), which is evaluated once the job that writes its "
                                 "files has run: it holds job blocks, let, switch and for each over a list",
                                 what, pattern));
            };
            switch (s.kind) {
            case Stmt::Kind::param: bad(std::format("the param \"{}\"", s.name)); break;
            case Stmt::Kind::tool: bad(std::format("the tool \"{}\"", s.name)); break;
            case Stmt::Kind::use: bad("a use line"); break;
            case Stmt::Kind::provides: bad(std::format("provide {}", s.name)); break;
            case Stmt::Kind::block:
                if (s.keyword == "export") bad("an export block");
                break;
            case Stmt::Kind::switch_:
                for (const auto& c : s.cases) checkCreatedBody(c.body.stmts, file, pattern);
                break;
            case Stmt::Kind::for_each: {
                const Expr& e = *s.value;
                if (e.kind == Expr::Kind::call && e.args.size() == 2 && e.args[0]->kind == Expr::Kind::name && e.args[0]->text == "outputs" &&
                    e.args[1]->kind == Expr::Kind::string && IsCreatedPattern(e.args[1]->raw)) {
                    bad(std::format("the for each over outputs(\"{}\")", e.args[1]->raw));
                }
                if (s.body) checkCreatedBody(s.body->stmts, file, pattern);
                break;
            }
            default:
                break;
            }
        }
    }

    // A for each over outputs(<pattern>) (DSL-031): its creating job is the
    // job of the rule whose output directory the pattern starts with. Its
    // body is checked now and evaluated, once per file, only when this
    // evaluation declares its jobs (createFor_).
    void creatingForEach(const Stmt& s, const Scope& scope, RuleRun& run, const std::string& pattern) {
        const std::string& file = run.def.file;
        if (!createdPrefix_.empty()) {
            fail(file, s.pos, std::format("the for each over outputs(\"{}\") can't be in the body of another for each over outputs()", pattern));
        }
        std::optional<std::size_t> creating;
        std::string dir;
        for (std::size_t k : run.jobs) {
            for (const auto& o : out_.jobs[k].outputs) {
                if (o.ends_with("/") && pattern.size() > o.size() && pattern.starts_with(o)) {
                    creating = k;
                    dir = o;
                    break;
                }
            }
            if (creating) break;
        }
        if (!creating) {
            fail(file, s.pos,
                 std::format("the pattern \"{}\" of outputs() must start with an output directory of an earlier job of rule.{}, as \"suites/*.txt\" "
                             "for a job with outputs = [\"suites/\"], so that its files come from one job",
                             pattern, run.def.name));
        }
        checkCreatedBody(s.body->stmts, file, pattern);
        // Its variable can't hide a local (DSL-029).
        if (const LetSite* l = scope.Local(s.name)) {
            fail(file, s.pos, std::format("the variable \"{}\" of the for each hides the local \"{}\" of {} line {}", s.name, s.name, l->file, l->pos.line));
        }
        DeclaredJob& cj = out_.jobs.Mut()[*creating];
        cj.creates_for_each = true;
        const std::size_t index = out_.creating.size();
        out_.creating.push_back(CreatingForEach{cj.id, dir, pattern, run.def.name, file, s.pos});
        const std::string creatingId = cj.id;
        if (!createFor_ || createFor_->index != index) {
            run.creating.push_back(index);
            return;
        }
        createdPrefix_ = std::format("{}.{}.", creatingId, index);
        for (const auto& f : *createFor_->files) {
            Scope inner(&scope);
            const Value path = Value::Generated(creatingId, f);
            inner.SetLoopVar(s.name, path, LetSite{file, s.pos, {}});
            const std::size_t before = out_.jobs.size();
            try {
                ruleBody(s.body->stmts, inner, run);
            } catch (Fail& e) {
                e.err.message += std::format(" (in the for each over outputs(\"{}\") at {}:{}, for the file \"{}\" of the job {})", pattern, file,
                                             s.pos.line, f, creatingId);
                throw;
            }
            // Its fingerprint covers its rule, its job block's location,
            // the file and its creating job (rule 5).
            for (std::size_t k = before; k < out_.jobs.size(); ++k) {
                DeclaredJob& j = out_.jobs.Mut()[k];
                j.files.emplace_back(CreatedJobFile, std::vector<Value>{Value::String("rule " + j.rule),
                                                                        Value::String(std::format("job {}:{}:{}", j.file, j.pos.line, j.pos.col)),
                                                                        Value::String("file " + f), Value::String("by " + creatingId)});
                created_.push_back(k);
            }
        }
        createdPrefix_.clear();
        run.creating.push_back(index);
    }

public:
    // Evaluates the task again, declaring the jobs of its for each
    // out_.creating[index] for files (DSL-031).
    std::vector<DeclaredJob> RunCreated(std::size_t index, const std::vector<std::string>& files) {
        createFor_ = CreateFor{index, &files};
        TaskEvaluation all = Run();
        if (all.creating.size() <= index) throw Fail{Error{t_.file, t_.pos, std::format("the task \"{}\" has no for each over outputs() numbered {}", t_.name, index)}};
        std::vector<DeclaredJob> out;
        auto& jobs = all.jobs.Mut();
        for (std::size_t k : created_) out.push_back(std::move(jobs[k]));
        return out;
    }

private:
    void ruleBody(const std::vector<Stmt>& stmts, Scope& scope, RuleRun& run) {
        const std::string& file = run.def.file;
        if (auto e = BlockLets(stmts, scope, file)) throw Fail{*e};
        for (const auto& s : stmts) {
            switch (s.kind) {
            case Stmt::Kind::param:
                break;
            case Stmt::Kind::let_:
                ruleLocal(s, scope, run);
                break;
            case Stmt::Kind::tool: {
                ToolRef tr{s.name, depRef(*s.value, scope, file)};
                out_.tools.push_back(tr);
                run.tools.push_back(s.name);
                scope.Set(s.name, Value::Placeholder("tool:" + s.name));
                break;
            }
            case Stmt::Kind::inherit:
                fail(file, s.pos, "\"inherit\" belongs in a use block of a task");
            case Stmt::Kind::use: {
                if (!s.result.empty()) {
                    fail(file, s.pos, std::format("a result belongs to a use of a rule in a task, as {} = use rule.pb; a rule doesn't use rules",
                                                  s.result));
                }
                if (UsesCapability(s)) {
                    capability(s, file, run);
                    break;
                }
                if (s.target.size() != 2 || s.target[0] != "host") fail(file, s.pos, "a rule uses host programs, as use host.python3");
                auto hostDef = hosts_(s.target[1]);
                if (!hostDef) fail(file, s.pos, std::format("there is no host program named \"host.{}\"", s.target[1]));
                hostDirs(*hostDef);
                run.hosts.push_back(s.target[1]);
                Value host = scope.Find("host") ? *scope.Find("host") : Value::Map({});
                host.entries.emplace_back(s.target[1], Value::Placeholder("host." + s.target[1]));
                scope.Set("host", host);
                break;
            }
            case Stmt::Kind::for_each: {
                if (s.name == "none") fail(file, s.pos, ReservedNameMessage("the variable of a for each", s.name));  // DSL-033
                // One job per file an earlier job writes (DSL-031).
                if (auto pattern = createdPattern(*s.value, scope, run)) {
                    creatingForEach(s, scope, run, *pattern);
                    break;
                }
                Value list = eval(*s.value, scope, file, ownDir(file));
                if (list.IsNone()) {
                    fail(file, s.value->pos,
                         std::format("the value of {} is none, and for each needs a list; test it with != none, as for each x in v != none ? [v] : []",
                                     FormatExpr(*s.value)));
                }
                if (list.kind != Value::Kind::list) fail(file, s.value->pos, std::format("for each needs a list, found {}", list.TypeName()));
                // Its variable can't hide a local (DSL-029).
                if (const LetSite* l = scope.Local(s.name)) {
                    fail(file, s.pos, std::format("the variable \"{}\" of the for each hides the local \"{}\" of {} line {}", s.name, s.name, l->file,
                                                  l->pos.line));
                }
                for (const auto& item : list.items) {
                    Scope inner(&scope);
                    inner.SetLoopVar(s.name, item, LetSite{file, s.pos, {}});
                    // A job for a source gets the per-file values of the
                    // file blocks that match it (DSL-012), from the rule's
                    // params, not the variables of loops around this one.
                    if (item.kind == Value::Kind::path) {
                        for (const auto& [p, address] : perFileHere_) {
                            if (auto v = perFileValue(p, address, item, *ruleScope_)) inner.Set(p, std::move(*v));
                        }
                    }
                    ruleBody(s.body->stmts, inner, run);
                }
                break;
            }
            case Stmt::Kind::switch_:
                if (const Body* b = matchingCase(s, scope, file, ownDir(file))) {
                    ruleBody(b->stmts, scope, run);
                    // A case's lets are visible in it only (DSL-029).
                    for (const auto& st : b->stmts) {
                        if (st.kind == Stmt::Kind::let_) scope.Erase(st.name);
                    }
                }
                break;
            case Stmt::Kind::block:
                if (s.keyword == "job") {
                    job(s, scope, run);
                    break;
                }
                if (s.keyword == "export") {
                    exportBlock(s, scope, file, ownDir(file), /*from_task=*/false, &run);
                    // The task's export blocks for this artifact, so that the
                    // rule's later statements see them (DSL-009).
                    std::string name = DottedName(*s.label);
                    // They read the result of the rule's own use line as
                    // what the rule has provided so far, as r.install of
                    // r = use rule.cmake in export headers (DSL-009,
                    // CMAKE-001).
                    const std::string sym = use_ ? use_->stmt->result : std::string();
                    struct Unbind {
                        std::map<std::string, Value>& results;
                        std::string sym;
                        ~Unbind() {
                            if (!sym.empty()) results.erase(sym);
                        }
                    } unbind{results_, std::string()};
                    for (const auto& e : exports_) {
                        if (applied_.contains(e.stmt) || !e.stmt->label || DottedName(*e.stmt->label) != name) continue;
                        applied_.insert(e.stmt);
                        if (!sym.empty() && !results_.contains(sym)) {
                            std::vector<std::pair<std::string, Value>> fields;
                            for (const auto& [n, tv] : provided_) fields.emplace_back(n, combineAs(n, tv, std::nullopt));
                            results_[sym] = Value::Map(std::move(fields));
                            unbind.sym = sym;
                        }
                        exportBlock(*e.stmt, e.scope, e.file, e.dir, /*from_task=*/true);
                    }
                    scope.Set("exports", exportsValue());
                    break;
                }
                fail(file, s.pos, std::format("\"{}\" blocks in rules aren't implemented yet", s.keyword));
            case Stmt::Kind::provides:
                provides(s, scope, run);
                break;
            default:
                fail(file, s.pos, "this statement isn't allowed in a rule");
            }
        }
    }

    // resources { cpus = ...  memory = ...  timeout = ... } (DSL-014): each
    // field checked, and none may read the configuration.
    ResourceFields resourcesBlock(const Stmt& s, const Scope& scope, const std::string& file, const std::string& dir) {
        ResourceFields out;
        for (const auto& f : s.body->stmts) {
            if (f.kind != Stmt::Kind::assign || f.op != "=" || f.target.size() != 1) {
                fail(file, f.pos, "a resources block sets cpus, memory and timeout, as cpus = 4");
            }
            const std::string& name = f.target[0];
            ValueType::Kind type;
            if (name == "cpus") type = ValueType::Kind::integer;
            else if (name == "memory") type = ValueType::Kind::size;
            else if (name == "timeout") type = ValueType::Kind::duration;
            else fail(file, f.pos, std::format("a resources block has no field \"{}\"; its fields are cpus, memory and timeout", name));
            if (auto read = configReadIn(*f.value)) {
                fail(file, read->second, std::format("a resources block can't read the configuration attribute \"{}\"", read->first));
            }
            Value v = eval(*f.value, scope, file, dir, ValueType::Of(type));
            if (name == "cpus") {
                if (v.i < 1) fail(file, f.value->pos, std::format("the field \"cpus\" can't be {}: a job needs at least 1 CPU", v.i));
                out.cpus = v.i;
            } else if (name == "memory") {
                if (v.i <= 0) fail(file, f.value->pos, std::format("the field \"memory\" can't be {}: it is greater than 0 B", v.String()));
                out.memory = v.i;
            } else {
                if (v.i <= 0) fail(file, f.value->pos, std::format("the field \"timeout\" can't be {}: it is greater than 0 s", v.String()));
                out.timeout = v.i;
            }
        }
        return out;
    }

    // The first configuration attribute an expression reads, and where.
    static std::optional<std::pair<std::string, Pos>> configReadIn(const Expr& e) {
        if (std::string d = DottedName(e); d.starts_with("config.")) return std::pair{d.substr(7), e.pos};
        for (const auto& a : e.args) {
            if (a) {
                if (auto r = configReadIn(*a)) return r;
            }
        }
        for (const auto& p : e.parts) {
            if (p.expr) {
                if (auto r = configReadIn(*p.expr)) return r;
            }
        }
        for (const auto& en : e.entries) {
            if (en.value) {
                if (auto r = configReadIn(*en.value)) return r;
            }
        }
        return std::nullopt;
    }

    // A host program's definition, as the task instance's configuration
    // sees it: the attributes it reads are the task instance's (DSL-015,
    // DSL-006), and a relative directory is an error unless it starts with
    // ./ or ../, relative to the program's, as is any relative path
    // (DSL-046). Whether its directories, and the file at its path, exist
    // is the machine's, when a job is staged.
    void hostDirs(const HostDef& h) {
        if (!h.stmt || !h.stmt->body) return;
        std::function<void(const std::vector<Stmt>&)> walk = [&](const std::vector<Stmt>& stmts) {
            for (const auto& s : stmts) {
                if (s.kind == Stmt::Kind::switch_) {
                    if (const Body* b = matchingCase(s, Scope(), h.file, ownDir(h.file))) walk(b->stmts);
                    continue;
                }
                if (s.kind != Stmt::Kind::assign || s.target.size() != 1) continue;
                if (s.target[0] == "path") {  // DSL-046
                    Value v = eval(*s.value, Scope(), h.file, ownDir(h.file), ValueType::Of(ValueType::Kind::string));
                    if (auto e = HostPathError(h.name, v.Plain())) fail(h.file, s.value->pos, *e);
                    continue;
                }
                if (s.target[0] != "dirs") continue;
                Value v = eval(*s.value, Scope(), h.file, ownDir(h.file), ValueType::ListOf(ValueType::Of(ValueType::Kind::string)));
                for (const auto& d : v.items) {
                    // Absolute, or relative to the program's directory (DSL-015).
                    const std::string e = d.Plain();
                    if (!filepath::IsAbs(e) && !e.starts_with("./") && !e.starts_with("../")) {
                        fail(h.file, s.value->pos, std::format("\"{}\" isn't an absolute directory, or one relative to the program's, as \"../share\"", e));
                    }
                }
            }
        };
        walk(h.stmt->body->stmts);
    }

    // export <name> { field = value ... } (DSL-009): in a rule, it defines or
    // adds to a named artifact; in a task, it adds to one, with each field
    // taking the type the rule gave it (so strings become paths where the
    // rule's field holds paths).
    void exportBlock(const Stmt& s, const Scope& outer, const std::string& file, const std::string& dir, bool from_task, RuleRun* run = nullptr) {
        std::string name = s.label ? DottedName(*s.label) : std::string();
        if (name.empty()) fail(file, s.pos, "an export needs the artifact's name: export headers { ... }");
        // An artifact is a session artifact, or not, wherever it is
        // exported (ENGINE-016 rule 1).
        auto [kind, first] = exportKinds_.try_emplace(name, ExportKind{s.session, file, s.pos});
        if (!first && kind->second.session != s.session) {
            const ExportKind& k = kind->second;
            auto what = [](bool session) { return session ? "a session artifact" : "an artifact that isn't a session artifact"; };
            fail(file, s.pos,
                 std::format("the artifact \"{}\" is exported as {} on {} line {} and as {} here: an artifact is a session artifact, or not, "
                             "wherever it is exported (export {} session {{ ... }})",
                             name, what(k.session), k.file, k.pos.line, what(s.session), name));
        }
        if (s.session) ownSession_.insert(name);
        // The artifact that the block's reads of direct dependencies are
        // recorded for (ENGINE-019).
        struct Reading {
            DirectReads* dr;
            std::string before;
            Reading(DirectReads* d, const std::string& n) : dr(d) {
                if (dr) before = std::exchange(dr->artifact, n);
            }
            ~Reading() {
                if (dr) dr->artifact = before;
            }
        } reading(ctx_.direct_reads, name);
        exportFields(name, s, s.body->stmts, outer, file, dir, from_task, run);
    }

    // The statements of an export block s, or of the case of a switch in it
    // that applies (DSL-009, DSL-013), added to the artifact name.
    void exportFields(const std::string& name, const Stmt& s, const std::vector<Stmt>& stmts, const Scope& outer, const std::string& file,
                      const std::string& dir, bool from_task, RuleRun* run) {
        ArtifactFields& fields = ownSession_.contains(name) ? out_.session[name] : out_.exports[name];
        // The block's lets, visible in it only (DSL-029); a switch case's
        // body is a block of its own.
        Scope scope(&outer);
        if (auto e = BlockLets(stmts, scope, file)) throw Fail{*e};
        for (const auto& f : stmts) {
            if (f.kind == Stmt::Kind::let_) {
                if (run) {
                    ruleLocal(f, scope, *run);
                } else {
                    Scope rs(&scope);
                    addResults(*f.value, scope, rs);
                    defineLocal(f, scope, file, dir, &rs);
                }
                continue;
            }
            if (f.kind == Stmt::Kind::switch_) {
                // Its subject's configuration reads are the task instance's
                // (DSL-013 rule 8).
                if (const Body* b = matchingCase(f, scope, file, dir)) exportFields(name, s, b->stmts, scope, file, dir, from_task, run);
                continue;
            }
            if (f.kind != Stmt::Kind::assign || f.target.size() != 1) fail(file, f.pos, "an export block holds fields, as incpaths = [\"include\"]");
            const std::string& field = f.target[0];
            if (!f.type.name.empty()) {
                // A typed field (DSL-009): values tasks give it take this type.
                if (from_task) fail(file, f.pos, "a field's type is declared in the rule's export block, not in the task's");
                auto t = TypeFromAst(f.type, file);
                if (auto* err = std::get_if<EvalError>(&t)) throw Fail{*err};
                fieldTypes_[name].insert_or_assign(field, std::get<ValueType>(t));
            }
            Value v;
            if (run) {
                EvalContext c = ruleContext(*run);
                c.export_block = true;  // DSL-037
                auto r = Evaluate(*f.value, scope, c);
                if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
                v = std::get<Value>(r);
                // The java rules export their Maven artifacts by the lock's
                // keys, with their versions (JAVA-003 rule 3).
                if (name == "java" && field == "maven" && run->def.file == "<builtin>/java.rules") v = javaMavenKeys(v);
            } else {
                // A task's export block reads the results whose use lines
                // ran before it is applied (DSL-009, DSL-008).
                resultReads(*f.value, scope, file, &s);
                Scope rs(&scope);
                addResults(*f.value, scope, rs);
                // And the task's own task-scope values it reads by their
                // addresses; a bare read of one the task doesn't set leaves
                // the field as it is (DSL-009).
                if (!exportReads(*f.value, scope, file, rs)) continue;
                EvalContext c = contextAt(file, dir);
                c.export_block = true;  // DSL-037
                auto r = Evaluate(*f.value, rs, c);
                if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
                v = std::get<Value>(r);
            }
            // An artifact laid out with the placement operators, and the
            // first export block that places a file in it (DSL-037).
            if (Placed(v) && !ownSession_.contains(name)) layoutAt_.try_emplace(name, file, s.pos);
            if (v.kind == Value::Kind::path && v.place && f.op == "+=") v = Value::List({std::move(v)});
            if (std::string param = DottedName(*f.value); !from_task && !param.empty()) {
                // A field set from a rule's param has the param's type.
                if (auto pt = paramTypes_.find(param); pt != paramTypes_.end()) fieldTypes_[name].insert_or_assign(field, pt->second);
            }
            auto it = fields.find(field);
            std::optional<ValueType> type;
            if (auto ft = fieldTypes_.find(name); ft != fieldTypes_.end()) {
                if (auto t = ft->second.find(field); t != ft->second.end()) type = t->second;
            }
            if (!type && it != fields.end() && it->second.kind == Value::Kind::list && !it->second.items.empty() &&
                it->second.items.front().kind == Value::Kind::path) {
                type = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));
            }
            if ((from_task || !f.type.name.empty()) && type) {
                EvalContext c = contextAt(file, dir);
                c.export_block = true;  // its placements are the artifact's (DSL-037)
                auto r = Coerce(std::move(v), *type, f.value->pos, c);
                if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
                v = std::get<Value>(r);
            }
            if (f.op == "=" || it == fields.end()) {
                fields[field] = std::move(v);
            } else {
                if (it->second.kind != Value::Kind::list || v.kind != Value::Kind::list) {
                    fail(file, f.pos, std::format("\"+=\" adds to a list, and the field \"{}\" isn't one", field));
                }
                it->second.items.Append(v.items);
            }
        }
    }

    // The names an expression's comprehensions bind, as s in
    // [for s in xs: s.stem]: no task-scope address starts with one.
    static void boundNames(const Expr& e, std::set<std::string>& out) {
        if (e.kind == Expr::Kind::comprehension || e.kind == Expr::Kind::map_comprehension) out.insert(e.text);
        for (const auto& a : e.args) {
            if (a) boundNames(*a, out);
        }
        for (const auto& p : e.parts) {
            if (p.expr) boundNames(*p.expr, out);
        }
        for (const auto& en : e.entries) {
            if (en.value) boundNames(*en.value, out);
        }
    }

    // The task-scope addresses <family>.<name> that the right side of an
    // assignment in a task's export block reads, set in into (DSL-009): the
    // value the task's own statements give the address, not what rules
    // provided, a use block gave or a file block gives per file. An address
    // the task doesn't set that a rule the task uses declares reads, inside
    // an expression, as the default of the param that declares it; false
    // when the right side is just such an address, which leaves the field
    // as it is. An address neither set nor declared is an error naming it
    // and where it is read.
    bool exportReads(const Expr& rhs, const Scope& scope, const std::string& file, Scope& into) {
        std::vector<std::pair<std::string, Pos>> reads;
        wholeDottedNames(rhs, reads);
        std::set<std::string> bound;
        boundNames(rhs, bound);
        const std::string whole = DottedName(rhs);
        for (const auto& [d, pos] : reads) {
            const std::string first = d.substr(0, d.find('.'));
            if (first == "deps" || first == "exports" || bound.contains(first) || !taskScopeName(d, scope)) continue;
            const std::size_t second = d.find('.', d.find('.') + 1);
            const std::string address = second == std::string::npos ? d : d.substr(0, second);
            if (into.Find(address)) continue;
            TaskValue own;
            if (auto it = values_.find(address); it != values_.end()) {
                for (const auto& p : it->second.pieces) {
                    if (p.from.kind != "provided") own.pieces.push_back(read(p));
                }
            }
            if (!own.pieces.empty()) {
                std::optional<ValueType> type;
                if (auto t = addressTypes_.find(address); t != addressTypes_.end()) type = t->second;
                into.Set(address, combineAs(address, own, type));
                continue;
            }
            if (!declaredAddresses_.contains(address)) fail(file, pos, std::format("no rule used by the task \"{}\" declares \"{}\"", t_.name, d));
            if (d == whole) return false;
            into.Set(address, exportDefault(address, file, pos));
        }
        return true;
    }

    // The default of the params at address of the rules the task uses, as
    // those rules evaluate it, which an export block reads inside an
    // expression when the task doesn't set the address. An error naming the
    // address and where it is read (file, pos) when they have none, give
    // different defaults, or a default reads other params (DSL-009).
    Value exportDefault(const std::string& address, const std::string& file, Pos pos) {
        auto unset = [&](const std::string& why) {
            fail(file, pos,
                 std::format("the export block reads \"{}\" inside an expression, which the task \"{}\" doesn't set, and {}; set {} in the task",
                             address, t_.name, why, address));
        };
        std::optional<Value> found;
        std::string from;
        for (const auto& u : uses_) {
            auto def = rules_(u.rule);
            if (!def || unaddressed(*def)) continue;  // CXX-020 rule 2
            std::set<std::string> params;
            for (const auto& st : def->stmt->body->stmts) {
                if (st.kind == Stmt::Kind::param) params.insert(st.name);
            }
            for (const auto& st : def->stmt->body->stmts) {
                if (st.kind != Stmt::Kind::param || Address(*def, st.name) != address) continue;
                if (!st.value) unset(std::format("rule.{} gives it no default", def->name));
                std::set<std::string> names;
                dottedNames(*st.value, names);
                for (const auto& n : names) {
                    if (params.contains(n.substr(0, n.find('.')))) unset(std::format("its default in rule.{} reads the param \"{}\"", def->name, n));
                }
                auto ty = TypeFromAst(st.type, def->file, st.name, true, true);
                if (auto* e = std::get_if<EvalError>(&ty)) throw Fail{*e};
                Scope none;
                none.Set("deps", deps_);
                Value v = eval(*st.value, none, def->file, ownDir(def->file), std::get<ValueType>(ty));
                if (found && found->String() != v.String()) {
                    unset(std::format("rule.{} and rule.{} give it different defaults", from, def->name));
                }
                if (!found) from = def->name;
                found = std::move(v);
            }
        }
        if (!found) unset("no rule the task uses gives it a default");
        return *found;
    }

    // The task's own artifacts so far, as rules read them: exports.<artifact>.<field>.
    Value exportsValue() const {
        std::vector<std::pair<std::string, Value>> arts;
        for (const auto& [art, fields] : out_.exports) {
            std::vector<std::pair<std::string, Value>> fs;
            for (const auto& [f, v] : fields) fs.emplace_back(f, v);
            arts.emplace_back(art, Value::Map(std::move(fs)));
        }
        return Value::Map(std::move(arts));
    }

    DepRef depRef(const Expr& e, const Scope& scope, const std::string& file) {
        DepRef d;
        d.file = file;
        d.pos = e.pos;
        const Expr* cur = &e;
        if (cur->kind == Expr::Kind::binding) {
            for (const auto& en : cur->entries) d.bindings.push_back(Binding{en.key, evalPiece(*en.value, scope, file, ownDir(file)), file, en.pos, ownDir(file), en.value->pos});
            cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Kind::at_config) {
            if (cur->text == "exec") d.exec = true;
            else d.config = cur->text;
            cur = cur->args[0].get();
        }
        d.task = DottedName(*cur);
        if (d.task.empty()) fail(file, cur->pos, "tool names a task, as tool protoc = task protoc@exec");
        return d;
    }

    // A job block's own resources block (DSL-014), kept for the job it
    // declares; false for any other statement.
    std::optional<ResourceFields> pendingResources_;
    bool ownResources(const Stmt& f, const Scope& scope, const std::string& file) {
        if (f.kind != Stmt::Kind::block || f.keyword != "resources") return false;
        if (f.label) fail(file, f.pos, "a job's resources block names no kind: resources { cpus = 4 }");
        if (pendingResources_) fail(file, f.pos, "a job has one resources block");
        pendingResources_ = resourcesBlock(f, scope, file, ownDir(file));
        return true;
    }

    // An argument of a command: a string, or a path or placeholder as a
    // string of it (DSL-008).
    Value argument(Value a, const std::string& file, Pos pos) const {
        if (a.kind == Value::Kind::string) return a;
        if (a.kind == Value::Kind::path || a.kind == Value::Kind::placeholder) {
            Value str = Value::String("");
            str.segments.push_back(a.kind == Value::Kind::path ? Segment{Segment::Kind::path, a.text, a.producer}
                                                               : Segment{Segment::Kind::placeholder, a.text});
            return str;
        }
        fail(file, pos, std::format("an argument is a string or a path, found {}", a.TypeName()));
    }

    // A job's run written in Python (DSL-025): its script and arguments, or
    // its code, with the rule's values as the globals it gets.
    void pythonRun(DeclaredJob& j, const Expr& e, const Scope& scope, RuleRun& run) {
        const std::string& file = run.def.file;
        auto eval = [&](const Expr& x, std::optional<ValueType> t) {
            auto r = Evaluate(x, scope, ruleContext(run), t);
            if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
            return std::get<Value>(r);
        };
        PythonRun p;
        if (e.kind == Expr::Kind::python_script) {
            const Expr& list = *e.args[0];
            // The script, relative to the rule file like any path written
            // there (DSL-002), then its arguments, one per element.
            p.script = eval(*list.args[0], ValueType::Of(ValueType::Kind::path));
            for (std::size_t k = 1; k < list.args.size(); ++k) p.args.push_back(argument(eval(*list.args[k], std::nullopt), file, list.args[k]->pos));
        } else {
            p.code = DedentPython(e.raw);
            p.label = std::format("<python block of rule.{}>", run.def.name);
        }
        // Each param by its short name, with its value for this job.
        for (const auto& s : run.def.stmt->body->stmts) {
            if (s.kind != Stmt::Kind::param) continue;
            if (const Value* v = scope.Find(s.name)) p.params.emplace_back(s.name, *v);
        }
        if (const Value* d = scope.Find("deps")) p.deps = *d;
        // The full name, with every parameter, those at their default
        // included, unlike the printed task instance (DSL-025, ENGINE-002).
        p.task = prefix_.empty() ? t_.name : InstanceName(t_.name, params_, config_->name);
        MakePythonJob(j, p);
    }

    // Whether a job reads another job's outputs: among its inputs, its
    // candidates, its command's arguments, the files written for it and its
    // fields (ENGINE-018 rule 7).
    static bool readsJobOutputs(const DeclaredJob& j) {
        std::function<bool(const Value&)> reads = [&](const Value& v) -> bool {
            if (v.kind == Value::Kind::path && !v.producer.empty()) return true;
            for (const auto& seg : v.segments) {
                if (seg.kind == Segment::Kind::path && !seg.producer.empty()) return true;
            }
            for (const auto& item : v.items) {
                if (reads(item)) return true;
            }
            for (const auto& [k, e] : v.entries) {
                if (reads(e)) return true;
            }
            return false;
        };
        for (const auto& in : j.inputs) {
            if (reads(in)) return true;
        }
        for (const auto& c : j.candidates) {
            if (reads(c)) return true;
        }
        for (const auto& a : ValuesView(j.run)) {  // not made for it, if it is in runs
            if (reads(a)) return true;
        }
        for (const auto& [name, lines] : j.files) {
            for (const auto& l : lines) {
                if (reads(l)) return true;
            }
        }
        for (const auto& [name, v] : j.fields) {
            if (reads(v)) return true;
        }
        return false;
    }

    // keep_going and after_failure, which every job block may set
    // (ENGINE-018 rule 1): whether f sets one, which it then evaluates.
    bool whenField(const Stmt& f, const Scope& scope, RuleRun& run, bool& keepGoing, bool& afterFailure) {
        if (f.kind != Stmt::Kind::assign || f.op != "=" || f.target.size() != 1) return false;
        const std::string& field = f.target[0];
        if (field != "keep_going" && field != "after_failure") return false;
        auto r = Evaluate(*f.value, scope, ruleContext(run), ValueType::Of(ValueType::Kind::boolean));
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        const bool v = std::get<Value>(r).b;
        (field == "keep_going" ? keepGoing : afterFailure) = v;
        return true;
    }

    // An after_failure job runs after the jobs whose outputs it reads: one
    // that reads none is an error at its job block (ENGINE-018 rule 7).
    void checkAfterFailure(const DeclaredJob& j, const Stmt& s, const std::string& file) {
        if (!j.after_failure || readsJobOutputs(j)) return;
        // Checked when the task was evaluated: when a for each over
        // outputs("<dir>/<pattern>") creates no job, a job that read only
        // their outputs reads none (DSL-031).
        if (createFor_) return;
        const std::string what = j.kind == "job" ? std::string("the job") : std::format("the {} job", j.kind);
        fail(file, s.pos,
             std::format("{} of rule.{}{} has after_failure = true but reads no other job's outputs: it runs after the jobs whose outputs it reads", what,
                         j.rule, j.outputs.empty() ? std::string() : " that writes " + j.outputs.front()));
    }

    // A cxx.embed job's checks, as errors at its use line naming the task
    // (CXX-014 rule 5), and its identifiers, which it gets as its field ids
    // (rule 4): the path of each file relative to the task's recipe
    // directory, to the directory output of a job of the task it is below,
    // or to the output of the job that produces it.
    // The cxx.embed_header job of the same use (checks false) gets the
    // same identifiers without the checks, and doesn't keep files, which it
    // doesn't read (rule 2).
    template <typename ParamOf>
    void embedChecks(cxx::FieldValues& fields, const Stmt& s, const std::string& file, const ParamOf& paramOf, bool checks) {
        const std::string at = use_ ? use_->file : file;
        const Pos pos = use_ ? use_->stmt->pos : s.pos;
        auto failUse = [&](const std::string& m) {
            if (checks) fail(at, pos, std::format("the task \"{}\": {}", t_.name, m));
        };
        std::vector<Value> files;
        if (auto f = fields.find("files"); f != fields.end()) files.assign(f->second.items.begin(), f->second.items.end());
        if (files.empty()) failUse(std::format("{} is empty: list the files to embed", paramOf("files")));
        const std::string prefix = fields.contains("prefix") ? fields.at("prefix").Plain() : std::string();
        const std::string header = fields.contains("header") ? fields.at("header").Plain() : std::string("embed");
        if (auto e = cxx::embed::HeaderError(header)) {
            failUse(std::format("{} \"{}\" isn't a file name without a directory: it {}", paramOf("header"), header, *e));
        }
        if (auto [it, fresh] = checks ? embedHeaders_.try_emplace(header, at, pos) : std::pair(embedHeaders_.end(), true); !fresh) {
            failUse(std::format("rule.cxx.embed is used on {}:{} and {}:{} with the same header \"{}\"; set another header in one of them",
                                it->second.first, it->second.second.line, at, pos.line, header));
        }
        const std::string taskDir = fileDir(t_.file);
        std::vector<std::string> ids, names;  // names: as the errors name them
        for (const auto& f : files) {
            std::string rel = f.text;
            if (f.producer.empty()) {
                if (!taskDir.empty()) {
                    auto [r, err] = filepath::Rel(taskDir, f.text);
                    if (!err) rel = r.str();
                }
                const std::string abs = inWorkspace(ctx_.workspace, f.text);
                if (!isRegularFile(ctx_.disk, abs)) {
                    failUse(std::format("{} lists \"{}\", which {}", paramOf("files"), rel, typeAt(ctx_.disk, abs) ? "isn't a file" : "doesn't exist"));
                }
            } else {
                // Below a directory output of a job of the task: relative to it.
                for (const auto& j : out_.jobs) {
                    if (j.id != f.producer) continue;
                    for (const auto& o : j.outputs) {
                        if (o.ends_with("/") && rel.starts_with(o) && rel.size() > o.size()) {
                            rel = rel.substr(o.size());
                            break;
                        }
                    }
                }
            }
            ids.push_back(cxx::embed::Identifier(prefix, rel));
            names.push_back(f.producer.empty() ? rel : f.String());
        }
        if (auto c = cxx::embed::FindClash(ids)) {
            failUse(std::format("{} lists \"{}\" and \"{}\", which both define the identifier {}; rename one of the files", paramOf("files"),
                                names[c->a], names[c->b], c->id));
        }
        if (auto k = cxx::embed::FindInvalid(ids)) {
            failUse(std::format("{} lists \"{}\", whose identifier {} {}; set {} so that it is a C identifier", paramOf("files"), names[*k],
                                ids[*k], cxx::embed::IsKeyword(ids[*k]) ? "is a C or C++ keyword" : "starts with a digit", paramOf("prefix")));
        }
        std::vector<Value> values;
        for (auto& id : ids) values.push_back(Value::String(std::move(id)));
        fields["ids"] = Value::List(std::move(values));
        if (!checks) {
            fields.erase("files");
            fields.erase("prefix");
        }
    }

    // A job block (DSL-008).
    // The precompiled header of the rule's cxx.pch job of language, made a
    // job of the task the first time a compile uses it, for a compile that
    // force-includes header (CXX-016 rules 4 and 5); nothing if the rule
    // declared none for it.
    std::optional<Value> usePch(const std::string& language, const Value& header, RuleRun& run) {
        auto it = pendingPch_.find(language);
        if (it == pendingPch_.end()) return std::nullopt;
        PendingPch& p = it->second;
        if (auto src = p.job.fields.find("source"); src == p.job.fields.end() || !(src->second == header)) return std::nullopt;
        if (p.id.empty()) {
            DeclaredJob j = p.job;
            j.id = jobId(run);
            if (p.resources) jobResources_[out_.jobs.size()] = *p.resources;
            run.jobs.push_back(out_.jobs.size());
            intern(j);
            p.id = j.id;
            out_.jobs.push_back(std::move(j));
        }
        return Value::Generated(p.id, p.job.outputs.front());
    }

    void job(const Stmt& s, const Scope& outer, RuleRun& run) {
        const std::string& file = run.def.file;
        // The block's lets, visible in it only (DSL-029).
        Scope scope(&outer);
        if (auto e = BlockLets(s.body->stmts, scope, file)) throw Fail{*e};
        std::string kind = s.label ? DottedName(*s.label) : std::string("job");
        if (cxx::IsPrimitive(kind)) {
            primitiveJob(s, scope, run, kind);
            return;
        }
        if (kind != "job") fail(file, s.pos, std::format("there is no primitive named \"{}\"", kind));
        DeclaredJob j;
        j.kind = kind;
        j.rule = run.def.name;
        j.file = file;
        j.pos = s.pos;
        j.id = jobId(run);
        j.tools = run.tools;
        j.hosts = run.hosts;
        for (const auto& h : run.granted) {  // granted by the task's use block (DSL-015)
            if (std::find(j.hosts.begin(), j.hosts.end(), h) == j.hosts.end()) j.hosts.push_back(h);
        }
        bool hasRun = false;
        const Expr* python = nullptr;  // run = python [...] or python { ... } (DSL-025)
        std::optional<Pos> candidatesAt, depfileAt;  // where the job block sets them (IDENT-002)
        for (const auto& f : s.body->stmts) {
            if (f.kind == Stmt::Kind::let_) {
                ruleLocal(f, scope, run);
                continue;
            }
            if (ownResources(f, scope, file)) continue;
            if (whenField(f, scope, run, j.keep_going, j.after_failure)) continue;  // ENGINE-018
            if (f.kind != Stmt::Kind::assign || f.op != "=" || f.target.size() != 1) {
                fail(file, f.pos, "a job block sets inputs, outputs and run, as inputs = [p]");
            }
            const std::string& field = f.target[0];
            // With outputs(): a job can read the outputs of the rule's earlier jobs.
            auto evalField = [&](std::optional<ValueType> t) {
                auto r = Evaluate(*f.value, scope, ruleContext(run), t);
                if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
                return std::get<Value>(r);
            };
            if (field == "inputs") {
                j.inputs = ValueList({}, evalField(ValueType::ListOf(ValueType::Of(ValueType::Kind::path))).items.Share());
            } else if (field == "outputs") {
                for (const auto& o : evalField(ValueType::ListOf(ValueType::Of(ValueType::Kind::string))).items) {
                    if (!o.IsPlainString()) fail(file, f.value->pos, "outputs are plain paths relative to ${out}, without placeholders");
                    auto norm = ResolvePath("", o.Plain());
                    if (!norm || norm->empty()) fail(file, f.value->pos, std::format("the output \"{}\" must stay inside the job's ${{out}}", o.Plain()));
                    // A trailing "/" makes it a directory output (DSL-008).
                    j.outputs.push_back(o.Plain().ends_with("/") ? *norm + "/" : *norm);
                }
            } else if (field == "run" && (f.value->kind == Expr::Kind::python_script || f.value->kind == Expr::Kind::python_code)) {
                // python [...] or python { ... } (DSL-025): made once the
                // job's inputs and outputs are known.
                python = &*f.value;
                hasRun = true;
            } else if (field == "run") {
                Value v = evalField(std::nullopt);
                if (v.kind != Value::Kind::list || v.items.empty()) fail(file, f.value->pos, "run is a non-empty list of arguments, as run = [\"${protoc}\", p]");
                for (const auto& a : v.items) j.run.push_back(argument(a, file, f.value->pos));
                hasRun = true;
            } else if (field == "candidates") {
                // Files the job may read, by path in its base fingerprint (IDENT-002).
                j.candidates = evalField(ValueType::ListOf(ValueType::Of(ValueType::Kind::path))).items;
                candidatesAt = f.pos;
            } else if (field == "depfile") {
                Value v = evalField(ValueType::Of(ValueType::Kind::string));
                if (!v.IsPlainString()) fail(file, f.value->pos, "depfile is a plain path relative to ${out}, without placeholders");
                auto norm = ResolvePath("", v.Plain());
                if (!norm || norm->empty() || v.Plain().ends_with("/")) {
                    fail(file, f.value->pos, std::format("the depfile \"{}\" must be a file inside the job's ${{out}}", v.Plain()));
                }
                j.depfile = *norm;
                depfileAt = f.pos;
            } else {
                fail(file, f.pos,
                     std::format("a job has no field \"{}\"; its fields are inputs, outputs, run, candidates, depfile, keep_going and after_failure", field));
            }
        }
        if (!hasRun) fail(file, s.pos, "a job needs run, the command it executes");
        if (python) pythonRun(j, *python, scope, run);
        // candidates and depfile go together (IDENT-002).
        if (candidatesAt.has_value() != depfileAt.has_value()) {
            std::string job = std::format("the job of rule.{}{}", run.def.name, j.outputs.empty() ? std::string() : " that writes " + j.outputs.front());
            if (candidatesAt) {
                fail(file, *candidatesAt,
                     std::format("{} declares candidates but no depfile: a job with candidates names the ones its command read in a depfile", job));
            }
            fail(file, *depfileAt, std::format("{} declares a depfile but no candidates: the depfile names which candidates its command read", job));
        }
        checkAfterFailure(j, s, file);  // ENGINE-018 rule 7
        toolParamsUsed(j, run);
        if (pendingResources_) jobResources_[out_.jobs.size()] = *std::exchange(pendingResources_, std::nullopt);
        run.jobs.push_back(out_.jobs.size());
        intern(j);
        out_.jobs.push_back(std::move(j));
    }

    // A primitive job block, as job cxx.compile { source = p }: its fields
    // are type-checked like params, and it becomes a job whose command the
    // primitive makes (CXX-004).
    void primitiveJob(const Stmt& s, const Scope& outer, RuleRun& run, const std::string& kind) {
        const std::string& file = run.def.file;
        // The block's lets, visible in it only (DSL-029).
        Scope scope(&outer);
        if (auto e = BlockLets(s.body->stmts, scope, file)) throw Fail{*e};
        // A cxx.tidy job reads the incpaths of the task's headers artifact,
        // as rule.cxx.library's compiles do, which a task that uses only
        // rule.cxx.tidy may not export: then none (CXX-010 rule 3).
        if (kind == "cxx.tidy" && !out_.exports.contains("headers")) {
            const Value current = exportsValue();
            std::vector<std::pair<std::string, Value>> arts(current.entries.begin(), current.entries.end());
            arts.emplace_back("headers", Value::Map({{"defines", Value::List({})}, {"files", Value::List({})}, {"incpaths", Value::List({})}}));
            scope.Set("exports", Value::Map(std::move(arts)));
        }
        const auto& decls = cxx::Fields(kind);
        // One context for the block's fields, not one made for each.
        const EvalContext fieldContext = ruleContext(run);
        cxx::FieldValues fields;
        std::map<std::string, Pos> fieldPos;           // where each field's value is
        std::map<std::string, std::string> fieldParam;  // the rule param a field takes, if its value is one
        bool keepGoing = false, afterFailure = false;  // ENGINE-018
        for (const auto& f : s.body->stmts) {
            if (f.kind == Stmt::Kind::let_) {
                ruleLocal(f, scope, run);
                continue;
            }
            if (ownResources(f, scope, file)) continue;
            if (whenField(f, scope, run, keepGoing, afterFailure)) continue;
            if (f.kind != Stmt::Kind::assign || f.op != "=" || f.target.size() != 1) {
                fail(file, f.pos, std::format("a {} job sets its fields, as {} = ...", kind, decls.front().name));
            }
            const std::string& name = f.target[0];
            auto d = std::find_if(decls.begin(), decls.end(), [&](const cxx::FieldDecl& x) { return x.name == name; });
            if (d == decls.end()) {
                std::string names;
                for (const auto& x : decls) names += (names.empty() ? "" : ", ") + x.name;
                fail(file, f.pos, std::format("{} has no field \"{}\"; its fields are {}", kind, name, names));
            }
            if (fields.contains(name)) fail(file, f.pos, std::format("the field \"{}\" is set twice", name));
            // A tree job's files is a map<string, path> or a layout (FILES-001
            // rule 1, DSL-039 rule 5): a layout's entries, each source and
            // its place, as the artifact.layout job's (DSL-037).
            const bool treeLayout = kind == "tree" && name == "files";
            auto r = Evaluate(*f.value, scope, fieldContext, treeLayout ? std::nullopt : std::optional<ValueType>(d->type));  // with outputs(), for archives and links
            if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
            Value v = std::get<Value>(r);
            if (treeLayout) {
                const bool layout = v.kind == Value::Kind::list;
                auto c = Coerce(std::move(v), layout ? ValueType::Of(ValueType::Kind::layout) : d->type, f.value->pos, fieldContext);
                if (auto* err = std::get_if<EvalError>(&c)) throw Fail{*err};
                v = std::get<Value>(c);
                if (layout) {
                    std::vector<LayoutEntry> entries;
                    for (const auto& p : v.items) entries.push_back(EntryOf(p));
                    v = EntriesValue(entries);
                }
            }
            if (d->directory && v.kind == Value::Kind::path && !v.producer.empty() && !v.text.empty() && !v.text.ends_with("/")) v.text += "/";
            // A field set from a param with allowed values, as rule.archive's
            // format, was checked where the task sets the param (DSL-008
            // rule 39, FILES-002 rule 20).
            if (!d->allowed.empty()) {
                if (!v.IsPlainString() || std::find(d->allowed.begin(), d->allowed.end(), v.Plain()) == d->allowed.end()) {
                    std::string allowed;
                    for (const auto& a : d->allowed) allowed += (allowed.empty() ? "" : ", ") + std::format("\"{}\"", a);
                    fail(file, f.value->pos, std::format("{} can't be {}; it is one of {}", name, v.String(), allowed));
                }
            }
            fields.emplace(name, std::move(v));
            fieldPos.emplace(name, f.value->pos);
            if (std::string param = DottedName(*f.value); paramTypes_.contains(param)) fieldParam.emplace(name, param);
        }
        for (const auto& d : decls) {
            if (d.required && !fields.contains(d.name)) fail(file, s.pos, std::format("a {} job needs the field \"{}\"", kind, d.name));
        }
        // rule.cxx.tidy checks the C and C++ sources that are files of a
        // workspace: an assembly source, or one another job generates, as
        // those rule.protobuf.cxx provides, gets no job (CXX-010 rule 1).
        if (kind == "cxx.tidy") {
            const Value& src = fields.at("source");
            std::string lang = fields.contains("language") ? fields.at("language").Plain() : std::string();
            if (lang.empty()) lang = cxx::LanguageOf(src.text).value_or("");
            if (!src.producer.empty() || lang == "asm") return;
        }
        // A header source of rule.cxx.library, rule.cxx.executable or
        // rule.cxx.tidy gets no job (CXX-012 rules 1 and 3); it, and a file
        // of the sources with a header's extension whose cxx.language is
        // set, is a candidate of the rule's other jobs, after their own
        // candidates (rule 2).
        if ((kind == "cxx.compile" || kind == "cxx.scan" || kind == "cxx.tidy" || kind == "cxx.pch") && cxxSourcesRule(run.def) && !headerCandidates_.empty()) {
            const Value& src = fields.at("source");
            if (std::find(headerSources_.begin(), headerSources_.end(), src) != headerSources_.end()) {
                std::string lang = fields.contains("language") ? fields.at("language").Plain() : std::string();
                if (lang.empty()) return;
            }
            if (auto c = fields.find("candidates"); c != fields.end() && c->second.kind == Value::Kind::list) {
                std::vector<Value> items(c->second.items.begin(), c->second.items.end());
                for (const auto& h : headerCandidates_) {
                    if (h != src && std::find(items.begin(), items.end(), h) == items.end()) items.push_back(h);
                }
                c->second = Value::List(std::move(items));
            }
        }
        // An http job's values, and a cmake.configure job's generator, are
        // checked where the task sets them, if it sets them through the
        // rule's params (DOWNLOAD-001, CMAKE-001).
        // The param of the rule a field is set from, by its short name, or
        // "" if none: the key into its use block's values (blockPos_,
        // sources_), and, as Address(run.def, key), into the task's.
        auto paramKey = [&](const std::string& field) -> std::string {
            auto p = fieldParam.find(field);
            return p == fieldParam.end() ? std::string() : p->second;
        };
        // For errors only, a param is named as the task writes it: by its
        // task-scope address (DSL-008), and if its use block sets it, by its
        // short name there followed by that address, which the errors name
        // (CXX-007, CXX-008, DOCKER-002); it is found where the use block
        // sets it, or else where the task does (failAt).
        auto paramOf = [&](const std::string& field) {
            std::string key = paramKey(field);
            if (key.empty()) return field;
            if (auto ps = sources_.find(key); ps != sources_.end() && !ps->second.block.empty()) {
                return std::format("{} ({})", key, Address(run.def, key));
            }
            return Address(run.def, key);
        };
        auto failAt = [&](const std::string& name, const std::string& message) {
            std::string at = file;
            Pos pos = fieldPos.contains(name) ? fieldPos.at(name) : s.pos;
            if (auto p = fieldParam.find(name); p != fieldParam.end()) {
                if (auto b = blockPos_.find(p->second); b != blockPos_.end()) {
                    at = b->second.first;
                    pos = b->second.second;
                } else if (auto v = values_.find(Address(run.def, p->second)); v != values_.end() && v->second.from_task) {
                    at = v->second.first_file;
                    pos = v->second.first;
                }
            }
            fail(at, pos, message);
        };
        if (kind == "http") {
            auto checked = download::Check(fields, t_.name, paramOf);
            if (auto* e = std::get_if<download::FieldError>(&checked)) {
                failAt(fields.contains(e->field) ? e->field : "headers", e->message);  // else the name of a header
            }
        }
        if (kind == "patch") {  // PATCH-001
            auto checked = patch::Check(fields, t_.name, paramOf);
            if (auto* e = std::get_if<patch::FieldError>(&checked)) failAt(e->field, e->message);
            // Each patch file of the workspace must exist; one of another
            // job's output is checked when the job runs.
            for (const auto& p : std::get<patch::Job>(checked).patches) {
                if (!p.producer.empty() || isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, p.text))) continue;
                failAt("patches", std::format("the task \"{}\": {} lists the patch file \"{}\", which doesn't exist", t_.name, paramOf("patches"), p.text));
            }
        }
        if (kind == "tree") {  // FILES-001
            // An error about an entry is found at the entry, where the use
            // block writes it, or else where the task sets files.
            auto failEntry = [&](const std::string& key, const std::string& message) {
                if (std::string param = paramKey("files"); !param.empty()) {
                    if (auto at = mapEntryAt(param, key)) fail(at->first, at->second, message);
                }
                failAt("files", message);
            };
            auto checked = files::CheckTree(fields, t_.name, paramOf);
            if (auto* e = std::get_if<files::FieldError>(&checked)) failEntry(e->key, e->message);
            // Each workspace source exists, inside the workspace and not
            // below its output directory; what the workspace sources place
            // doesn't conflict (FILES-001 rules 3 and 5). The sources of
            // jobs' outputs are checked when the job runs.
            std::vector<files::Item> placed;
            // A layout (DSL-039 rule 5): its workspace sources' files at
            // their places.
            if (const auto& layout = std::get<files::TreeJob>(checked).layout) {
                for (const auto& e : *layout) {
                    const Value& src = e.source;
                    if (!src.producer.empty()) continue;
                    const std::string shown = SourceText(e);
                    auto bad = [&](const std::string& why) {
                        failAt("files", std::format("the task \"{}\": {} places the source \"{}\", which {}", t_.name, paramOf("files"), shown, why));
                    };
                    if (src.text == ".jolt" || src.text.starts_with(".jolt/")) bad("lies below the output directory .jolt");
                    const std::string abs = inWorkspace(ctx_.workspace, src.text);
                    auto type = typeAt(ctx_.disk, abs);
                    if (!type) bad("doesn't exist");
                    std::vector<std::string> paths;
                    if (type->IsDir()) {
                        for (const auto& f : filesBelow(ctx_.disk, abs, true)) paths.push_back(src.text.empty() ? f : src.text + "/" + f);
                    } else {
                        paths.push_back(src.text);
                    }
                    for (const auto& path : paths) {
                        auto at = PlaceOf(e, path);
                        if (at.index() != 0) failAt("files", std::format("the task \"{}\": {}: {}", t_.name, paramOf("files"), std::get<1>(at)));
                        files::Item i;
                        i.path = std::get<0>(at);
                        i.key = shown;
                        if (!i.path.empty()) placed.push_back(std::move(i));
                    }
                }
                if (auto c = files::FindConflict(placed)) failAt("files", std::format("the task \"{}\": {}", t_.name, files::ConflictMessage(*c)));
            }
            for (const auto& e : std::get<files::TreeJob>(checked).entries) {
                const Value& src = e.source;
                if (!src.producer.empty()) continue;
                const std::string shown = src.text.empty() ? "." : src.text;
                auto bad = [&](const std::string& why) {
                    failEntry(e.dest, std::format("the task \"{}\": {} maps \"{}\" to the source \"{}\", which {}", t_.name, paramOf("files"), e.dest, shown, why));
                };
                if (src.text == ".jolt" || src.text.starts_with(".jolt/")) bad("lies below the output directory .jolt");
                const std::string abs = inWorkspace(ctx_.workspace, src.text);
                auto type = typeAt(ctx_.disk, abs);
                if (!type) {
                    bad("doesn't exist");
                    continue;
                }
                if (!type->IsDir()) {
                    if (e.dest == ".") bad("is a file: the destination \".\" places a directory's contents at the root of the tree");
                    files::Item i;
                    i.path = e.dest;
                    i.key = e.dest;
                    placed.push_back(std::move(i));
                    continue;
                }
                for (const auto& f : filesBelow(ctx_.disk, abs, true)) {
                    files::Item i;
                    i.path = e.dest == "." ? f : e.dest + "/" + f;
                    i.key = e.dest;
                    placed.push_back(std::move(i));
                }
            }
            if (auto c = files::FindConflict(placed)) {
                failEntry(c->second, std::format("the task \"{}\": {}", t_.name, files::ConflictMessage(*c)));
            }
        }
        if (kind == "archive") {  // FILES-002
            // name "" is the task's name, its default; set to "" by the
            // task, in its use block or in task scope, an error.
            if (std::string key = paramKey("name"); !key.empty()) {
                bool given = blockPos_.contains(key);
                if (auto v = values_.find(Address(run.def, key)); !given && v != values_.end()) given = v->second.from_task;
                if (auto n = fields.find("name"); given && n != fields.end() && n->second.IsPlainString() && n->second.Plain().empty()) {
                    failAt("name", std::format("the task \"{}\": {} \"\" is empty: it names the archive's file, without its extension; leave it out for "
                                               "the task's name",
                                               t_.name, paramOf("name")));
                }
            }
            auto checked = files::CheckArchive(fields, t_.name, paramOf);
            if (auto* e = std::get_if<files::FieldError>(&checked)) failAt(e->field, e->message);
            // A workspace dir must be a directory of the workspace, not
            // below its output directory; one of a job's output is checked
            // when the job runs.
            const Value& dir = std::get<files::ArchiveJob>(checked).dir;
            if (dir.producer.empty()) {
                const std::string shown = dir.text.empty() ? "." : dir.text;
                if (dir.text == ".jolt" || dir.text.starts_with(".jolt/")) {
                    failAt("dir", std::format("the task \"{}\": {} \"{}\" lies below the output directory .jolt", t_.name, paramOf("dir"), shown));
                }
                if (!isDirectory(ctx_.disk, inWorkspace(ctx_.workspace, dir.text))) {
                    failAt("dir", std::format("the task \"{}\": {} \"{}\" {}", t_.name, paramOf("dir"), shown,
                                              typeAt(ctx_.disk, inWorkspace(ctx_.workspace, dir.text)) ? "isn't a directory" : "doesn't exist"));
                }
            }
        }
        if (kind == "cxx.embed" || kind == "cxx.embed_header") embedChecks(fields, s, file, paramOf, kind == "cxx.embed");  // CXX-014
        if (kind == cmake::tmpl::Kind) templateChecks(fields, run.def, paramOf, failAt);  // CMAKE-004
        if (kind == cxx::config::Kind) configChecks(fields, paramKey, file, s.pos);  // CXX-020
        if (kind == "go.modules") {  // GO-003
            auto checked = golang::CheckModules(fields, t_.name, paramOf);
            if (auto* e = std::get_if<golang::FieldError>(&checked)) failAt(e->field, e->message);
        }
        if (kind == "sbom.license") {  // SBOM-001 rule 17
            auto checked = sbom::CheckLicense(fields, t_.name, paramOf);
            if (auto* e = std::get_if<sbom::FieldError>(&checked)) failAt(e->field, e->message);
        }
        if (kind == "rust.crates") {  // RUST-003
            auto checked = rust::CheckCrates(fields, t_.name, paramOf);
            if (auto* e = std::get_if<rust::FieldError>(&checked)) failAt(e->field, e->message);
        }
        if (kind == "git") {  // DOWNLOAD-002
            auto checked = git::Check(fields, t_.name, paramOf);
            if (auto* e = std::get_if<git::FieldError>(&checked)) failAt(e->field, e->message);
        }
        if (kind == "mkdocs.build") {  // DOCS-001 rule 8
            // A workspace config must exist and a workspace docs be a
            // directory; those of a job's output are checked when it runs.
            const Value& config = fields.at("config");
            if (config.producer.empty() && !isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, config.text))) {
                failAt("config", std::format("the task \"{}\": {} \"{}\" doesn't exist", t_.name, paramOf("config"), config.text));
            }
            const Value& docs = fields.at("docs");
            if (docs.producer.empty() && !isDirectory(ctx_.disk, inWorkspace(ctx_.workspace, docs.text))) {
                failAt("docs", std::format("the task \"{}\": {} \"{}\" isn't a directory", t_.name, paramOf("docs"), docs.text.empty() ? "." : docs.text));
            }
        }
        if (kind == "doxygen") {  // DOCS-002
            // Whether the use block grants dot, whose DOT_PATH Jolt sets
            // (rule 3).
            const bool dot = std::find(run.granted.begin(), run.granted.end(), "dot") != run.granted.end() ||
                             std::find(run.hosts.begin(), run.hosts.end(), "dot") != run.hosts.end();
            fields[docs::DotField] = Value::Bool(dot);
            // A key of overrides is found where the use block writes it
            // (rule 4).
            if (auto e = docs::CheckDoxygen(fields, t_.name, paramOf)) {
                if (std::string param = paramKey(e->field); !param.empty() && !e->key.empty()) {
                    if (auto at = mapEntryAt(param, e->key)) fail(at->first, at->second, e->message);
                }
                failAt(e->field, e->message);
            }
            if (const Value& in = fields.at("inputs"); in.kind == Value::Kind::list && in.items.empty()) {
                failAt("inputs", std::format("the task \"{}\": {} is empty: it lists the files doxygen documents, as glob(\"include/**/*.hpp\")", t_.name,
                                             paramOf("inputs")));
            }
            const Value& doxyfile = fields.at("doxyfile");
            if (doxyfile.producer.empty() && !isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, doxyfile.text))) {
                failAt("doxyfile", std::format("the task \"{}\": {} \"{}\" doesn't exist", t_.name, paramOf("doxyfile"), doxyfile.text));
            }
        }
        if (auto e = cmake::native::Check(kind, fields, t_.name, paramOf)) failAt(e->field, e->message);
        if (auto e = cmake::testrun::Check(kind, fields, t_.name, paramOf)) failAt(e->field, e->message);  // CMAKE-003, MESON-003
        if (auto e = cxx::googletest::Check(kind, fields, paramOf)) failAt(e->field, e->message);  // CXX-007, CXX-008
        if (kind == "cxx.resource") {  // CXX-017 rules 2 and 7
            // Each field comes from the rule's param of the same name (a
            // resource script is the loop's file of the param resources),
            // which the error names where the task sets it.
            auto param = [](const std::string& field) { return field == "source" ? std::string("resources") : field; };
            auto named = [&](const std::string& field) { return Address(run.def, param(field)); };
            if (auto e = cxx::CheckResource(fields, t_.name, config_->attrs.at("os").Plain(), config_->name, named)) {
                const std::string p = param(e->field);
                if (auto b = blockPos_.find(p); b != blockPos_.end()) fail(b->second.first, b->second.second, e->message);
                if (auto v = values_.find(Address(run.def, p)); v != values_.end() && v->second.from_task) {
                    fail(v->second.first_file, v->second.first, e->message);
                }
                failAt(e->field, e->message);
            }
        }
        std::vector<std::pair<std::string, oci::Plan>> buildPlans;
        if (kind == "oci.build") {  // DOCKER-001
            // Whether the task set the param of tags, in its use block or
            // in task scope (DSL-008), so that [] is an error, not the
            // default tag.
            bool tagsGiven = false;
            if (std::string key = paramKey("tags"); !key.empty()) {
                if (blockPos_.contains(key)) {
                    tagsGiven = true;
                } else if (auto v = values_.find(Address(run.def, key)); v != values_.end()) {
                    tagsGiven = v->second.from_task;
                }
            }
            // platforms (DOCKER-006): not with platform, nor with extract.
            if (auto pl = fields.find("platforms"); pl != fields.end() && !pl->second.items.empty()) {
                bool platformGiven = false;
                if (std::string key = paramKey("platform"); !key.empty()) {
                    if (blockPos_.contains(key)) {
                        platformGiven = true;
                    } else if (auto v = values_.find(Address(run.def, key)); v != values_.end()) {
                        platformGiven = v->second.from_task;
                    }
                }
                if (platformGiven) {
                    failAt("platforms", std::format("the task \"{}\" sets both {} and {}: an image index is built for the platforms, so set only {}", t_.name,
                                                    paramOf("platform"), paramOf("platforms"), paramOf("platforms")));
                }
                if (auto ex = fields.find("extract"); ex != fields.end() && ex->second.b) {
                    failAt("extract", std::format("the task \"{}\" sets {} with {}: an image index has no single root file system", t_.name, paramOf("extract"),
                                                  paramOf("platforms")));
                }
            }
            buildPlans = buildChecks(fields, fieldPos, failAt, paramOf, tagsGiven, s.pos, file);
        }
        if (kind == "oci.pull") {  // DOCKER-002
            // platforms, not with platform (DOCKER-002 rule 1).
            if (auto pl = fields.find("platforms"); pl != fields.end() && !pl->second.items.empty()) {
                std::string key = paramKey("platform");
                auto v = key.empty() ? values_.end() : values_.find(Address(run.def, key));
                if (!key.empty() && (blockPos_.contains(key) || (v != values_.end() && v->second.from_task))) {
                    failAt("platforms", std::format("the task \"{}\" sets both {} and {}: the images of the platforms are pulled, so set only {}", t_.name,
                                                    paramOf("platform"), paramOf("platforms"), paramOf("platforms")));
                }
            }
            auto checked = oci::CheckPull(fields, t_.name, config_->attrs.at("os").Plain() + "/" + config_->attrs.at("arch").Plain(), paramOf);
            if (auto* e = std::get_if<oci::FieldError>(&checked)) failAt(e->field, e->message);
            // Its platform as the configuration resolves it, in the job's own
            // fields, as oci.build's (DIST-001).
            fields["platform"] = Value::String(std::get<oci::PullJob>(checked).platform);
        }
        if (kind == "oci.push") {  // DOCKER-003
            auto checked = oci::CheckPush(fields, t_.name, paramOf);
            if (auto* e = std::get_if<oci::FieldError>(&checked)) failAt(e->field, e->message);
        }
        if (publish::IsRelease(kind)) {  // PUBLISH-001
            auto checked = publish::CheckRelease(fields, t_.name, paramOf);
            if (auto* e = std::get_if<publish::FieldError>(&checked)) failAt(e->field, e->message);
            // The param secret is the grant of caps.secret.<secret> (rule 8).
            const std::string& secret = std::get<publish::ReleaseJob>(checked).secret;
            if (std::find(run.caps.begin(), run.caps.end(), "secret." + secret) == run.caps.end()) run.caps.push_back("secret." + secret);
        } else if (publish::IsPrimitive(kind)) {  // PUBLISH-001
            auto checked = publish::Check(fields, t_.name, paramOf);
            if (auto* e = std::get_if<publish::FieldError>(&checked)) failAt(fields.contains(e->field) ? e->field : "headers", e->message);
            // The param secret is the grant of caps.secret.<secret>, without
            // a use caps line (rule 8).
            if (const std::string& secret = std::get<publish::PutJob>(checked).secret; !secret.empty()) {
                if (std::find(run.caps.begin(), run.caps.end(), "secret." + secret) == run.caps.end()) run.caps.push_back("secret." + secret);
            }
        }

        // The go toolchain the Go rules need, and the C/C++ one of cgo
        // (GO-001, GO-002).
        if (golang::RunsGo(kind)) {
            if (!config_->GoToolchain()) {
                fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                     std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no go toolchain; name one in its toolchain, as "
                                 "toolchain = [\"gcc\", \"go\"]",
                                 t_.name, run.def.name, config_->name));
            }
            // The race detector needs cgo, so a C/C++ toolchain, and a
            // platform it supports (GO-001 rule 7, GO-002 rule 3).
            if (auto it = fields.find("race"); it != fields.end() && it->second.b) {
                if (!config_->CxxToolchain()) {
                    failAt("race", std::format("the task \"{}\" sets {} for rule.{}, which needs cgo, but the configuration \"{}\" names no C/C++ "
                                               "toolchain",
                                               t_.name, paramOf("race"), run.def.name, config_->name));
                }
                const std::string os = config_->attrs.at("os").Plain(), arch = config_->attrs.at("arch").Plain();
                if (!golang::RaceSupported(os, arch)) {
                    failAt("race", std::format("the task \"{}\" sets {} for rule.{}, but Go's race detector doesn't support the os \"{}\" and arch "
                                               "\"{}\" of the configuration \"{}\"; it supports linux/amd64, linux/arm64, macos/amd64, macos/arm64 "
                                               "and windows/amd64",
                                               t_.name, paramOf("race"), run.def.name, os, arch, config_->name));
                }
            }
            if (auto it = fields.find("cgo"); it != fields.end() && it->second.b && !config_->CxxToolchain()) {
                failAt("cgo", std::format("the task \"{}\" sets {} for rule.{}, but the configuration \"{}\" names no C/C++ toolchain", t_.name,
                                          paramOf("cgo"), run.def.name, config_->name));
            }
        }
        if (auto e = golang::Check(kind, fields, paramOf)) failAt(e->field, e->message);  // GO-002
        // The rust toolchain the Rust rules need, and the C/C++ one of cc
        // (RUST-001, RUST-002).
        if (rust::IsPrimitive(kind) && kind != "rust.report") {
            if (!config_->RustToolchain()) {
                fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                     std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no rust toolchain; name one in its toolchain, as "
                                 "toolchain = [\"gcc\", \"rust\"]",
                                 t_.name, run.def.name, config_->name));
            }
            if (auto it = fields.find("cc"); it != fields.end() && it->second.b && !config_->CxxToolchain()) {
                failAt("cc", std::format("the task \"{}\" sets {} for rule.{}, but the configuration \"{}\" names no C/C++ toolchain", t_.name,
                                         paramOf("cc"), run.def.name, config_->name));
            }
        }
        // The zig toolchain the Zig rules need (ZIG-001 rule 9, ZIG-002
        // rule 6).
        if (zig::IsPrimitive(kind) && !config_->ZigToolchain()) {
            fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                 std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no zig toolchain; name one in its toolchain, as "
                             "toolchain = [\"gcc\", \"zig\"]",
                             t_.name, run.def.name, config_->name));
        }
        // The dotnet toolchain the .NET rules need (DOTNET-003 rule 9).
        if (dotnet::IsPrimitive(kind) && !config_->DotnetToolchain()) {
            fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                 std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no dotnet toolchain; name one in its toolchain, as "
                             "toolchain = [\"gcc\", \"dotnet\"]",
                             t_.name, run.def.name, config_->name));
        }
        // The node toolchain the npm rules need (NODE-001 rule 10).
        if (node::IsPrimitive(kind) && !config_->NodeToolchain()) {
            fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                 std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no node toolchain; name one in its toolchain, as "
                             "toolchain = [\"gcc\", \"node\"]",
                             t_.name, run.def.name, config_->name));
        }
        // The java toolchain the Java rules need (JAVA-003 rule 7, JAVA-004
        // rule 7), and the jars of its lock that a job's class path holds
        // (JAVA-003 rules 3, 4 and 8).
        if (java::IsPrimitive(kind) && kind != "java.report") {
            const Toolchain* jt = config_->JavaToolchain();
            if (!jt) {
                fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos,
                     std::format("the task \"{}\" uses rule.{}, but the configuration \"{}\" names no java toolchain; name one in its toolchain, as "
                                 "toolchain = [\"gcc\", \"java\"]",
                                 t_.name, run.def.name, config_->name));
            }
            auto strings = [&](const std::string& name) {
                std::vector<std::string> out;
                if (auto it = fields.find(name); it != fields.end()) {
                    if (it->second.kind == Value::Kind::list) {
                        for (const auto& v : it->second.items) out.push_back(v.Plain());
                    } else if (!it->second.IsNone()) {
                        out.push_back(it->second.Plain());
                    }
                }
                return out;
            };
            const bool test = kind == "java.list" || kind == "java.test" || (kind == "java.compile" && fields.contains("test") && fields.at("test").b);
            const java::Lock* lock = nullptr;
            if (jt && !jt->lock.empty()) {
                const auto& checked = javaLock(*jt);
                if (auto* e = std::get_if<std::string>(&checked)) fail(use_ ? t_.file : file, use_ ? use_->stmt->pos : s.pos, *e);
                lock = &std::get<java::Lock>(checked);
            }
            auto cp = java::ResolveClassPath(lock, jt ? jt->name : std::string(), t_.name, strings("maven"), kind == "java.compile" ? strings("processors") : std::vector<std::string>{},
                                             strings("dep_maven"), test, kind == "java.compile");
            if (auto* e = std::get_if<std::string>(&cp)) {
                // An entry of maven or processors is reported where the
                // task sets it.
                const std::string param = std::get<std::string>(cp).find("java.processors") != std::string::npos ? "processors" : "maven";
                failAt(fields.contains(param) ? param : "sources", *e);
            }
            const auto& path = std::get<java::ClassPath>(cp);
            auto list = [](const std::vector<std::string>& items) {
                std::vector<Value> out;
                for (const auto& i : items) out.push_back(Value::String(i));
                return Value::List(std::move(out));
            };
            fields[java::MavenJarsField] = list(path.maven_jars);
            if (kind == "java.compile") fields[java::ProcessorJarsField] = list(path.processor_jars);
            if (kind == "java.list" || kind == "java.test") fields["console"] = Value::String(path.console_jar);
            // The Maven artifacts it exports, by their lock keys (rule 3).
            if (kind == "java.compile") fields["maven"] = list(path.maven_keys);
        }
        if (protobuf::IsPrimitive(kind)) {  // PROTO-001, PROTO-002
            if (auto e = protobuf::Check(fields, t_.name, fileDir(t_.file), paramOf)) failAt(e->field, e->message);
        }
        if (flatbuffers::IsPrimitive(kind)) {  // FLATBUF-001
            auto read = [this](const std::string& p) -> std::optional<std::string> { return readFile(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
            if (auto e = flatbuffers::Check(fields, t_.name, fileDir(t_.file), paramOf, read)) failAt(e->field, e->message);
        }
        // The Kubernetes rules (K8S-001 to K8S-006): their errors are found
        // where the task sets the param, or else at the use line.
        auto failK8s = [&](const std::string& field, const std::string& message) {
            if (auto p = fieldParam.find(field); p != fieldParam.end()) {
                auto v = values_.find(Address(run.def, p->second));
                if (blockPos_.contains(p->second) || (v != values_.end() && v->second.from_task)) failAt(field, message);
            }
            if (use_) fail(use_->file, use_->stmt->pos, message);
            failAt(field, message);
        };
        if (k8s::IsPrimitive(kind)) {
            if (kind == "k8s.images") fields[k8s::ImagesField] = k8sImages();  // K8S-004 rule 2
            k8s::Workspace w;
            w.is_file = [this](const std::string& p) { return isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
            w.is_dir = [this](const std::string& p) { return isDirectory(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
            w.entries = [this](const std::string& p) {
                std::vector<std::string> out;
                for (const auto& f : filesBelow(ctx_.disk, inWorkspace(ctx_.workspace, p), false)) {
                    if (f.find('/') == std::string::npos) out.push_back(f);
                }
                return out;
            };
            if (auto e = k8s::Check(kind, fields, t_.name, paramOf, w)) failK8s(e->field, e->message);
        }

        cxx::Context ctx;
        if (auto tc = config_->attrs.find("toolchain"); tc != config_->attrs.end()) ctx.toolchain = tc->second.Plain();
        ctx.target_os = config_->attrs.at("os").Plain();
        ctx.target_arch = config_->attrs.at("arch").Plain();
        ctx.exec_os = config_->exec_os;
        ctx.exec_arch = config_->exec_arch;
        ctx.task_name = t_.name;
        ctx.sysroot = ctx_.toolchain_sysroot;
        ctx.toolchain_incpaths = ctx_.toolchain_incpaths;
        ctx.toolchain_libpaths = ctx_.toolchain_libpaths;
        ctx.task_dir = fileDir(t_.file);
        ctx.workspace_dir = ctx_.workspace_dir;  // CXX-010
        auto addHeaders = [](std::vector<Value>& to, const Value* v) {
            if (!v || v->kind != Value::Kind::list) return;
            for (const auto& h : v->items) {
                if (h.kind == Value::Kind::path) to.push_back(h);
            }
        };
        // The task's headers list (IDENT-002): the param headers of the rule
        // that declares the compile, cxx.headers for the builtin C/C++ rules
        // (CXX-002, DSL-008), and so for a workspace rule over the primitives.
        // The compiles of a task share the list (each is declared with the
        // same headers and dependencies), so it is made once.
        std::vector<Value> ownHeaders;
        addHeaders(ownHeaders, scope.Find("headers"));
        if (!candidates_ || candidates_->first != ownHeaders) {
            // Its own, then the dependencies': theirs are lists of paths,
            // which the list of candidates holds as they are, neither
            // copied nor, if they are in runs, made (dsl::JoinLater). A task
            // without headers of its own, as a program or a test usually
            // is, has the list its dependencies gave it.
            const auto paths = [](const CowVector<Value>& items) {
                bool all = true;
                ForEachRun(items, [&](std::span<const Value> run) {
                    for (const Value& h : run) all = all && h.kind == Value::Kind::path;
                });
                return all;
            };
            std::vector<CowVector<Value>> lists;
            if (!ownHeaders.empty()) lists.emplace_back(ownHeaders);
            for (const auto& [art, fieldsOf] : deps_.entries) {
                if (art != "headers") continue;
                for (const auto& [name, v] : fieldsOf.entries) {
                    if (name != "files" || v.kind != Value::Kind::list || v.items.empty()) continue;
                    if (paths(v.items)) {
                        lists.push_back(v.items);
                        continue;
                    }
                    std::vector<Value> only;
                    addHeaders(only, &v);
                    lists.emplace_back(std::move(only));
                }
            }
            candidates_.emplace(std::move(ownHeaders), cxx::CandidateHeaders(JoinLater(lists)));
            if (!candidates_->second.empty()) out_.candidate_lists.push_back(candidates_->second.List());
        }
        ctx.candidate_headers = candidates_->second;
        ctx.object_language = [this](const Value& o) -> std::optional<std::string> {
            for (const auto& j : out_.jobs) {
                if (j.id == o.producer && !j.language.empty()) return j.language;
            }
            return std::nullopt;
        };
        ctx.config_name = config_->name;
        if (const Toolchain* r = config_->RustToolchain()) ctx.rust_target = r->target;  // RUST-001
        if (const Toolchain* z = config_->ZigToolchain()) ctx.zig_target = z->target;    // ZIG-001
        ctx.has_cxx_toolchain = config_->CxxToolchain() != nullptr;
        if (const Toolchain* c = config_->CxxToolchain(); c && !c->task.empty()) ctx.cxx_task_toolchain = c->name;  // ZIG-001 rule 5
        ctx.read_file = [this](const std::string& p) -> std::optional<std::string> { return readFile(ctx_.disk, inWorkspace(ctx_.workspace, p)); };
        // The direct dependency whose bin artifact's program a path is
        // (CXX-007): found among the artifacts of the task's direct
        // dependencies, or by the task instance that produces it.
        ctx.program_task = [this](const Value& p) -> std::optional<std::string> {
            // A program a job of the task itself links, read as the result
            // of an earlier use line (CXX-007).
            if (!p.producer.empty() && std::any_of(out_.jobs.begin(), out_.jobs.end(), [&](const DeclaredJob& j) { return j.id == p.producer; })) {
                return t_.name;
            }
            if (ctx_.direct) {
                for (const auto& [task, arts] : ctx_.direct->artifacts) {
                    for (const auto& [art, fieldsOf] : arts.entries) {
                        if (art != "bin") continue;
                        for (const auto& [name, v] : fieldsOf.entries) {
                            if (name != "program") continue;
                            if (v == p || std::find(v.items.begin(), v.items.end(), p) != v.items.end()) return task;
                        }
                    }
                }
                return std::nullopt;
            }
            // Its job ids are <instance>/<rule>#<n>, and an instance is
            // <task>[:<param>=<value>[,<param>=<value>...]]@<config>.
            if (p.producer.empty()) return std::nullopt;
            std::string inst = p.producer.substr(0, p.producer.rfind('/'));
            return inst.substr(0, inst.find_first_of(":@"));
        };
        // The files below a workspace directory, as glob("<dir>/**") finds
        // them, without the output directory .jolt (CMAKE-001).
        // With links, the symbolic links too, by their own paths (DOCKER-001,
        // CACHE-004).
        auto below = [this](const std::string& dir, bool links) {
            std::string base = dir.empty() || dir == "." ? ctx_.workspace : inWorkspace(ctx_.workspace, dir);
            // The paths are relative to the workspace through the real
            // directories, with the links in the way to base resolved (a
            // link below base is listed by its own path).
            std::string prefix = dir.empty() ? "." : filepath::Clean(dir).str();
            auto real = [this](const std::string& p) -> std::pair<std::string, bool> {
                auto r = realPathNow(p);
                if (ctx_.disk) ctx_.disk->Add(DiskRead::Kind::real, p, realAnswer(r));
                return r;
            };
            auto [realWs, wsOk] = real(ctx_.workspace);
            auto [realBase, baseOk] = real(base);
            if (wsOk && baseOk) {
                if (auto [rel, err] = filepath::Rel(realWs, realBase); !err) prefix = rel.str();
            }
            std::vector<std::string> out;
            for (const auto& f : filesBelow(ctx_.disk, base, links)) out.push_back(filepath::Join(prefix, f).str());
            std::sort(out.begin(), out.end());
            return out;
        };
        ctx.files_below = [below](const std::string& dir) { return below(dir, false); };
        ctx.entries_below = [below](const std::string& dir) { return below(dir, true); };
        // The sanitizers a program was built with, which its bin artifact
        // records (CXX-011 rule 5): of the direct dependency whose bin
        // artifact's program it is, or of the task's own bin artifact for
        // a program a job of the task links.
        auto programSanitizers = [this](const Value& p) -> std::optional<Value> {
            auto inBin = [&](const auto& fieldsOf) -> std::optional<Value> {
                bool is = false;
                std::optional<Value> sanitizers;
                for (const auto& [name, v] : fieldsOf) {
                    if (name == "program") is = v == p || std::find(v.items.begin(), v.items.end(), p) != v.items.end();
                    if (name == "sanitizers") sanitizers = v;
                }
                return is ? sanitizers : std::nullopt;
            };
            if (!p.producer.empty() && std::any_of(out_.jobs.begin(), out_.jobs.end(), [&](const DeclaredJob& j) { return j.id == p.producer; })) {
                auto bin = out_.exports.find("bin");
                if (bin == out_.exports.end()) return std::nullopt;
                auto it = bin->second.find("sanitizers");
                return it == bin->second.end() ? std::nullopt : std::optional<Value>(it->second);
            }
            if (!ctx_.direct) return std::nullopt;
            for (const auto& [task, arts] : ctx_.direct->artifacts) {
                for (const auto& [art, fieldsOf] : arts.entries) {
                    if (art != "bin") continue;
                    if (auto s = inBin(fieldsOf.entries)) return s;
                }
            }
            return std::nullopt;
        };
        auto declare = [&](cxx::FieldValues fields, const std::string& jobKind) -> std::string {
            if (jobKind == "googletest.run" || jobKind == "googletest.list") {
                if (auto it = fields.find("program"); it != fields.end()) {
                    if (auto sanitizers = programSanitizers(it->second); sanitizers && !sanitizers->items.empty()) fields["sanitizers"] = *sanitizers;
                }
            }
            auto cmd = cxx::Translate(jobKind, fields, ctx);
            if (auto* e = std::get_if<std::string>(&cmd)) fail(file, s.pos, *e);
            auto& c = std::get<cxx::Command>(cmd);
            for (const auto& o : c.outputs) {
                auto norm = ResolvePath("", o);
                if (!norm || norm->empty()) fail(file, s.pos, std::format("the output \"{}\" must stay inside the job's ${{out}}", o));
            }

            DeclaredJob j;
            j.kind = jobKind;
            j.rule = run.def.name;
            j.file = file;
            j.pos = s.pos;
            j.id = jobId(run);
            j.tools = run.tools;
            j.hosts = run.hosts;
            // The host programs the primitive runs, as cmake (CMAKE-001,
            // DSL-015), then those the task's use block grants (DSL-015).
            for (const auto& h : c.hosts) {
                auto hostDef = hosts_(h);
                // rule.autotools's utilities, if the workspace doesn't
                // define them (AUTOTOOLS-001 rule 14).
                if (!hostDef && autotools::IsPrimitive(kind)) hostDef = autotools::FallbackHost(h);
                if (!hostDef) fail(file, s.pos, std::format("{} needs the host program \"host.{}\", which isn't defined", kind, h));
                hostDirs(*hostDef);
                if (std::find(j.hosts.begin(), j.hosts.end(), h) == j.hosts.end()) j.hosts.push_back(h);
            }
            for (const auto& h : run.granted) {
                if (std::find(j.hosts.begin(), j.hosts.end(), h) == j.hosts.end()) j.hosts.push_back(h);
            }
            j.system_programs = std::move(c.system_programs);
            j.steps = std::move(c.steps);
            j.files = std::move(c.files);
            j.inputs = std::move(c.inputs);
            j.outputs = std::move(c.outputs);
            j.run = std::move(c.run);
            j.candidates = std::move(c.candidates);  // GO-001, GO-002
            j.depfile = std::move(c.depfile);
            j.fields = std::move(fields);
            j.language = c.language;
            j.keep_going = keepGoing;
            j.after_failure = afterFailure;
            checkAfterFailure(j, s, file);  // ENGINE-018 rule 7
            toolParamsUsed(j, run);
            // A cxx.pch job waits for a compile that uses it (CXX-016 rule
            // 4): one per language.
            if (jobKind == "cxx.pch") {
                std::string language = j.language;
                pendingPch_.insert_or_assign(language, PendingPch{std::move(j), pendingResources_, {}});
                pendingResources_.reset();
                return std::string();
            }
            // One npm.packages and one npm.install job per dir of a task,
            // whichever of the npm rules declare them (NODE-001 rules 3 and
            // 7): a later rule's identical job is the earlier one.
            if (jobKind == "npm.packages" || jobKind == "npm.install") {
                for (std::size_t k = 0; k < out_.jobs.size(); ++k) {
                    const DeclaredJob& o = out_.jobs[k];
                    if (o.kind == j.kind && o.fields == j.fields && o.inputs == j.inputs && o.outputs == j.outputs) {
                        pendingResources_.reset();
                        run.jobs.push_back(k);
                        return o.id;
                    }
                }
            }
            if (pendingResources_) jobResources_[out_.jobs.size()] = *std::exchange(pendingResources_, std::nullopt);
            run.jobs.push_back(out_.jobs.size());
            intern(j);
            out_.jobs.push_back(std::move(j));
            return out_.jobs.back().id;
        };
        // A compile whose per-file values are the task's uses the
        // precompiled header of its language (CXX-016 rule 5).
        if (kind == "cxx.compile") {
            auto header = fields.find("pch");
            auto use = fields.find("pch_use");
            if (header != fields.end() && header->second.kind == Value::Kind::path && use != fields.end() && use->second.b) {
                const Value& src = fields.at("source");
                std::string lang = fields.contains("language") ? fields.at("language").Plain() : std::string();
                if (lang.empty()) lang = cxx::LanguageOf(src.text).value_or("");
                if (auto pre = usePch(lang, header->second, run)) fields[cxx::PrecompiledField] = *pre;
            }
        }
        // A workspace chart's dependencies, staged in the job's copy of the
        // chart: those of its jolt.helm.lock by helm.pull jobs, and file://
        // charts of the workspace (K8S-005 rule 8).
        if (kind == "helm.template" && fields.at("chart").producer.empty()) {
            std::vector<std::pair<std::string, Value>> staged, stagedDirs;
            std::set<std::string> visited;
            std::function<void(const std::string&, const std::string&)> stage = [&](const std::string& dir, const std::string& prefix) {
                if (!visited.insert(dir + "\x1f" + prefix).second) return;
                const std::string shown = dir.empty() ? std::string(".") : dir;
                auto text = readFile(ctx_.disk, inWorkspace(ctx_.workspace, dir.empty() ? std::string("Chart.yaml") : dir + "/Chart.yaml"));
                if (!text) failK8s("chart", std::format("the task \"{}\": the chart {} has no Chart.yaml", t_.name, shown));
                auto parsed = k8s::ParseChart(*text);
                if (auto* e = std::get_if<std::string>(&parsed)) failK8s("chart", std::format("the task \"{}\": {}/Chart.yaml: {}", t_.name, shown, *e));
                const k8s::Chart& chart = std::get<k8s::Chart>(parsed);
                std::vector<std::string> vendored;
                const std::string charts = dir.empty() ? std::string("charts") : dir + "/charts";
                if (isDirectory(ctx_.disk, inWorkspace(ctx_.workspace, charts))) {
                    for (const auto& f : filesBelow(ctx_.disk, inWorkspace(ctx_.workspace, charts), false)) vendored.push_back(f.substr(0, f.find('/')));
                }
                std::optional<k8s::Lock> lock;
                const std::string lockFile = (dir.empty() ? std::string() : dir + "/") + k8s::LockFileName;
                auto needLock = [&]() -> const k8s::Lock& {
                    if (lock) return *lock;
                    const std::string run = std::format("run jolt generate helm.lock {}", shown);
                    auto lt = readFile(ctx_.disk, inWorkspace(ctx_.workspace, lockFile));
                    if (!lt) {
                        failK8s("chart", std::format("the task \"{}\": the chart {} lists dependencies, and its lock file {} doesn't exist: {}", t_.name,
                                                     shown, lockFile, run));
                    }
                    auto pl = k8s::ParseLock(*lt);
                    if (auto* e = std::get_if<k8s::LockError>(&pl)) {
                        failK8s("chart", std::format("the task \"{}\": the chart {}: its lock file {} {}: {}: {}", t_.name, shown, lockFile,
                                                     e->line > 0 ? std::format("line {}", e->line) : std::format("field {}", e->field), e->message, run));
                    }
                    lock = std::get<k8s::Lock>(std::move(pl));
                    if (lock->input_hash != chart.input_hash) {
                        failK8s("chart", std::format("the task \"{}\": the chart {}: its lock file {} is stale: the dependencies of its Chart.yaml "
                                                     "changed since it was written: {}",
                                                     t_.name, shown, lockFile, run));
                    }
                    return *lock;
                };
                for (const auto& d : chart.dependencies) {
                    // Vendored in the chart's own charts/ (rule 8).
                    if (std::any_of(vendored.begin(), vendored.end(), [&](const std::string& v) {
                            return v == d.name || v == d.name + "-" + d.version + ".tgz";
                        })) {
                        continue;
                    }
                    if (d.repository.starts_with("file://")) {
                        const std::string rel = d.repository.substr(7);
                        std::string at = filepath::Clean(dir.empty() ? rel : dir + "/" + rel).str();
                        if (at == ".") at.clear();
                        if (!isRegularFile(ctx_.disk, inWorkspace(ctx_.workspace, at.empty() ? std::string("Chart.yaml") : at + "/Chart.yaml"))) {
                            failK8s("chart", std::format("the task \"{}\": the chart {}: the dependency \"{}\" names {}, which isn't a chart directory "
                                                         "of the workspace",
                                                         t_.name, shown, d.Key(), d.repository));
                        }
                        std::vector<Value> files;
                        for (const auto& f : filesBelow(ctx_.disk, inWorkspace(ctx_.workspace, at), false)) files.push_back(Value::Path(at.empty() ? f : at + "/" + f));
                        staged.emplace_back(prefix + "charts/" + d.name + "/", Value::List(std::move(files)));
                        stagedDirs.emplace_back(prefix + "charts/" + d.name + "/", Value::String(at));
                        stage(at, prefix + "charts/" + d.name + "/");
                        continue;
                    }
                    const k8s::Lock& l = needLock();
                    auto e = l.dependencies.find(d.Key());
                    if (e == l.dependencies.end()) {
                        failK8s("chart", std::format("the task \"{}\": the chart {}: its lock file {} is stale: it has no entry \"{}\": run jolt "
                                                     "generate helm.lock {}",
                                                     t_.name, shown, lockFile, d.Key(), shown));
                    }
                    const std::string id = declare(k8s::PullFields(e->second.chart, e->second.version, e->second.digest), "helm.pull");
                    staged.emplace_back(prefix + "charts/" + d.name + "-" + e->second.version + ".tgz", Value::Generated(id, out_.jobs.back().outputs.front()));
                }
            };
            stage(fields.at("chart").text, "");
            if (!staged.empty()) fields[k8s::StagedField] = Value::Map(std::move(staged));
            if (!stagedDirs.empty()) fields[k8s::StagedDirsField] = Value::Map(std::move(stagedDirs));
        }
        // rule.lint's files in batches, one lint.run job each; a task's lint
        // and report artifacts come from one use line (LINT-001 rules 2
        // and 11).
        if (kind == "lint.run") {
            if (auto e = lint::Check(fields, t_.name, paramOf)) failAt(e->field, e->message);
            if (use_) {
                const std::pair<std::string, Pos> here{use_->file, use_->stmt->pos};
                if (lintUse_ && (lintUse_->first != here.first || lintUse_->second.line != here.second.line || lintUse_->second.col != here.second.col)) {
                    fail(here.first, here.second,
                         std::format("the task \"{}\" uses rule.lint twice, at {} line {} and {} line {}: its lint and report artifacts come from "
                                     "one use line; run another tool over the files in a task of its own",
                                     t_.name, lintUse_->first, lintUse_->second.line, here.first, here.second.line));
                }
                lintUse_ = here;
            }
            const Value& files = fields.at("files");
            const std::int64_t n = fields.contains("batch") && fields.at("batch").kind == Value::Kind::integer ? fields.at("batch").i : 1;
            const std::vector<Value> all(files.items.begin(), files.items.end());
            for (auto& batch : lint::Batches(all, static_cast<std::size_t>(n))) {
                cxx::FieldValues f = fields;
                f["files"] = Value::List(std::move(batch));
                declare(std::move(f), kind);
            }
            return;
        }
        if (buildPlans.empty()) {
            declare(std::move(fields), kind);
            return;
        }
        // One oci.build job per stage the target needs, each reading the
        // results of the stages it names (DOCKER-001); before it, one
        // oci.run job per RUN step of the stage, each reading the layers of
        // the steps before it, whose layers the stage's job reads
        // (DOCKER-004). With platforms, these jobs for each platform, named
        // with it, and a job that assembles their images into an index
        // (DOCKER-006).
        const bool multi = !buildPlans.front().first.empty();
        std::vector<std::pair<std::string, Value>> images;
        std::set<std::string> secretsSeen;
        for (const auto& [platform, plan] : buildPlans) {
            std::map<std::size_t, Value> results;
            for (std::size_t k : plan.built) {
                cxx::FieldValues f = fields;
                if (multi) {
                    f["platform"] = Value::String(platform);
                    f["platform_label"] = Value::String(platform);
                    if (k == plan.target) f["index_member"] = Value::Bool(true);
                }
                f["stage"] = Value::Int(static_cast<std::int64_t>(k));
                f["stage_label"] = Value::String(oci::StageLabel(plan, k));
                std::vector<std::pair<std::string, Value>> inputs;
                for (std::size_t d : plan.stage_deps.at(k)) inputs.emplace_back(std::to_string(d), results.at(d));
                f["stage_inputs"] = Value::Map(std::move(inputs));
                std::vector<std::pair<std::string, Value>> layers;
                for (const auto& r : plan.runs) {
                    if (r.stage != k) continue;
                    cxx::FieldValues rf = f;
                    rf["run"] = Value::Int(static_cast<std::int64_t>(r.index));
                    rf["run_line"] = Value::Int(r.line);
                    rf["run_layers"] = Value::Map(layers);
                    // Where it runs: its stage's platform (DOCKER-004 rule 11,
                    // DOCKER-006).
                    rf["stage_platform"] = Value::String(plan.stages[k].platform);
                    std::string id = declare(std::move(rf), "oci.run");
                    layers.emplace_back(std::to_string(r.index), Value::Generated(id, out_.jobs.back().outputs.front()));
                    for (const auto& secret : r.secrets) {
                        if (secretsSeen.insert(std::format("{}:{}", secret, r.line)).second) secretUses_.push_back(SecretUse{secret, dockerfile_, dockerfileText_, r.line});
                    }
                }
                f["run_layers"] = Value::Map(std::move(layers));
                std::string id = declare(std::move(f), kind);
                if (k != plan.target) results.emplace(k, Value::Generated(id, out_.jobs.back().outputs.front()));
                else if (multi) images.emplace_back(platform, Value::Generated(id, out_.jobs.back().outputs.front()));
            }
        }
        if (multi) {
            cxx::FieldValues f = fields;
            f["index"] = Value::Map(std::move(images));
            f["stage_label"] = Value::String("index");
            declare(std::move(f), kind);
        }
    }

    // A RUN step's secret mount, which the task must grant to
    // rule.oci.build as caps.secret.<id> (DOCKER-004 rule 7).
    struct SecretUse {
        std::string id;
        std::string file;  // the Dockerfile, or the task's file if given as text
        bool text = false;
        int line = 0;
    };
    std::vector<SecretUse> secretUses_;
    std::string dockerfile_;
    // The use line of rule.lint that declared the task's lint.run jobs
    // (LINT-001 rule 11).
    std::optional<std::pair<std::string, Pos>> lintUse_;
    bool dockerfileText_ = false;

    // The context of expressions in a rule's body, with outputs(<ext>): the
    // outputs of this rule's jobs so far with that extension (DSL-008).
    EvalContext ruleContext(RuleRun& run) {
        EvalContext c = contextAt(run.def.file, ownDir(run.def.file));
        c.direct = nullptr;
        c.joined = &joined_;
        c.functions = [this, &run](const std::string& fn, const std::vector<Value>& args, Pos pos) -> std::optional<Value> {
            // The builtin .NET rules' nuget_lock(<ids>): each package ID
            // as the key <id>/<version> of the toolchain's lock (DOTNET-003
            // rules 3 and 9).
            if (fn == "nuget_lock" && run.def.file.starts_with("<builtin>/")) {
                if (args.size() != 1 || args[0].kind != Value::Kind::list) throw EvalError{run.def.file, pos, "nuget_lock takes a list of package IDs"};
                return nugetLock(args[0]);
            }
            // The builtin npm rules' job_outputs(<kind>): the outputs of
            // this rule's jobs of that kind so far, as the artifact files of
            // rule.npm.run names them (NODE-002 rule 4).
            if (fn == "job_outputs" && run.def.file.starts_with("<builtin>/")) {
                if (args.size() != 1 || !args[0].IsPlainString()) throw EvalError{run.def.file, pos, "job_outputs takes a job kind, as job_outputs(\"npm.run\")"};
                std::vector<Value> out;
                for (std::size_t k : run.jobs) {
                    if (out_.jobs[k].kind != args[0].Plain()) continue;
                    for (const auto& o : out_.jobs[k].outputs) out.push_back(Value::Generated(out_.jobs[k].id, o));
                }
                return Value::List(std::move(out));
            }
            // rule.lint's lint_outputs("files" or "reports"): the outputs of
            // this rule's lint.run jobs other than their reports, which is
            // each job's last output, or their reports (LINT-001 rules 7
            // and 8).
            if (fn == "lint_outputs" && run.def.file.starts_with("<builtin>/")) {
                if (args.size() != 1 || !args[0].IsPlainString() || (args[0].Plain() != "files" && args[0].Plain() != "reports")) {
                    throw EvalError{run.def.file, pos, "lint_outputs takes \"files\" or \"reports\""};
                }
                const bool reports = args[0].Plain() == "reports";
                std::vector<Value> out;
                for (std::size_t k : run.jobs) {
                    const auto& j = out_.jobs[k];
                    if (j.kind != "lint.run" || j.outputs.empty()) continue;
                    for (std::size_t o = 0; o < j.outputs.size(); ++o) {
                        if ((o + 1 == j.outputs.size()) == reports) out.push_back(Value::Generated(j.id, j.outputs[o]));
                    }
                }
                return Value::List(std::move(out));
            }
            // rule.cmake.template's job_dirs(<kind>): the whole output of
            // each of this rule's jobs of that kind so far, the directory
            // its incpaths names (CMAKE-004 rule 10).
            if (fn == "job_dirs" && run.def.file.starts_with("<builtin>/")) {
                if (args.size() != 1 || !args[0].IsPlainString()) throw EvalError{run.def.file, pos, "job_dirs takes a job kind, as job_dirs(\"cmake.template\")"};
                std::vector<Value> out;
                for (std::size_t k : run.jobs) {
                    if (out_.jobs[k].kind == args[0].Plain()) out.push_back(Value::Generated(out_.jobs[k].id, ""));
                }
                return Value::List(std::move(out));
            }
            if (fn == "native_build" && (isBuiltin(run.def, "cmake.test") || isBuiltin(run.def, "meson.test"))) {
                if (args.size() != 1 || !args[0].IsPlainString()) throw EvalError{run.def.file, pos, "native_build takes one name"};
                return nativeBuild(run.def, args[0].Plain(), pos);
            }
            if (fn != "outputs") return std::nullopt;
            if (args.size() != 1 || !args[0].IsPlainString()) throw EvalError{run.def.file, pos, "outputs takes one extension, as outputs(\".pb.cc\")"};
            std::string ext = args[0].Plain();
            // A pattern belongs in the list of a for each, or is the source
            // of a placement in an export block, which the evaluator gives
            // to placed_pattern (DSL-031 rule 2, DSL-037 rule 3).
            if (IsCreatedPattern(ext)) {
                throw EvalError{run.def.file, pos,
                                std::format("outputs(\"{}\") with * or ** may only be the list of a for each in a rule's body, as for each f in "
                                            "outputs(\"{}\") {{ job {{ ... }} }}, which declares one job per file, or the source of a placement "
                                            "in an export block, as files = \"lib\" / outputs(\"{}\", strip = \"all\")",
                                            ext, ext, ext)};
            }
            std::vector<Value> out;
            for (std::size_t k : run.jobs) {
                for (const auto& o : out_.jobs[k].outputs) {
                    if (o.ends_with(ext)) out.push_back(Value::Generated(out_.jobs[k].id, o));
                }
            }
            // The outputs of the jobs the rule's for each blocks create, not
            // created yet: the creating job's, with a path that stands for
            // them (DSL-031 rule 10).
            for (std::size_t c : run.creating) {
                if (createFor_ && createFor_->index == c) continue;  // they are among run.jobs
                out.push_back(Value::Generated(out_.creating[c].creating, CreatedOutputsPrefix + ext));
            }
            return Value::List(std::move(out));
        };
        // outputs(<pattern>) as a placement's source, in an export block or
        // a layout (DSL-037 rule 3, DSL-039 rule 2): the pattern in the
        // output of the rule's job whose output directory it starts with
        // (DSL-031 rule 2).
        c.placed_pattern = [this, &run](const std::string& pattern, Pos pos) {
            for (std::size_t k : run.jobs) {
                for (const auto& o : out_.jobs[k].outputs) {
                    if (o.ends_with("/") && pattern.size() > o.size() && pattern.starts_with(o)) return Value::Generated(out_.jobs[k].id, pattern);
                }
            }
            throw EvalError{run.def.file, pos,
                            std::format("the pattern \"{}\" of outputs() must start with an output directory of a job of rule.{}, as "
                                        "\"lib/*.dll\" for a job with outputs = [\"lib/\"], so that its files come from one job",
                                        pattern, run.def.name)};
        };
        return c;
    }

    // The keys in the toolchain's lock of the package IDs a task's nuget
    // names (DOTNET-003 rule 3); an entry that isn't a package of the lock,
    // or a toolchain without packages, is an evaluation error naming the
    // entry and the toolchain (rule 9).
    Value nugetLock(const Value& ids) {
        std::vector<Value> out;
        if (ids.items.empty()) return Value::List(std::move(out));
        const Toolchain* d = config_->DotnetToolchain();
        const std::string file = t_.file;
        const Pos at = use_ ? use_->stmt->pos : t_.pos;
        if (!d) return Value::List(std::move(out));  // the rule's own check names the missing toolchain
        if (d->nuget_packages.empty()) {
            fail(file, at,
                 std::format("the task \"{}\" names the NuGet package \"{}\" in dotnet.nuget, but the dotnet toolchain \"{}\" sets no packages; add it "
                             "to the toolchain's packages and run jolt generate nuget.lock {}",
                             t_.name, ids.items.front().Plain(), d->name, d->name));
        }
        if (!lock_) {
            auto checked = dotnet::CheckLock(d->name, d->lock, readFile(ctx_.disk, inWorkspace(ctx_.workspace, d->lock)), d->nuget_packages, d->target_framework);
            if (auto* e = std::get_if<std::string>(&checked)) fail(file, at, *e);
            lock_ = std::get<dotnet::Lock>(std::move(checked));
        }
        for (const auto& v : ids.items) {
            std::string id = v.Plain();
            // An ID with a version, as a dependency's dotnet artifact gives.
            if (auto slash = id.find('/'); slash != std::string::npos) id = id.substr(0, slash);
            const dotnet::LockEntry* e = dotnet::FindPackage(*lock_, id);
            if (!e) {
                fail(file, at,
                     std::format("the task \"{}\" names the NuGet package \"{}\" in dotnet.nuget, which isn't a package of the lock {} of the dotnet "
                                 "toolchain \"{}\"; add it to the toolchain's packages and run jolt generate nuget.lock {}",
                                 t_.name, v.Plain(), d->lock, d->name, d->name));
            }
            Value k = Value::String(e->Key());
            if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(std::move(k));
        }
        return Value::List(std::move(out));
    }
    std::optional<dotnet::Lock> lock_;

    // The images of the task's direct dependencies, for a k8s.images job
    // (K8S-004 rule 2): for each, its task, the references a manifest's
    // image field matches (a built image's tags, a pulled image's name),
    // whether it is pulled, a pulled image's repository, and the file that
    // holds its digest.
    Value k8sImages() const {
        std::vector<Value> out;
        if (!ctx_.direct) return Value::List(std::move(out));
        for (const auto& [task, arts] : ctx_.direct->artifacts) {
            for (const auto& [art, fieldsOf] : arts.entries) {
                if (art != "image") continue;
                std::vector<Value> refs;
                Value digest = Value::None();
                std::string image;
                bool pulled = false;
                for (const auto& [name, v] : fieldsOf.entries) {
                    if (name == "tags") {
                        for (const auto& t : v.items) refs.push_back(Value::String(t.Plain()));
                    } else if (name == "name" && v.kind != Value::Kind::list && !v.IsNone()) {
                        refs.push_back(Value::String(v.Plain()));
                        pulled = true;
                    } else if (name == "image" && !v.IsNone()) {
                        image = v.Plain();
                        pulled = true;
                    } else if (name == "digest") {
                        digest = v.kind == Value::Kind::list ? (v.items.empty() ? Value::None() : v.items.front()) : v;
                    }
                }
                if (digest.IsNone() || refs.empty()) continue;
                out.push_back(Value::Map({{"task", Value::String(task)},
                                          {"refs", Value::List(std::move(refs))},
                                          {"pulled", Value::Bool(pulled)},
                                          {"image", Value::String(image)},
                                          {"digest", digest}}));
            }
        }
        return Value::List(std::move(out));
    }

    // provides <name> += <list> (DSL-008): the field <name> of the result
    // of an assigned use, or else the task-scope value <family>.<name> of
    // the rule's own family, for the use lines after this one.
    void provides(const Stmt& s, const Scope& scope, RuleRun& run) {
        auto r = Evaluate(*s.value, scope, ruleContext(run));
        if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
        Piece piece{s.op, std::get<Value>(r), run.def.file, ownDir(run.def.file), s.value->pos, /*typed=*/true, ValueOrigin{"provided", run.def.name, run.def.file, s.pos, false}};
        piece.use_file = use_->file;
        piece.use_pos = use_->stmt->pos;
        if (!use_->stmt->result.empty()) {
            auto it = std::find_if(provided_.begin(), provided_.end(), [&](const auto& f) { return f.first == s.name; });
            if (it == provided_.end()) it = provided_.insert(provided_.end(), {s.name, TaskValue{}});
            it->second.pieces.push_back(std::move(piece));
            return;
        }
        // The manifests of a builtin rule of the families k8s, helm and
        // kustomize reach the later use lines as k8s.manifests, in place of
        // those of an earlier use line, which only a rule that reads them
        // may replace (K8S-001 rules 2, 6 and 7).
        if (s.name == "manifests" && run.def.file == "<builtin>/k8s.rules") {
            TaskValue& tv = values_["k8s.manifests"];
            auto earlier = std::find_if(tv.pieces.begin(), tv.pieces.end(), [](const Piece& p) { return p.from.kind == "provided"; });
            if (earlier != tv.pieces.end() && !paramNames(run.def).contains("manifests")) {
                fail(use_->file, use_->stmt->pos,
                     std::format("the task \"{}\" publishes manifests from two use lines, {}:{} and {}:{}: a task has one manifests artifact; assign "
                                 "one of them a result, as r = use rule.{}, or require a task that publishes the other",
                                 t_.name, earlier->use_file, earlier->use_pos.line, use_->file, use_->stmt->pos.line, run.def.name));
            }
            std::erase_if(tv.pieces, [](const Piece& p) { return p.from.kind == "provided"; });
            tv.pieces.push_back(std::move(piece));
            return;
        }
        values_[run.def.family + "." + s.name].pieces.push_back(std::move(piece));
    }
};

}  // namespace

std::set<std::string> UseBlockReads(const TaskDef& t) {
    std::set<std::string> names, results;
    std::function<void(const Stmt&, bool)> visit = [&](const Stmt& s, bool inUse) {
        if (s.kind == Stmt::Kind::use) {
            if (!s.result.empty()) results.insert(s.result);
            if (s.body && !s.target.empty() && s.target[0] == "rule") {
                for (const auto& b : s.body->stmts) visit(b, true);
            }
            return;
        }
        if (inUse && s.kind == Stmt::Kind::assign && s.value) dottedNames(*s.value, names);
        // A task's export block reads task-scope values too (DSL-009).
        if (!inUse && s.kind == Stmt::Kind::block && s.keyword == "export" && s.body && !(s.label && DottedName(*s.label) == "env")) {
            for (const auto& b : s.body->stmts) visit(b, true);
            return;
        }
        if (s.kind == Stmt::Kind::switch_) {
            for (const auto& c : s.cases) {
                for (const auto& b : c.body.stmts) visit(b, inUse);
            }
        } else if (inUse && s.body) {
            for (const auto& b : s.body->stmts) visit(b, inUse);
        }
    };
    for (const auto& part : PartsOf(t)) {
        for (const Stmt* s : part.stmts) visit(*s, false);
    }
    std::set<std::string> out;
    for (const auto& n : names) {
        const auto dot = n.find('.');
        if (dot == std::string::npos || n.starts_with("config.") || results.contains(n.substr(0, dot))) continue;
        out.insert(n);
    }
    return out;
}

std::optional<Error> CheckConfigPresets(const std::string& config, const std::vector<Config::PresetUse>& uses, const ConfigPresets& presets) {
    // The statement that first sets each address, in the order the presets
    // apply, and the preset it is in.
    struct First {
        std::string file;
        Pos pos;
        std::string preset;
    };
    std::map<std::string, First> set;
    std::vector<std::string> chain;  // the presets being walked, for cycles (DSL-020 rule 6)
    std::function<std::optional<Error>(const std::string&, const std::string&, Pos)> walk = [&](const std::string& name, const std::string& file,
                                                                                              Pos pos) -> std::optional<Error> {
        if (std::find(chain.begin(), chain.end(), name) != chain.end()) {
            std::string cycle;
            for (const auto& n : chain) cycle += std::format("\"{}\" -> ", n);
            return Error{file, pos, std::format("a cycle of presets using each other: {}\"{}\"", cycle, name)};
        }
        std::optional<PresetDef> p = presets.lookup ? presets.lookup(name) : std::nullopt;
        if (!p) return Error{file, pos, std::format("there is no preset named \"preset.{}\"", name)};
        chain.push_back(name);
        for (const auto& s : p->stmt->body->stmts) {
            if (auto inner = UsedPreset(s)) {
                if (auto e = walk(*inner, p->file, s.pos)) return e;
                continue;
            }
            set.try_emplace(joined(s.target), First{p->file, s.pos, name});
        }
        chain.pop_back();
        return std::nullopt;
    };
    for (const auto& u : uses) {
        if (!presets.lookup || !presets.lookup(u.name)) {
            return Error{u.file, u.pos,
                         std::format("the configuration \"{}\" uses the preset \"{}\", but there is no preset named \"preset.{}\" in the workspace's "
                                     "jolt.build files",
                                     config, u.name, u.name)};
        }
        if (auto e = walk(u.name, u.file, u.pos)) return e;
    }
    if (!presets.declared) return std::nullopt;
    for (const auto& [address, first] : set) {
        if (presets.declared(address)) continue;
        return Error{first.file, first.pos,
                     std::format("no rule declares \"{}\" and no use block of a task reads it, but the preset \"{}\" sets it for the tasks of the "
                                 "configuration \"{}\"",
                                 address, first.preset, config)};
    }
    return std::nullopt;
}

namespace {

// What a task was evaluated with, kept to evaluate it again when a for each
// over outputs(<pattern>) declares its jobs (DSL-031): copies, also of what
// its context points to.
struct Evaluated {
    TaskDef t;
    BoundParams params;
    Config config;
    RuleLookup rules;
    HostLookup hosts;
    PresetLookup presets;
    ConfigPresets config_presets;
    EvalContext ctx;
    Value deps;
    std::string prefix;
    DirectDeps direct;
    DirectReads direct_reads;
    std::map<std::string, std::string> session_deps;
    std::set<std::string> config_reads;
    gopp::sync::Mutex mu;  // one evaluation at a time: they share direct_reads and config_reads
};

}  // namespace

bool IsCreatedOutputs(const Value& v, std::string* ext) {
    if (v.kind != Value::Kind::path || v.producer.empty() || !v.text.starts_with(CreatedOutputsPrefix)) return false;
    if (ext) *ext = v.text.substr(std::string_view(CreatedOutputsPrefix).size());
    return true;
}

std::variant<std::vector<std::string>, std::string> CreatedFiles(const CreatingForEach& f, const std::vector<std::string>& files) {
    std::vector<std::string> out;
    for (const auto& p : files) {
        if (!p.starts_with(f.dir) || p.size() == f.dir.size()) continue;
        const std::string below = p.substr(f.dir.size());
        bool ok = below.size() <= 255 && !below.starts_with("/") && !below.ends_with("/") && below.find("//") == std::string::npos;
        for (char c : below) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-' || c == '+' || c == '/')) ok = false;
        }
        for (std::size_t at = 0; ok && at <= below.size();) {
            std::size_t end = below.find('/', at);
            if (end == std::string::npos) end = below.size();
            const std::string_view seg(below.data() + at, end - at);
            if (seg == "." || seg == "..") ok = false;
            at = end + 1;
        }
        if (!ok) {
            return std::format("the file \"{}\" it wrote below {} has a name that the for each over outputs(\"{}\") at {}:{} can't create a job for: "
                               "a name below the directory holds only A-Z, a-z, 0-9, '.', '_', '-', '+' and '/' between parts, no part . or .., "
                               "and at most 255 bytes",
                               p, f.dir, f.pattern, f.file, f.pos.line);
        }
        if (GlobMatch(f.pattern, p)) out.push_back(p);
    }
    if (out.size() > MaxCreatedFiles) {
        return std::format("it wrote {} files that the for each over outputs(\"{}\") at {}:{} matches below {}, more than the limit of {}", out.size(),
                           f.pattern, f.file, f.pos.line, f.dir, MaxCreatedFiles);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<std::string> SameOutput(const std::vector<DeclaredJob>& before, const std::vector<DeclaredJob>& added) {
    std::map<std::string_view, const DeclaredJob*> owner;
    for (const auto& j : before) {
        for (const auto& o : j.outputs) owner.emplace(o, &j);
    }
    for (const auto& j : added) {
        for (const auto& o : j.outputs) {
            auto [it, fresh] = owner.emplace(o, &j);
            if (fresh || it->second == &j) continue;
            const DeclaredJob& a = *it->second;
            return std::format("the jobs at {}:{}:{} and {}:{}:{} both declare the output \"{}\"", a.file, a.pos.line, a.pos.col, j.file, j.pos.line,
                               j.pos.col, o);
        }
    }
    return std::nullopt;
}

std::variant<TaskEvaluation, Error> EvaluateTask(const TaskDef& t, const BoundParams& params, const Config& config,
                                                 const RuleLookup& rules, const HostLookup& hosts, EvalContext ctx,
                                                 const Value& deps, const std::string& id_prefix, const PresetLookup& presets, bool inspect,
                                                 const ConfigPresets& config_presets) {
    try {
        EvalContext kept = ctx;
        TaskEvaluation out = TaskEvaluator(t, params, config, rules, hosts, std::move(ctx), deps, id_prefix, presets, inspect, config_presets).Run();
        if (out.creating.empty()) return out;
        // Its for each blocks over outputs(<pattern>) declare their jobs in
        // an evaluation of their own once their creating jobs have run
        // (DSL-031).
        auto e = std::make_shared<Evaluated>();
        e->t = t;
        e->params = params;
        e->config = config;
        e->rules = rules;
        e->hosts = hosts;
        e->presets = presets;
        e->config_presets = config_presets;
        e->ctx = std::move(kept);
        e->deps = deps;
        e->prefix = id_prefix;
        if (e->ctx.direct) {
            e->direct = *e->ctx.direct;
            e->ctx.direct = &e->direct;
        }
        if (e->ctx.direct_reads) {
            e->direct_reads = *e->ctx.direct_reads;
            e->ctx.direct_reads = &e->direct_reads;
        }
        if (e->ctx.session_deps) {
            e->session_deps = *e->ctx.session_deps;
            e->ctx.session_deps = &e->session_deps;
        }
        if (e->ctx.config_reads) e->ctx.config_reads = &e->config_reads;
        e->ctx.globs = nullptr;  // the first evaluation recorded them
        e->ctx.disk = nullptr;   // and what it read of the disk; its record is gone by then (ENGINE-020)
        out.create = [e](std::size_t index, const std::vector<std::string>& files) -> std::variant<std::vector<DeclaredJob>, Error> {
            std::lock_guard lock(e->mu);
            try {
                return TaskEvaluator(e->t, e->params, e->config, e->rules, e->hosts, e->ctx, e->deps, e->prefix, e->presets, false, e->config_presets)
                    .RunCreated(index, files);
            } catch (const Fail& f) {
                return f.err;
            } catch (const EvalError& err) {
                return err;
            }
        };
        return out;
    } catch (const Fail& f) {
        return f.err;
    } catch (const EvalError& e) {
        return e;
    }
}

}  // namespace jolt::dsl

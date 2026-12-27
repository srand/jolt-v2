#include "ident/hash.hpp"
#include "dsl/eval.hpp"
#include "files/inputs.hpp"
#include "files/paths.hpp"

#include "dsl/format.hpp"
#include "dsl/layout.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <set>
#include <tuple>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

namespace jolt::dsl {

const Value* Scope::Find(const std::string& name) const {
    for (const Scope* s = this; s; s = s->parent_) {
        auto it = s->vars_.find(name);
        if (it != s->vars_.end()) return &it->second;
    }
    return nullptr;
}

const LetSite* Scope::site(const std::string& name, bool bound, Site::Kind kind) const {
    for (const Scope* s = this; s; s = s->parent_) {
        auto it = s->sites_.find(name);
        if (bound && s->vars_.contains(name)) return it != s->sites_.end() && it->second.kind == kind ? &it->second.at : nullptr;
        if (!bound && it != s->sites_.end()) return it->second.kind == kind ? &it->second.at : nullptr;
    }
    return nullptr;
}

const Scope::FailedLet* Scope::Failed(const std::string& name) const {
    if (Find(name)) return nullptr;
    for (const Scope* s = this; s; s = s->parent_) {
        if (auto it = s->failed_.find(name); it != s->failed_.end()) return &it->second;
    }
    return nullptr;
}

std::map<std::string, LetSite> Scope::Locals() const {
    std::map<std::string, LetSite> out;
    for (const Scope* s = this; s; s = s->parent_) {
        for (const auto& [name, site] : s->sites_) {
            if (site.kind == Site::Kind::local && s->vars_.contains(name)) out.try_emplace(name, site.at);
        }
    }
    return out;
}

bool ReservedNamePart(const std::string& name) {
    for (std::size_t at = 0;;) {
        std::size_t dot = name.find('.', at);
        if (name.substr(at, dot == std::string::npos ? std::string::npos : dot - at) == "none") return true;
        if (dot == std::string::npos) return false;
        at = dot + 1;
    }
}

std::string ReservedNameMessage(const std::string& what, const std::string& name) {
    if (name == "none") return std::format("\"none\" is a reserved word, the literal of no value (DSL-033), and can't name {}", what);
    return std::format("\"{}\" has the part none, a reserved word, the literal of no value (DSL-033), and can't name {}", name, what);
}

std::optional<EvalError> DefineLocal(const Stmt& s, Scope& scope, const EvalContext& ctx, const std::function<std::string(const std::string&)>& other,
                                     const Scope* reads) {
    const std::string& name = s.name;
    if (ReservedNamePart(name)) return EvalError{ctx.file, s.pos, ReservedNameMessage("a local", name)};
    if (name.find('.') != std::string::npos) {
        return EvalError{ctx.file, s.pos, std::format("a local's name is a single name, as let version = \"1.2.3\", not \"{}\"", name)};
    }
    if (const LetSite* l = scope.Local(name)) {
        return EvalError{ctx.file, s.pos,
                         std::format("the local \"{}\" hides the local \"{}\" of {} line {}; a let can't hide a local of an enclosing block", name, name,
                                     l->file, l->pos.line)};
    }
    if (const LetSite* l = scope.LoopVar(name)) {
        return EvalError{ctx.file, s.pos,
                         std::format("the local \"{}\" hides the variable \"{}\" of the for each on {} line {}", name, name, l->file, l->pos.line)};
    }
    if (other) {
        if (std::string what = other(name); !what.empty()) {
            return EvalError{ctx.file, s.pos,
                             std::format("the local \"{}\" has the name of {}, which the block can read; give the local another name", name, what)};
        }
    }
    std::optional<ValueType> type;
    if (!s.type.name.empty()) {
        // A value type of DSL-002; tool is a type of a rule's params only.
        auto t = TypeFromAst(s.type, ctx.file, name, false, true);  // T? too (DSL-033)
        if (auto* e = std::get_if<EvalError>(&t)) return *e;
        type = std::get<ValueType>(t);
    }
    auto v = type ? EvaluateFor(*s.value, reads ? *reads : scope, ctx, *type, std::format("the local \"{}\"", name))
                  : Evaluate(*s.value, reads ? *reads : scope, ctx, type);
    if (auto* e = std::get_if<EvalError>(&v)) return *e;
    Value value = std::get<Value>(std::move(v));
    std::string typeName = type ? type->String() : value.TypeName();
    scope.SetLocal(name, std::move(value), LetSite{ctx.file, s.pos, std::move(typeName)});
    return std::nullopt;
}

std::optional<EvalError> BlockLets(const std::vector<const Stmt*>& stmts, Scope& scope, const std::string& file) {
    std::map<std::string, Pos> seen;
    for (const Stmt* s : stmts) {
        if (s->kind != Stmt::Kind::let_) continue;
        if (auto [it, fresh] = seen.emplace(s->name, s->pos); !fresh) {
            return EvalError{file, s->pos,
                             std::format("the local \"{}\" is defined twice in one block, on {} line {} and line {}", s->name, file, it->second.line,
                                         s->pos.line)};
        }
        if (!scope.Find(s->name)) scope.SetPending(s->name, LetSite{file, s->pos, {}});
    }
    return std::nullopt;
}

std::optional<EvalError> BlockLets(const std::vector<Stmt>& stmts, Scope& scope, const std::string& file) {
    std::vector<const Stmt*> ps;
    for (const auto& s : stmts) ps.push_back(&s);
    return BlockLets(ps, scope, file);
}

const std::vector<Value>* Scope::Allowed(const std::string& name) const {
    for (const Scope* s = this; s; s = s->parent_) {
        if (!s->vars_.contains(name)) continue;
        auto it = s->allowed_.find(name);
        return it == s->allowed_.end() ? nullptr : &it->second;
    }
    return nullptr;
}

const IntRange* Scope::Range(const std::string& name) const {
    for (const Scope* s = this; s; s = s->parent_) {
        if (!s->vars_.contains(name)) continue;
        auto it = s->ranges_.find(name);
        return it == s->ranges_.end() ? nullptr : &it->second;
    }
    return nullptr;
}

std::string IntRange::Text() const {
    return (min ? std::to_string(*min) : std::string()) + ".." + (max ? std::to_string(*max) : std::string());
}

std::string IntRange::Words() const {
    if (min && max) return std::format("from {} to {}", *min, *max);
    return min ? std::format("at least {}", *min) : std::format("at most {}", max.value_or(0));
}

std::variant<std::optional<IntRange>, EvalError> RangeOf(const Stmt& param, const ValueType& type, const std::string& file) {
    if (!param.range) return std::optional<IntRange>();
    const ParamRange& r = *param.range;
    if (type.kind != ValueType::Kind::integer) {
        return EvalError{file, r.pos, std::format("the param \"{}\" is a {}: a range, as {}, is for an int param", param.name, type.String(), r.Text())};
    }
    IntRange out;
    for (auto [text, pos, bound] : {std::tuple{&r.min, r.min_pos, &out.min}, std::tuple{&r.max, r.max_pos, &out.max}}) {
        if (!*text) continue;
        std::int64_t v = 0;
        for (char c : **text) {
            if (v > (INT64_MAX - (c - '0')) / 10) return EvalError{file, pos, std::format("the number {} is too large", **text)};
            v = v * 10 + (c - '0');
        }
        *bound = v;
    }
    if (out.min && out.max && *out.min > *out.max) {
        return EvalError{file, r.pos,
                         std::format("the range {} of the param \"{}\" allows no value: {} is larger than {}", r.Text(), param.name, *out.min, *out.max)};
    }
    return std::optional<IntRange>(out);
}

std::optional<std::string> ResolvePath(const std::string& dir, const std::string& rel) {
    if (rel.starts_with("/") || rel.starts_with("\\") || (rel.size() >= 2 && rel[1] == ':')) return std::nullopt;
    std::vector<std::string> parts;
    auto add = [&](std::string_view s) -> bool {
        std::size_t k = 0;
        while (k <= s.size()) {
            std::size_t slash = s.find('/', k);
            if (slash == std::string_view::npos) slash = s.size();
            std::string_view part = s.substr(k, slash - k);
            if (part == "..") {
                if (parts.empty()) return false;
                parts.pop_back();
            } else if (!part.empty() && part != ".") {
                parts.emplace_back(part);
            }
            k = slash + 1;
        }
        return true;
    };
    if (!add(dir) || !add(rel)) return std::nullopt;
    std::string out;
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k) out += "/";
        out += parts[k];
    }
    return out;
}

namespace {

std::string dirOf(const std::string& file) {
    auto slash = file.rfind('/');
    return slash == std::string::npos ? std::string() : file.substr(0, slash);
}

std::string baseName(const std::string& p) {
    auto slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

// Matches one path segment against a pattern segment with * and ?.
bool matchSegment(std::string_view pat, std::string_view s) {
    std::size_t p = 0, k = 0, star = std::string_view::npos, mark = 0;
    while (k < s.size()) {
        if (p < pat.size() && (pat[p] == '?' || pat[p] == s[k])) {
            ++p;
            ++k;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = k;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            k = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

bool hasWildcard(std::string_view s) { return s.find_first_of("*?") != std::string_view::npos; }

std::vector<std::string> splitPath(const std::string& p) {
    std::vector<std::string> out;
    std::size_t k = 0;
    while (k <= p.size()) {
        std::size_t slash = p.find('/', k);
        if (slash == std::string::npos) slash = p.size();
        if (slash > k) out.push_back(p.substr(k, slash - k));
        k = slash + 1;
    }
    return out;
}

// Matches segs[k...] below the workspace directory rel.
void globWalk(const std::string& workspace, const std::string& rel, const std::vector<std::string>& segs, std::size_t k, std::vector<std::string>& out,
              const GlobLister* lister) {
    if (k == segs.size()) return;
    std::string dir = rel.empty() ? workspace : jolt::paths::Join(workspace, rel).str();
    jolt::files::RecordDir(dir);  // a directory jolt monitor watches (ENGINE-017)
    struct Entry {
        std::string name;
        bool dir = false, file = false;
    };
    std::vector<Entry> entries;
    if (!lister || !(*lister)(rel, [&](std::string_view name, bool d, bool f) { entries.push_back({std::string(name), d, f}); })) {
        // The entries' own types, not their links' targets'. What was read
        // before an error still counts.
        auto [dirents, err] = gopp::os::ReadDir(dir);
        if (err && dirents.empty()) return;
        entries.clear();
        for (const auto& d : dirents) entries.push_back({d->Name().str(), d->Type().IsDir(), d->Type().IsRegular()});
    }
    const std::string& seg = segs[k];
    bool last = k + 1 == segs.size();
    auto join = [&](const std::string& name) { return rel.empty() ? name : rel + "/" + name; };
    if (seg == "**") {
        // Zero directories, or one more.
        globWalk(workspace, rel, segs, k + 1, out, lister);
        for (const auto& e : entries) {
            if (e.dir) globWalk(workspace, join(e.name), segs, k, out, lister);
        }
        if (last) {
            for (const auto& e : entries) {
                if (e.file) out.push_back(join(e.name));
            }
        }
        return;
    }
    for (const auto& e : entries) {
        if (!matchSegment(seg, e.name)) continue;
        if (last) {
            if (e.file) out.push_back(join(e.name));
        } else if (e.dir) {
            globWalk(workspace, join(e.name), segs, k + 1, out, lister);
        }
    }
}

}  // namespace

std::vector<std::string> GlobMatches(const std::string& workspace, const std::string& pattern, const GlobLister* lister) {
    std::vector<std::string> segs = splitPath(pattern);
    std::vector<std::string> matches;
    // The fixed directories before the first wildcard.
    std::size_t first = 0;
    std::string base;
    while (first + 1 < segs.size() && !hasWildcard(segs[first])) {
        base += (base.empty() ? "" : "/") + segs[first];
        ++first;
    }
    globWalk(workspace, base, segs, first, matches, lister);
    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

std::string GlobAnswer(const std::vector<std::string>& matches) {
    ident::Hasher h;
    for (const auto& m : matches) {
        h.Update(m);
        h.Update(std::string_view("\0", 1));
    }
    return ident::Hex(h.Final());
}

namespace {

class Evaluator {
public:
    explicit Evaluator(const EvalContext& ctx) : ctx_(ctx), dir_(ctx.path_dir ? *ctx.path_dir : dirOf(ctx.file)) {}

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw EvalError{ctx_.file, pos, std::move(msg)}; }

    Value Eval(const Expr& e, const Scope& scope) {
        switch (e.kind) {
        case Expr::Kind::integer: return Value::Int(parseInt(e.text, e.pos));
        case Expr::Kind::boolean: return Value::Bool(e.text == "true");
        case Expr::Kind::none_: return Value::None();
        case Expr::Kind::quantity: return quantity(e);
        case Expr::Kind::string: return interpolate(e.parts, scope);
        case Expr::Kind::name: return lookup(e, scope);
        case Expr::Kind::member: return member(e, scope);
        case Expr::Kind::call: return call(e, scope);
        case Expr::Kind::not_: return Value::Bool(!boolOf(*e.args[0], scope, "\"!\""));
        case Expr::Kind::binary: return binary(e, scope);
        case Expr::Kind::conditional:
            return boolOf(*e.args[0], scope, "a condition") ? Eval(*e.args[1], scope) : Eval(*e.args[2], scope);
        case Expr::Kind::paren: return Eval(*e.args[0], scope);
        case Expr::Kind::list: {
            std::vector<Value> items;
            for (const auto& a : e.args) items.push_back(notNone(Eval(*a, scope), *a, "an element of a list"));
            return Value::List(std::move(items));
        }
        case Expr::Kind::comprehension: return comprehension(e, scope);
        case Expr::Kind::index: return index(e, scope);
        case Expr::Kind::map_comprehension: return mapComprehension(e, scope);
        case Expr::Kind::map: {
            // Ordered by key, in UTF-8 byte order, whatever order the
            // entries are written in (DSL-003).
            std::vector<std::pair<std::string, Value>> entries;
            std::set<std::string> seen;
            for (const auto& en : e.entries) {
                if (!seen.insert(en.key).second) fail(en.pos, std::format("the key \"{}\" appears twice", en.key));
                entries.emplace_back(en.key, notNone(Eval(*en.value, scope), *en.value, "a value of a map"));
            }
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            return Value::Map(std::move(entries));
        }
        case Expr::Kind::task_ref: {
            // task <task>[@<config>]: a tool param's value (DSL-008).
            const Expr* t = e.args[0].get();
            std::string config;
            if (t->kind == Expr::Kind::at_config) {
                config = t->text;
                t = t->args[0].get();
            }
            std::string task = dotted(*t);
            if (task.empty() || !t->parts.empty()) fail(t->pos, "task names a task, as task protoc@exec");
            return Value::TaskTool(std::move(task), std::move(config));
        }
        case Expr::Kind::binding:
        case Expr::Kind::at_config:
        case Expr::Kind::private_:
            fail(e.pos, "a dependency can only be written in requires");
        case Expr::Kind::python_script:
        case Expr::Kind::python_code:
            fail(e.pos, "python [...] and python { ... } are the run of a job block in a rule (DSL-025)");
        }
        fail(e.pos, "unexpected expression");
    }

    // An expression whose value is converted to a type that may be an enum
    // type (DSL-041 rule 3): a single identifier keeps its name (NameTag),
    // for the conversion to take as the enum type's value; the branches of
    // a condition, the right side of ??, parentheses and the elements of a
    // list and the values of a map written in place pass that on. Anything
    // else is evaluated as usual.
    Value EvalValue(const Expr& e, const Scope& scope) {
        switch (e.kind) {
        case Expr::Kind::name: {
            if (!e.parts.empty()) return Eval(e, scope);
            auto tag = std::make_shared<NameTag>();
            tag->bare = e.text;
            tag->file = ctx_.file;
            tag->line = e.pos.line;
            tag->col = e.pos.col;
            Value v;
            try {
                v = lookup(e, scope);
                if (v.tag) tag->names = v.tag->names;
            } catch (const EvalError& err) {
                v = Value::String(e.text);
                tag->unknown = err.message;
                tag->file = err.path;
                tag->line = err.pos.line;
                tag->col = err.pos.col;
            }
            v.tag = std::move(tag);
            return v;
        }
        case Expr::Kind::paren: return EvalValue(*e.args[0], scope);
        case Expr::Kind::conditional:
            return boolOf(*e.args[0], scope, "a condition") ? EvalValue(*e.args[1], scope) : EvalValue(*e.args[2], scope);
        case Expr::Kind::binary:
            if (e.op == "??") {
                Value l = Eval(*e.args[0], scope);
                if (!l.IsNone()) return l;
                return EvalValue(*e.args[1], scope);
            }
            return Eval(e, scope);
        case Expr::Kind::list: {
            std::vector<Value> items;
            for (const auto& a : e.args) items.push_back(notNone(EvalValue(*a, scope), *a, "an element of a list"));
            return Value::List(std::move(items));
        }
        case Expr::Kind::map: {
            // As Eval's: ordered by key (DSL-003).
            std::vector<std::pair<std::string, Value>> entries;
            std::set<std::string> seen;
            for (const auto& en : e.entries) {
                if (!seen.insert(en.key).second) fail(en.pos, std::format("the key \"{}\" appears twice", en.key));
                entries.emplace_back(en.key, notNone(EvalValue(*en.value, scope), *en.value, "a value of a map"));
            }
            std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            return Value::Map(std::move(entries));
        }
        default: return Eval(e, scope);
        }
    }

    // What an enum type's error says of a name it doesn't list.
    static std::string notOfEnum(const std::string& name, const ValueType& t) {
        return std::format("{} isn't a value of {}: its values are {}", name, t.String(), EnumNames(t));
    }

    // v without the identifier it was written as: what the name reads.
    static Value Unbare(Value v) {
        if (!v.tag) return v;
        if (v.tag->names) {
            auto tag = std::make_shared<NameTag>();
            tag->names = v.tag->names;
            v.tag = std::move(tag);
        } else {
            v.tag.reset();
        }
        return v;
    }

    // An expression where a list<task> is expected (DSL-038): the elements
    // of a list written in place are requires entries, task references, not
    // reads of names; + joins such lists, and a condition's branches and
    // parentheses pass the expected type on. Anything else is evaluated as
    // usual.
    Value EvalTasks(const Expr& e, const Scope& scope) {
        switch (e.kind) {
        case Expr::Kind::list: {
            std::vector<Value> items;
            for (const auto& a : e.args) items.push_back(IsTaskEntry(*a) ? taskEntry(*a, scope) : notNone(Eval(*a, scope), *a, "an element of a list"));
            return Value::List(std::move(items));
        }
        case Expr::Kind::paren: return EvalTasks(*e.args[0], scope);
        case Expr::Kind::conditional:
            return boolOf(*e.args[0], scope, "a condition") ? EvalTasks(*e.args[1], scope) : EvalTasks(*e.args[2], scope);
        case Expr::Kind::binary:
            if (e.op == "+") {
                Value l = notNone(EvalTasks(*e.args[0], scope), *e.args[0], "\"+\"");
                Value r = notNone(EvalTasks(*e.args[1], scope), *e.args[1], "\"+\"");
                if (l.kind != Value::Kind::list || r.kind != Value::Kind::list) {
                    fail(e.pos, std::format("\"+\" joins two lists, found {} and {}; strings are joined by interpolation", l.TypeName(), r.TypeName()));
                }
                l.items.Append(r.items);
                return l;
            }
            return Eval(e, scope);
        default: return Eval(e, scope);
        }
    }

    // A requires entry as an element of a list<task> (DSL-038): [private]
    // <task>[@<config>] [{ <param> = <value>, ... }], its name possibly with
    // ${...} patterns.
    Value taskEntry(const Expr& e, const Scope& scope) {
        const Expr* cur = &e;
        bool priv = false;
        if (cur->kind == Expr::Kind::private_) {
            priv = true;
            cur = cur->args[0].get();
        }
        std::vector<std::pair<std::string, Value>> bindings;
        if (cur->kind == Expr::Kind::binding) {
            // Converted to the param's type when the entry is required (DSL-041 rule 3).
            for (const auto& en : cur->entries) bindings.emplace_back(en.key, notNone(EvalValue(*en.value, scope), *en.value, "a binding"));
            cur = cur->args[0].get();
        }
        std::string config;
        if (cur->kind == Expr::Kind::at_config) {
            config = cur->text;
            cur = cur->args[0].get();
        }
        std::string name = taskName(*cur, scope);
        if (name.empty()) fail(cur->pos, "an entry of a list<task> names a task, as zlib, zlib { shared = true }, codegen@exec or private zlib");
        return Value::Task(std::move(name), std::move(config), priv, std::move(bindings), ctx_.file, e.pos.line, e.pos.col);
    }

    // The name of a task in an entry: a name, a dotted name, with ${...}
    // patterns evaluated; "" for any other expression.
    std::string taskName(const Expr& e, const Scope& scope) {
        if (e.kind == Expr::Kind::name || (e.kind == Expr::Kind::member && !e.parts.empty())) {
            std::string s;
            if (e.kind == Expr::Kind::member) {
                s = taskName(*e.args[0], scope);
                if (s.empty()) return s;
                s += ".";
            } else if (e.parts.empty()) {
                return e.text;
            }
            for (const auto& p : e.parts) {
                if (!p.expr) {
                    s += p.text;
                    continue;
                }
                Value v = Eval(*p.expr, scope);
                if (v.kind == Value::Kind::integer) s += std::to_string(v.i);
                else if (v.IsPlainString()) s += v.Plain();
                else if (v.kind == Value::Kind::task) fail(p.expr->pos, TaskInString(FormatExpr(*p.expr)));
                else fail(p.expr->pos, std::format("a task name can't contain a {}", v.TypeName()));
            }
            return s;
        }
        if (e.kind == Expr::Kind::member) {
            std::string base = taskName(*e.args[0], scope);
            return base.empty() ? base : base + "." + e.text;
        }
        return {};
    }

    Value Coerce(Value v, const ValueType& t, Pos pos) {
        using K = ValueType::Kind;
        auto mismatch = [&]() -> Value {
            fail(pos, std::format("expected {}, found {}", t.String(), v.TypeName()));
        };
        // A value written as a single identifier where its type wasn't
        // known (DSL-041 rule 3): the enum type's value of that name, if
        // it lists it; else what the name reads, or the error of reading it.
        if (v.IsBare()) {
            if (t.kind == K::enum_ && t.HasName(v.tag->bare)) return Value::Enum(v.tag->bare, t.names);
            if (!v.tag->unknown.empty()) {
                const Pos at{v.tag->line, v.tag->col};
                if (t.kind == K::enum_) throw EvalError{v.tag->file, at, notOfEnum(v.tag->bare, t)};
                throw EvalError{v.tag->file, at, v.tag->unknown};
            }
            v = Unbare(std::move(v));
        }
        // none is a value of an optional type only (DSL-033); a value of
        // type T is one of T? too.
        if (v.kind == Value::Kind::none) {
            if (t.optional) return v;
            if (t.kind == K::list || t.kind == K::map) {
                fail(pos, std::format("expected {}, found none: none is a value of an optional type only, and {} isn't one", t.String(), t.String()));
            }
            fail(pos, std::format("expected {}, found none: none is a value of an optional type only, as {}?", t.String(), t.String()));
        }
        if (t.optional) {
            ValueType inner = t;
            inner.optional = false;
            return Coerce(std::move(v), inner, pos);
        }
        // An enum value is a value of an enum type only, and an enum type
        // takes no other value (DSL-041 rules 4 and 5).
        if (t.kind == K::enum_) {
            if (v.IsEnum()) {
                if (!t.HasName(v.Plain())) fail(pos, notOfEnum(v.Plain(), t));
                return v.tag->names == t.names ? v : Value::Enum(v.Plain(), t.names);
            }
            if (v.kind == Value::Kind::string && v.IsPlainString() && t.HasName(v.Plain())) {
                fail(pos, std::format("expected {}, found string: an enum type's value is written as its name, {}, without the quotes", t.String(),
                                      v.Plain()));
            }
            return mismatch();
        }
        if (v.IsEnum()) return mismatch();
        // A list<task>, also an empty one, is a value of that type only
        // (DSL-038).
        if (v.kind == Value::Kind::list && v.producer == "list<task>" && !IsTaskList(t)) return mismatch();
        // A layout places files only in a param of type layout or a field
        // of an export block (DSL-039 rules 3 and 4).
        if (t.kind != K::layout && !ctx_.export_block && IsLayout(v)) {
            fail(pos, std::format("a value placed with \"/\" or as places files, and a {} doesn't place files: placements belong in a param of "
                                  "type layout, as rule.tree's files, or in a field of an export block",
                                  t.String()));
        }
        switch (t.kind) {
        case K::enum_: return mismatch();  // handled above
        case K::layout: return layout(std::move(v), pos);
        case K::path:
            if (v.kind == Value::Kind::path) {
                // An element of a layout read as a path (DSL-039 rule 4).
                if (v.place && !ctx_.export_block) v.place.reset();
                return v;
            }
            if (v.kind == Value::Kind::string) {
                if (!v.IsPlainString()) fail(pos, "a path can't contain placeholders");
                std::string rel = v.Plain();
                auto p = ResolvePath(dir_, rel);
                if (!p) fail(pos, std::format("the path \"{}\" points outside the workspace", rel));
                return Value::Path(*p);
            }
            return mismatch();
        case K::list: {
            if (v.kind != Value::Kind::list) return mismatch();
            // A list<task> keeps its type when it is empty (DSL-038).
            if (IsTaskList(t)) v.producer = "list<task>";
            // A list that is already of the type stays as it is, sharing
            // its items; elements of a layout read as paths lose their
            // places (DSL-039 rule 4).
            if (Conforms(v, t) && (ctx_.export_block || !Placed(v))) return v;
            for (auto& item : v.items.Mut()) {
                std::string found = item.TypeName();
                try {
                    item = Coerce(std::move(item), *t.elem, pos);
                } catch (const EvalError& err) {
                    // Name the list's types: "expected list<path>, found list<bool>".
                    if (err.message.starts_with("expected ")) fail(pos, std::format("expected {}, found list<{}>", t.String(), found));
                    throw;
                }
            }
            return v;
        }
        case K::map: {
            if (v.kind != Value::Kind::map) return mismatch();
            if (Conforms(v, t)) return v;
            for (auto& en : v.entries.Mut()) en.second = Coerce(std::move(en.second), *t.elem, pos);
            return v;
        }
        case K::string:
            if (v.kind == Value::Kind::string) return v;
            if (v.kind == Value::Kind::placeholder) return asString(v);
            return mismatch();
        case K::boolean: if (v.kind == Value::Kind::boolean) return v; return mismatch();
        case K::integer: if (v.kind == Value::Kind::integer) return v; return mismatch();
        case K::size: if (v.kind == Value::Kind::size) return v; return mismatch();
        case K::duration: if (v.kind == Value::Kind::duration) return v; return mismatch();
        case K::tool: if (v.kind == Value::Kind::tool) return v; return mismatch();
        case K::task: if (v.kind == Value::Kind::task) return v; return mismatch();  // DSL-038
        }
        return mismatch();
    }

    // v as a layout (DSL-039 rules 1, 2 and 6): a list whose strings are
    // paths relative to the file's directory, and whose paths without a
    // place are placed at their names at the root; two files placed at one
    // path that evaluation knows are an error naming the place and both.
    Value layout(Value v, Pos pos) {
        if (v.kind != Value::Kind::list) fail(pos, std::format("expected layout, a list of paths that may be placed with \"/\" and as, found {}", v.TypeName()));
        if (IsLayout(v) && Conforms(v, ValueType::Of(ValueType::Kind::layout))) {
            checkPlaces(v, pos);
            return v;
        }
        for (auto& item : v.items.Mut()) {
            if (item.kind == Value::Kind::string) item = Coerce(std::move(item), ValueType::Of(ValueType::Kind::path), pos);
            if (item.kind != Value::Kind::path) fail(pos, std::format("expected layout, a list of paths that may be placed with \"/\" and as, found a {} in it", item.TypeName()));
            if (!item.place) item.place = std::make_shared<const Placement>(Placement{Placement::Kind::under, ".", NameStrip(item.text)});
            if (item.place->kind == Placement::Kind::strip) {
                fail(pos, "strip only applies to a value placed with \"/\" in an export block or a param of type layout, as files = \"lib\" / outputs(\"lib/\", strip = 1)");
            }
        }
        v.producer = LayoutMark;
        checkPlaces(v, pos);
        return v;
    }

    // Two elements of a layout that evaluation knows place a file at one
    // path (DSL-037 rule 7 as DSL-039 rule 6 applies it). A workspace path
    // is a file unless it is a directory in the workspace; directories at
    // one path merge.
    void checkPlaces(const Value& v, Pos pos) const {
        std::map<std::string, std::string> known;  // place -> source
        for (const auto& item : v.items) {
            if (item.kind != Value::Kind::path) continue;
            const LayoutEntry e = EntryOf(item);
            if (e.source.producer.empty() && !ctx_.workspace.empty()) {
                const std::string abs = e.source.text.empty() ? ctx_.workspace : ctx_.workspace + "/" + e.source.text;
                auto [info, err] = gopp::os::Stat(abs);
                const bool dir = !err && info->IsDir();
                if (ctx_.disk) ctx_.disk->Add(DiskRead::Kind::is_dir, abs, dir ? "1" : "0");
                if (dir) continue;
            }
            auto place = KnownFilePlace(e);
            if (!place) continue;
            const std::string src = SourceText(e);
            auto [it, added] = known.emplace(*place, src);
            if (!added && it->second != src) {
                fail(pos, std::format("the layout places both {} and {} at {}: each file has a place of its own", it->second, src, *place));
            }
        }
    }

    // Whether Coerce(v, t) is v itself: v already has the type t.
    static bool Conforms(const Value& v, const ValueType& t) {
        using K = ValueType::Kind;
        if (v.IsBare()) return false;
        if (v.kind == Value::Kind::none) return t.optional;
        switch (t.kind) {
        case K::enum_: return v.IsEnum() && (v.tag->names == t.names || *v.tag->names == *t.names);
        case K::path: return v.kind == Value::Kind::path;
        case K::string: return v.kind == Value::Kind::string && !v.IsEnum();
        case K::boolean: return v.kind == Value::Kind::boolean;
        case K::integer: return v.kind == Value::Kind::integer;
        case K::size: return v.kind == Value::Kind::size;
        case K::duration: return v.kind == Value::Kind::duration;
        case K::tool: return v.kind == Value::Kind::tool;
        case K::task: return v.kind == Value::Kind::task;
        case K::layout:
            if (!IsLayout(v)) return false;
            for (const auto& item : v.items) {
                if (item.kind != Value::Kind::path || !item.place) return false;
            }
            return true;
        case K::list: {
            if (v.kind != Value::Kind::list) return false;
            // A list in runs isn't made for it.
            bool all = true;
            ForEachRun(v.items, [&](std::span<const Value> run) {
                for (const auto& item : run) all = all && Conforms(item, *t.elem);
            });
            return all;
        }
        case K::map:
            if (v.kind != Value::Kind::map) return false;
            for (const auto& en : v.entries) {
                if (!Conforms(en.second, *t.elem)) return false;
            }
            return true;
        }
        return false;
    }

private:
    const EvalContext& ctx_;
    // Evaluating the right side of a placement "<dir>" / <source> in an
    // export block, where outputs(..., strip = N) is allowed (DSL-037).
    bool placing_ = false;
    bool asLeft_ = false;
    std::string dir_;

    std::int64_t parseInt(const std::string& digits, Pos pos) const {
        std::int64_t v = 0;
        for (char c : digits) {
            if (v > (INT64_MAX - (c - '0')) / 10) fail(pos, std::format("the number {} is too large", digits));
            v = v * 10 + (c - '0');
        }
        return v;
    }

    Value quantity(const Expr& e) const {
        std::int64_t n = parseInt(e.text, e.pos);
        auto scaled = [&](std::int64_t factor) {
            if (n > INT64_MAX / factor) fail(e.pos, std::format("{} {} is too large", e.text, e.unit));
            return n * factor;
        };
        const std::string& u = e.unit;
        if (u == "B") return Value::Size(n);
        if (u == "KiB") return Value::Size(scaled(1LL << 10));
        if (u == "MiB") return Value::Size(scaled(1LL << 20));
        if (u == "GiB") return Value::Size(scaled(1LL << 30));
        if (u == "TiB") return Value::Size(scaled(1LL << 40));
        if (u == "KB" || u == "MB" || u == "GB" || u == "TB") {
            fail(e.pos, std::format("{} {}: use {} {}iB", e.text, u, e.text, u.substr(0, 1)));
        }
        if (u == "s") return Value::Duration(n);
        if (u == "min") return Value::Duration(scaled(60));
        if (u == "h") return Value::Duration(scaled(3600));
        if (u == "m") fail(e.pos, std::format("{} m: use {} min", e.text, e.text));
        fail(e.pos, std::format("unknown unit {}", u));
    }

    Value lookup(const Expr& e, const Scope& scope) const {
        if (!e.parts.empty()) fail(e.pos, "a name pattern can only name a task");
        if (const Value* v = scope.Find(e.text)) return *v;
        if (auto v = directRead(e, scope)) return *v;
        if (e.text == "config") fail(e.pos, "read a configuration attribute as config.<name>, as config.os");
        readBeforeLet(e.text, e.pos, scope);
        fail(e.pos, std::format("unknown name \"{}\"", e.text));
    }

    // A local read before its let, in its block or a block nested in it
    // (DSL-029): an error naming the local, the read and the let.
    void readBeforeLet(const std::string& name, Pos pos, const Scope& scope) const {
        // A local whose let, before the read, couldn't be evaluated: the
        // let's own error, where the let is (rule 2), not a read before it.
        if (const Scope::FailedLet* f = scope.Failed(name)) {
            throw EvalError{f->why.path, f->why.pos,
                            std::format("{} (the local \"{}\" is read on {} line {} {})", f->why.message, name, ctx_.file, pos.line, f->reader)};
        }
        if (const LetSite* l = scope.Pending(name)) {
            fail(pos, std::format("the local \"{}\" is read before its let, on {} line {}; a local is visible from the statement after its let", name,
                                  l->file, l->pos.line));
        }
    }

    // A comprehension's variable can't hide a local (DSL-029).
    void hidesLocal(const Expr& e, const Scope& scope) const {
        if (const LetSite* l = scope.Local(e.text)) {
            fail(e.pos, std::format("the variable \"{}\" of the comprehension hides the local \"{}\" of {} line {}", e.text, e.text, l->file, l->pos.line));
        }
    }

    // config.<attribute>, with dotted attributes such as board.revision
    // read as one name (DSL-005), and the read recorded (DSL-006).
    Value configRead(const std::string& attr, Pos pos) const {
        if (!ctx_.config) fail(pos, "no configuration applies here");
        auto it = ctx_.config->attrs.find(attr);
        if (it == ctx_.config->attrs.end()) {
            fail(pos, std::format("the configuration \"{}\" has no attribute \"{}\"", ctx_.config->name, attr));
        }
        if (ctx_.config_reads) ctx_.config_reads->insert(attr);
        return it->second;
    }

    // <task>.<artifact>.<field> in a task body: a field of a direct
    // dependency's artifact, with its own type (DSL-009). A dotted task name
    // matches by the longest direct dependency's name. Nothing if e doesn't
    // start with a direct dependency's name, or reads past a field, in
    // which case the expression inside e does.
    std::optional<Value> directRead(const Expr& e, const Scope& scope) const {
        const DirectDeps* dd = ctx_.direct;
        if (!dd) return std::nullopt;
        std::string d = dotted(e);
        if (d.empty()) return std::nullopt;
        std::vector<std::string> parts;
        for (std::size_t k = 0;;) {
            std::size_t dot = d.find('.', k);
            parts.push_back(d.substr(k, dot == std::string::npos ? std::string::npos : dot - k));
            if (dot == std::string::npos) break;
            k = dot + 1;
        }
        if (scope.Find(parts[0])) return std::nullopt;
        auto prefix = [&](std::size_t n) {
            std::string out;
            for (std::size_t k = 0; k < n; ++k) out += (k ? "." : "") + parts[k];
            return out;
        };
        auto names = [](const Value& m) {
            std::string out;
            for (std::size_t k = 0; k < m.entries.size(); ++k) {
                out += std::format("{}\"{}\"", k == 0 ? "" : k + 1 == m.entries.size() ? " and " : ", ", m.entries[k].first);
            }
            return out.empty() ? std::string("none") : out;
        };
        for (std::size_t n = parts.size(); n >= 1; --n) {
            std::string name = prefix(n);
            if (auto t = dd->twice.find(name); t != dd->twice.end()) {
                fail(e.pos, std::format("\"{}\" requires \"{}\" twice, at {}, so {}.<artifact> doesn't name one of them", dd->task, name,
                                        t->second, name));
            }
            auto it = dd->artifacts.find(name);
            if (it == dd->artifacts.end()) continue;
            std::size_t rest = parts.size() - n;
            if (rest > 2) return std::nullopt;
            if (DirectReads* dr = ctx_.direct_reads; dr && rest >= 1) {
                if (!dr->artifact.empty()) dr->reads.push_back(DirectReads::Read{dr->artifact, name, parts[n], ctx_.file, e.pos});
                // Not evaluated yet, as it requires this task back: read
                // again once it is (ENGINE-019).
                if (dr->pending.contains(name)) return Value::List({});
            }
            Value v = it->second;
            if (rest >= 1) {
                const std::string& art = parts[n];
                auto a = std::find_if(v.entries.begin(), v.entries.end(), [&](const auto& en) { return en.first == art; });
                if (a == v.entries.end()) {
                    fail(e.pos, std::format("the dependency \"{}\" of \"{}\" has no artifact \"{}\"; its artifacts are {}", name, dd->task, art,
                                            names(v)));
                }
                v = a->second;
            }
            if (rest == 2) {
                const std::string& field = parts[n + 1];
                auto f = std::find_if(v.entries.begin(), v.entries.end(), [&](const auto& en) { return en.first == field; });
                if (f == v.entries.end()) {
                    fail(e.pos, std::format("the artifact \"{}\" of \"{}\" has no field \"{}\"; its fields are {}", parts[n], name, field,
                                            names(v)));
                }
                v = f->second;
            }
            return v;
        }
        if (dd->task_exists) {
            for (std::size_t n = parts.size(); n >= 1; --n) {
                if (dd->task_exists(prefix(n))) {
                    fail(e.pos, std::format("the task \"{}\" isn't in the requires of \"{}\"; a task reads the artifacts of its direct "
                                            "dependencies only",
                                            prefix(n), dd->task));
                }
            }
        }
        return std::nullopt;
    }

    Value member(const Expr& e, const Scope& scope) {
        // A dotted name, as the param cxx.std, is read as one name (DSL-008).
        const std::string d = dotted(e);
        if (!d.empty() && d.find('$') == std::string::npos) {
            if (const Value* v = scope.Find(d)) return *v;
        }
        if (d.starts_with("config.") && !scope.Find("config")) return configRead(d.substr(7), e.pos);
        // host.<name>: a host program as a tool param's value (DSL-008,
        // DSL-015), where host names nothing else.
        if (d.starts_with("host.") && d.find('.', 5) == std::string::npos && !scope.Find("host")) {
            return Value::HostTool(d.substr(5));
        }
        if (auto v = directRead(e, scope)) return *v;
        // A dotted name none of whose leading parts is a name is unknown as a whole.
        if (const Expr* root = &e; !ctx_.direct) {
            while (root->kind == Expr::Kind::member) root = root->args[0].get();
            bool known = root->kind != Expr::Kind::name || !root->parts.empty() || root->text == "config";
            for (std::size_t dot = d.find('.'); !known && dot != std::string::npos; dot = d.find('.', dot + 1)) {
                known = scope.Find(d.substr(0, dot)) != nullptr;
            }
            if (!known && root->kind == Expr::Kind::name) readBeforeLet(root->text, root->pos, scope);
            if (!known) fail(root->pos, std::format("unknown name \"{}\"", d));
        }
        Value base = Eval(*e.args[0], scope);
        if (base.IsNone()) notNone(base, *e.args[0], std::format("its member .{}", e.text));
        const std::string& m = e.text;
        if (base.kind == Value::Kind::path) {
            // A directory output ends with "/" (DSL-008): it is named by
            // its own name, and its dir is the directory that holds it.
            std::string text = base.text;
            if (!base.producer.empty()) {
                while (text.ends_with("/")) text.pop_back();
            }
            std::string name = baseName(text);
            auto dot = name.rfind('.');
            bool has_ext = dot != std::string::npos && dot > 0;
            if (m == "name") return Value::String(name);
            if (m == "stem") return Value::String(has_ext ? name.substr(0, dot) : name);
            if (m == "ext") return Value::String(has_ext ? name.substr(dot) : std::string());
            // The dir of a path a job produces is the directory that holds
            // it in that job's output, still produced by that job; of a file
            // at the top of the output, the whole output, "" (DSL-002).
            if (m == "dir") {
                if (!base.producer.empty()) return Value::Generated(base.producer, dirOf(text));
                return Value::Path(dirOf(base.text));
            }
            // The place of an element of a layout (DSL-039 rule 4).
            if (m == "place" && base.place && base.place->kind != Placement::Kind::strip) return Value::String(PlaceText(base));
            if (m == "place") {
                fail(e.pos, std::format("{} has no place: place is a member of an element of a layout, as p.place for p in a param of type layout",
                                        FormatExpr(*e.args[0])));
            }
            fail(e.pos, std::format("a path has no member \"{}\"; its members are stem, ext, dir and name, and place of an element of a layout", m));
        }
        if (base.kind == Value::Kind::task) {
            auto r = TaskMember(base, m);  // DSL-038
            if (auto* msg = std::get_if<std::string>(&r)) fail(e.pos, *msg);
            return std::get<Value>(r);
        }
        if (base.kind == Value::Kind::map) {
            for (const auto& en : base.entries) {
                if (en.first == m) return en.second;
            }
            // Dependencies' artifacts are collected over the task's requires
            // entries (DSL-009): with none that has it, an artifact is empty,
            // and so is each of its fields.
            std::string d = dotted(*e.args[0]);
            // A session artifact is read only by the client (ENGINE-016
            // rule 3).
            if (d == "deps" && ctx_.session_deps) {
                if (auto it = ctx_.session_deps->find(m); it != ctx_.session_deps->end()) sessionRead(e, d, m, it->second);
            }
            if (d == "exports" && ctx_.session_own && ctx_.session_own->contains(m)) sessionRead(e, d, m, ctx_.session_task);
            if (d == "deps") return Value::Map({});
            if (d.starts_with("deps.") && d.find('.', 5) == std::string::npos) return Value::List({});
            std::string name = dotted(*e.args[0]);
            fail(e.pos, name.empty() ? std::format("no \"{}\" in the map", m) : std::format("no \"{}\" in \"{}\"", m, name));
        }
        // ${<tool>.<program>}: one of a tool's named programs (DSL-008),
        // symbolic like the tool itself.
        if (base.kind == Value::Kind::placeholder && base.text.starts_with("tool:") && base.text.find('.') == std::string::npos) {
            return Value::Placeholder(base.text + "." + m);
        }
        // A tool param whose value is a host program has no named
        // programs (DSL-008).
        if (base.kind == Value::Kind::placeholder && base.text.starts_with("host.")) {
            fail(e.pos, std::format("{} is the host program \"{}\", which has no named programs; ${{{}.<program>}} names a program of a "
                                    "tool task's bin artifact",
                                    dotted(*e.args[0]).empty() ? std::string("the value") : dotted(*e.args[0]), base.text,
                                    dotted(*e.args[0]).empty() ? std::string("tool") : dotted(*e.args[0])));
        }
        fail(e.pos, std::format("a {} has no members", base.TypeName()));
    }

    // An error for a read of the session artifact name, which owner
    // exports, as <family>.<name> (ENGINE-016 rule 3).
    [[noreturn]] void sessionRead(const Expr& e, const std::string& family, const std::string& name, const std::string& owner) {
        fail(e.pos, SessionReadError(family, name, ctx_.session_task, owner));
    }

    // The dotted name of e, as config.os, or "" if it isn't one.
    static std::string dotted(const Expr& e) {
        if (e.kind == Expr::Kind::name) return e.text;
        if (e.kind == Expr::Kind::member) {
            std::string base = dotted(*e.args[0]);
            return base.empty() ? base : base + "." + e.text;
        }
        return {};
    }

    // v, unless it is none, which only ==, !=, ?? and a condition's branches
    // take (DSL-033): then an error at e naming the use, what.
    Value notNone(Value v, const Expr& e, std::string_view what) const {
        if (!v.IsNone()) return v;
        fail(e.pos, std::format("{} is none, and {} needs a value; test it with != none, or give a fallback with ??", noneName(e), what));
    }

    // How an error names an expression whose value is none.
    static std::string noneName(const Expr& e) {
        if (e.kind == Expr::Kind::none_) return "the value";
        return std::format("the value of {}", FormatExpr(e));
    }

    // none is a reserved word: no variable has that name (DSL-033).
    void reservedVar(const Expr& e) const {
        if (e.text == "none") fail(e.pos, "\"none\" is a reserved word, the literal none, and can't name the variable of a comprehension");
    }

    bool boolOf(const Expr& e, const Scope& scope, const char* what) {
        Value v = notNone(Eval(e, scope), e, what);
        if (v.kind != Value::Kind::boolean) fail(e.pos, std::format("{} needs a bool, found {}", what, v.TypeName()));
        return v.b;
    }

    // A value as part of a string: strings, ints and bools as text; paths
    // and placeholders stay symbolic.
    void appendTo(std::vector<Segment>& segs, const Value& v, Pos pos) const {
        auto text = [&](std::string s) {
            if (!segs.empty() && segs.back().kind == Segment::Kind::text) {
                segs.back().text += s;
            } else if (!s.empty()) {
                segs.push_back(Segment{Segment::Kind::text, std::move(s)});
            }
        };
        switch (v.kind) {
        case Value::Kind::string:
            for (const auto& s : v.segments) {
                if (s.kind == Segment::Kind::text) text(s.text);
                else segs.push_back(s);
            }
            return;
        case Value::Kind::integer: text(std::to_string(v.i)); return;
        case Value::Kind::boolean: text(v.b ? "true" : "false"); return;
        case Value::Kind::path: segs.push_back(Segment{Segment::Kind::path, v.text, v.producer}); return;
        case Value::Kind::placeholder: segs.push_back(Segment{Segment::Kind::placeholder, v.text}); return;
        case Value::Kind::none:
            fail(pos, "the value inserted into the string is none, and a string can't hold none; test it with != none, or give a fallback with ??, "
                      "as ${x ?? \"\"}");
        default: fail(pos, std::format("a {} can't be part of a string", v.TypeName()));
        }
    }

    Value asString(const Value& v) const {
        Value s = Value::String("");
        appendTo(s.segments.Mut(), v, Pos{});
        return s;
    }

    Value interpolate(const std::vector<TemplatePart>& parts, const Scope& scope) {
        Value s = Value::String("");
        for (const auto& p : parts) {
            if (p.expr) {
                Value v = Eval(*p.expr, scope);
                if (v.IsNone()) {
                    fail(p.expr->pos, std::format("the value of ${{{}}} is none, and a string can't hold none; test it with != none, or give a "
                                                  "fallback with ??, as ${{{} ?? \"\"}}",
                                                  FormatExpr(*p.expr), FormatExpr(*p.expr)));
                }
                if (v.kind == Value::Kind::task) fail(p.expr->pos, TaskInString(FormatExpr(*p.expr)));  // DSL-038
                appendTo(s.segments.Mut(), v, p.expr->pos);
            } else if (!p.text.empty()) {
                appendTo(s.segments.Mut(), Value::String(p.text), Pos{});
            }
        }
        return s;
    }

    Value binary(const Expr& e, const Scope& scope) {
        const std::string& op = e.op;
        if (op == "&&") return Value::Bool(boolOf(*e.args[0], scope, "\"&&\"") && boolOf(*e.args[1], scope, "\"&&\""));
        if (op == "||") return Value::Bool(boolOf(*e.args[0], scope, "\"||\"") || boolOf(*e.args[1], scope, "\"||\""));
        // x ?? y (DSL-033): x unless it is none, then y, which is evaluated
        // only then.
        if (op == "??") {
            Value l = Eval(*e.args[0], scope);
            if (!l.IsNone()) return l;
            return Eval(*e.args[1], scope);
        }
        if (op == "==" || op == "!=" || op == "in") return compare(e, scope);
        Value l = [&] {
            // The left side of as in an export block: outputs(<pattern>)
            // there is an error of its own (DSL-037 rule 3).
            const bool wasAs = std::exchange(asLeft_, op == "as");
            struct Restore {
                bool& at;
                bool was;
                ~Restore() { at = was; }
            } restore{asLeft_, wasAs};
            return Eval(*e.args[0], scope);
        }();
        // "<dir>" / <source> places the files of <source> (DSL-037), in
        // an export block, and anywhere else as a layout value, which only
        // a param of type layout takes (DSL-039): its right side may hold
        // outputs(..., strip).
        const bool placement = op == "/" && l.kind == Value::Kind::string;
        const bool wasPlacing = std::exchange(placing_, placement);
        Value r = [&] {
            struct Restore {
                bool& at;
                bool was;
                ~Restore() { at = was; }
            } restore{placing_, wasPlacing};
            return Eval(*e.args[1], scope);
        }();
        // x == none and x != none (DSL-033); any other operation on none is
        // an error.
        if ((op == "==" || op == "!=") && (l.IsNone() || r.IsNone())) return Value::Bool((l.IsNone() && r.IsNone()) == (op == "=="));
        // The error's text is made only for the error: an operator in a
        // rule's for each is evaluated once for each element.
        if (l.IsNone()) notNone(l, *e.args[0], op == "/" ? "the left side of \"/\"" : std::format("\"{}\"", op));
        if (r.IsNone()) notNone(r, *e.args[1], op == "/" ? "the right side of \"/\"" : std::format("\"{}\"", op));
        if (op == "+") {
            // Layout expressions and plain paths combine into one list in
            // an export block (DSL-037).
            if (ctx_.export_block) {
                if (l.kind == Value::Kind::path) l = Value::List({std::move(l)});
                if (r.kind == Value::Kind::path) r = Value::List({std::move(r)});
            }
            if (l.kind != Value::Kind::list || r.kind != Value::Kind::list) {
                fail(e.pos, std::format("\"+\" joins two lists, found {} and {}; strings are joined by interpolation",
                                        l.TypeName(), r.TypeName()));
            }
            // A layout joined with a list is a layout (DSL-039).
            const bool layout = IsLayout(l) || IsLayout(r);
            if (ctx_.joined) l.items = ctx_.joined->Of(l.items, r.items);
            else l.items.Append(r.items);
            if (layout) l.producer = LayoutMark;
            return l;
        }
        // Outside an export block "<dir>" / <source> places only a path or
        // a list (DSL-037 rule 1, DSL-039 rule 2): with a string or any
        // other value on its right, / keeps DSL-002 rule 8's meaning, and
        // its error for a string on the left.
        if (op == "/" && placement && (ctx_.export_block || r.kind == Value::Kind::path || r.kind == Value::Kind::list)) {
            return place(e, l, std::move(r));
        }
        if (op == "/") return below(e, std::move(l), r);
        if (op == "as") return placeAs(e, std::move(l), r);
        fail(e.pos, std::format("unknown operator \"{}\"", op));
    }

    // ==, != and in. An operand that is a single identifier, or such an
    // element of the list written on the right of in, is the value of that
    // name of the other side's enum type, if that is one and lists it
    // (DSL-041 rule 3); else what the name reads.
    Value compare(const Expr& e, const Scope& scope) {
        const std::string& op = e.op;
        auto operand = [&](const Expr& x) {
            const Expr* cur = &x;
            while (cur->kind == Expr::Kind::paren) cur = cur->args[0].get();
            return cur->kind == Expr::Kind::name ? EvalValue(*cur, scope) : Eval(x, scope);
        };
        // The names of the enum type a value is of, or its elements are.
        auto namesOf = [](const Value& v) -> std::shared_ptr<const std::vector<std::string>> {
            if (v.tag && v.tag->names) return v.tag->names;
            if (v.kind == Value::Kind::list) {
                for (const auto& item : v.items) {
                    if (item.tag && item.tag->names) return item.tag->names;
                }
            }
            return nullptr;
        };
        auto resolve = [&](Value& v, const std::shared_ptr<const std::vector<std::string>>& names) {
            if (!v.IsBare()) return;
            if (names && std::find(names->begin(), names->end(), v.tag->bare) != names->end()) {
                v = Value::Enum(v.tag->bare, names);
                return;
            }
            if (!v.tag->unknown.empty()) {
                // A name that the other operand's enum type doesn't list
                // either: the error says which names it has (DSL-041
                // rules 4 and 14).
                std::string msg = v.tag->unknown;
                if (names) msg += std::format(": it isn't a name of {}, the type of the value it is compared with", ValueType::EnumOf(*names).String());
                throw EvalError{v.tag->file, Pos{v.tag->line, v.tag->col}, std::move(msg)};
            }
            v = Unbare(std::move(v));
        };
        Value l = operand(*e.args[0]);
        Value r;
        const Expr* list = e.args[1].get();
        while (list->kind == Expr::Kind::paren) list = list->args[0].get();
        if (op == "in" && list->kind == Expr::Kind::list) {
            std::vector<Value> items;
            for (const auto& a : list->args) items.push_back(notNone(operand(*a), *a, "an element of a list"));
            r = Value::List(std::move(items));
        } else {
            r = operand(*e.args[1]);
        }
        const auto left = namesOf(l);
        if (r.kind == Value::Kind::list && !r.IsBare()) {
            bool bare = false;
            for (const auto& item : r.items) bare = bare || item.IsBare();
            if (bare) {
                for (auto& item : r.items.Mut()) resolve(item, left);
            }
        }
        resolve(r, left);
        resolve(l, namesOf(r));
        // x == none and x != none (DSL-033); any other operation on none is
        // an error.
        if (op != "in" && (l.IsNone() || r.IsNone())) return Value::Bool((l.IsNone() && r.IsNone()) == (op == "=="));
        if (l.IsNone()) notNone(l, *e.args[0], std::format("\"{}\"", op));
        if (r.IsNone()) notNone(r, *e.args[1], std::format("\"{}\"", op));
        // An enum value isn't a string (DSL-041 rule 5).
        auto mixed = [&](const Value& a, const Value& b, Pos pos) {
            if (a.kind != Value::Kind::string || b.kind != Value::Kind::string || a.IsEnum() == b.IsEnum()) return;
            const Value& en = a.IsEnum() ? a : b;
            const Value& str = a.IsEnum() ? b : a;
            const bool named = str.IsPlainString() && std::find(en.tag->names->begin(), en.tag->names->end(), str.Plain()) != en.tag->names->end();
            fail(pos, std::format("\"{}\" compares values of one type, found {} and {}{}", op, a.TypeName(), b.TypeName(),
                                  named ? std::format("; an enum type's value is written as its name, {}, without the quotes", str.Plain())
                                        : std::string()));
        };
        if (op == "in") {
            if (r.kind != Value::Kind::list) fail(e.args[1]->pos, std::format("\"in\" needs a list, found {}", r.TypeName()));
            for (const auto& item : r.items) mixed(l, item, e.pos);
            return Value::Bool(std::find(r.items.begin(), r.items.end(), l) != r.items.end());
        }
        if (l.kind != r.kind) {
            fail(e.pos, std::format("\"{}\" compares values of one type, found {} and {}", op, l.TypeName(), r.TypeName()));
        }
        mixed(l, r, e.pos);
        return Value::Bool((l == r) == (op == "=="));
    }

    // The directory of "<dir>" / <source> or the destination of <source>
    // as "<dest>" (DSL-037 rule 1): a relative /-separated path without a
    // ".." part, with its "." parts dropped; "." is the artifact's root,
    // which only a directory may be.
    std::string placeTarget(const Expr& e, const Value& v, const char* what, bool rootOk) const {
        if (!v.IsPlainString()) fail(e.op_pos, std::format("the {} can't contain placeholders or paths", what));
        const std::string s = v.Plain();
        if (s.empty()) fail(e.op_pos, std::format("the {} is empty: it is a relative path in the artifact, as \"include\"", what));
        if (s.starts_with("/") || s.starts_with("\\") || (s.size() >= 2 && s[1] == ':')) {
            fail(e.op_pos, std::format("the {}, \"{}\", is absolute: it is a relative path in the artifact, as \"include\"", what, s));
        }
        std::string out;
        for (std::size_t k = 0;;) {
            std::size_t slash = s.find('/', k);
            std::string part = s.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
            if (part == "..") fail(e.op_pos, std::format("the {}, \"{}\", has a \"..\" part: it is a path in the artifact", what, s));
            if (!part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
            if (slash == std::string::npos) break;
            k = slash + 1;
        }
        if (out.empty() && !rootOk) fail(e.op_pos, std::format("the {}, \"{}\", is the artifact's root: it names a file or directory in it", what, s));
        return out.empty() ? std::string(".") : out;
    }

    // "<dir>" / <source> in an export block (DSL-037 rules 1 and 2): each
    // path of <source>, a file or directory that a job produces, placed
    // under <dir>, with the strip that outputs(..., strip) gave it.
    // Anywhere else (DSL-039 rules 1 and 2) <source> is any path the task
    // can read, a layout value: a file or directory of the task's own jobs
    // placed as in an export block, any other at its name under <dir>.
    Value place(const Expr& e, const Value& l, Value r) {
        const std::string dir = placeTarget(e, l, "directory on the left of \"/\"", true);
        if (!ctx_.export_block) {
            auto one = [&](Value& v) {
                // A string in a list on the right is a path relative to
                // the file's directory, as list<path> reads it.
                if (v.kind == Value::Kind::string) v = Coerce(std::move(v), ValueType::Of(ValueType::Kind::path), e.args[1]->pos);
                if (v.kind != Value::Kind::path) {
                    fail(e.op_pos, std::format("\"/\" with a string on its left places files, as \"lib\" / tool.lib.files or \"docs\" / glob(\"docs/*.md\"); "
                                               "found {} on its right",
                                               v.TypeName()));
                }
                if (v.place && v.place->kind != Placement::Kind::strip) fail(e.op_pos, std::format("{} is placed already", v.String()));
                const bool own = !v.producer.empty() && ctx_.own_output && ctx_.own_output(v.producer);
                const int strip = v.place ? v.place->strip : own ? 0 : NameStrip(v.text);
                const bool pattern = v.place && v.place->pattern;
                v.place = std::make_shared<const Placement>(Placement{Placement::Kind::under, dir, strip, pattern});
            };
            if (r.kind != Value::Kind::list) r = Value::List({std::move(r)});
            for (auto& item : r.items.Mut()) one(item);
            r.producer = LayoutMark;
            return r;
        }
        auto one = [&](Value& v) {
            if (v.kind != Value::Kind::path || v.producer.empty()) {
                fail(e.op_pos, std::format("\"/\" with a string on its left places files that jobs of the task produce, as \"lib\" / outputs(\"lib/\"); "
                                           "found {}",
                                           v.kind == Value::Kind::path ? "the workspace path " + v.text : v.TypeName()));
            }
            if (v.place && v.place->kind != Placement::Kind::strip) fail(e.op_pos, std::format("{} is placed already", v.String()));
            const int strip = v.place ? v.place->strip : 0;
            const bool pattern = v.place && v.place->pattern;
            v.place = std::make_shared<const Placement>(Placement{Placement::Kind::under, dir, strip, pattern});
        };
        if (r.kind == Value::Kind::list) {
            for (auto& item : r.items.Mut()) one(item);
            return r;
        }
        one(r);
        return r;
    }

    // <source> as "<dest>" in an export block (DSL-037 rule 1): the one
    // file or directory <source> at <dest>.
    // Anywhere else (DSL-039) <source> is any path the task can read, or
    // a string, a path relative to the file's directory, and the value a
    // layout of one element.
    Value placeAs(const Expr& e, Value l, const Value& r) {
        if (l.kind == Value::Kind::list) {
            if (l.items.size() != 1) {
                fail(e.op_pos, std::format("as needs exactly one file or directory on its left, and {} has {}", FormatExpr(*e.args[0]), l.items.size()));
            }
            Value one = l.items[0];
            l = std::move(one);
        }
        if (!ctx_.export_block && l.kind == Value::Kind::string) l = Coerce(std::move(l), ValueType::Of(ValueType::Kind::path), e.args[0]->pos);
        if (l.kind != Value::Kind::path || (ctx_.export_block && l.producer.empty())) {
            fail(e.op_pos, ctx_.export_block ? std::format("as places a file or directory that a job of the task produces; found {}",
                                                           l.kind == Value::Kind::path ? "the workspace path " + l.text : l.TypeName())
                                             : std::format("as places a file or directory, a path; found {}", l.TypeName()));
        }
        if (l.place) fail(e.op_pos, std::format("{} is placed already", l.String()));
        if (r.kind != Value::Kind::string) fail(e.op_pos, std::format("as needs a string on its right, the destination, as \"bin/tool\"; found {}", r.TypeName()));
        l.place = std::make_shared<const Placement>(Placement{Placement::Kind::as, placeTarget(e, r, "destination on the right of as", false), 0});
        if (ctx_.export_block) return l;
        Value out = Value::List({std::move(l)});
        out.producer = LayoutMark;
        return out;
    }

    // p / s (DSL-002): the path below p named by the relative, /-separated
    // string s. A path into a job's output stays one, a workspace path stays
    // a workspace path. Nothing is read: the path needn't exist.
    Value below(const Expr& e, Value l, const Value& r) const {
        if (l.kind != Value::Kind::path) {
            fail(e.op_pos, std::format("\"/\" needs a path on its left, found {}", l.TypeName()));
        }
        if (r.kind != Value::Kind::string) {
            fail(e.op_pos, std::format("\"/\" needs a string on its right, a relative path as in dir / \"include\": expected string, found {}",
                                       r.TypeName()));
        }
        if (!r.IsPlainString()) fail(e.op_pos, "the right side of \"/\" can't contain placeholders or paths");
        const std::string s = r.Plain();
        if (s.empty()) fail(e.op_pos, "the right side of \"/\" is empty: it names a path below the left side, as dir / \"include\"");
        if (s.starts_with("/") || s.starts_with("\\") || (s.size() >= 2 && s[1] == ':')) {
            fail(e.op_pos, std::format("the right side of \"/\", \"{}\", is absolute: it names a path below the left side, as dir / \"include\"", s));
        }
        std::vector<std::string> parts;
        for (std::size_t k = 0;;) {
            std::size_t slash = s.find('/', k);
            std::string part = s.substr(k, slash == std::string::npos ? std::string::npos : slash - k);
            if (part.empty()) fail(e.op_pos, std::format("the right side of \"/\", \"{}\", has an empty part", s));
            if (part == "..") fail(e.op_pos, std::format("the right side of \"/\", \"{}\", has a \"..\" part: \"/\" names a path below its left side", s));
            if (part != ".") parts.push_back(std::move(part));
            if (slash == std::string::npos) break;
            k = slash + 1;
        }
        if (parts.empty()) return l;  // p / "." is p
        std::string rel;
        for (const auto& p : parts) rel += (rel.empty() ? "" : "/") + p;
        if (!l.producer.empty()) {
            // A file or directory inside the producing job's output: a
            // directory output ends with "/" (DSL-008).
            std::string base = l.text;
            if (!base.empty() && !base.ends_with("/")) base += "/";
            return Value::Generated(l.producer, base + rel);
        }
        return Value::Path(l.text.empty() || l.text == "." ? rel : l.text + "/" + rel);
    }

    Value comprehension(const Expr& e, const Scope& scope) {
        hidesLocal(e, scope);
        reservedVar(e);
        Value list = notNone(Eval(*e.args[0], scope), *e.args[0], "\"for\"");
        if (list.kind != Value::Kind::list) fail(e.args[0]->pos, std::format("\"for\" needs a list, found {}", list.TypeName()));
        std::vector<Value> out;
        for (const auto& item : list.items) {
            Scope inner(&scope);
            inner.Set(e.text, item);
            if (e.args[1] && !boolOf(*e.args[1], inner, "\"if\"")) continue;
            out.push_back(notNone(Eval(*e.args[2], inner), *e.args[2], "an element of a list"));
        }
        return Value::List(std::move(out));
    }

    // xs[i] and m[k] (DSL-003).
    Value index(const Expr& e, const Scope& scope) {
        Value c = notNone(Eval(*e.args[0], scope), *e.args[0], "an index");
        Value k = notNone(Eval(*e.args[1], scope), *e.args[1], "an index");
        if (c.kind == Value::Kind::list) {
            if (k.kind != Value::Kind::integer) fail(e.args[1]->pos, std::format("a list's index is an int, found {}", k.TypeName()));
            if (k.i < 0 || static_cast<std::uint64_t>(k.i) >= c.items.size()) {
                fail(e.pos, std::format("the index {} is outside the list, whose length is {}", k.i, c.items.size()));
            }
            return c.items[static_cast<std::size_t>(k.i)];
        }
        if (c.kind == Value::Kind::map) {
            if (!k.IsPlainString()) fail(e.args[1]->pos, std::format("a map's key is a string, found {}", k.TypeName()));
            const std::string key = k.Plain();
            for (const auto& [name, v] : c.entries) {
                if (name == key) return v;
            }
            std::string keys;
            for (const auto& [name, v] : c.entries) keys += (keys.empty() ? "" : ", ") + std::format("\"{}\"", name);
            fail(e.pos, keys.empty() ? std::format("the map has no key \"{}\"; it is empty", key)
                                     : std::format("the map has no key \"{}\"; its keys are {}", key, keys));
        }
        fail(e.args[0]->pos, std::format("only a list or a map can be indexed, found {}", c.TypeName()));
    }

    // {for x in xs if cond: key = value} (DSL-003): its entries ordered by key.
    Value mapComprehension(const Expr& e, const Scope& scope) {
        hidesLocal(e, scope);
        reservedVar(e);
        Value list = notNone(Eval(*e.args[0], scope), *e.args[0], "\"for\"");
        if (list.kind != Value::Kind::list) fail(e.args[0]->pos, std::format("\"for\" needs a list, found {}", list.TypeName()));
        std::vector<std::pair<std::string, Value>> out;
        for (const auto& item : list.items) {
            Scope inner(&scope);
            inner.Set(e.text, item);
            if (e.args[1] && !boolOf(*e.args[1], inner, "\"if\"")) continue;
            Value k = notNone(Eval(*e.args[2], inner), *e.args[2], "a key of a map");
            if (!k.IsPlainString()) fail(e.args[2]->pos, std::format("a map's key is a string, found {}", k.TypeName()));
            std::string key = k.Plain();
            for (const auto& [name, v] : out) {
                if (name == key) fail(e.pos, std::format("the key \"{}\" appears twice", key));
            }
            out.emplace_back(std::move(key), notNone(Eval(*e.args[3], inner), *e.args[3], "a value of a map"));
        }
        std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        return Value::Map(std::move(out));
    }

    // ---- functions

    std::string stringArg(const Value& v, Pos pos, const char* fn) const {
        if (!v.IsPlainString()) fail(pos, std::format("{} needs a string, found {}", fn, v.kind == Value::Kind::string ? "a string with placeholders" : v.TypeName()));
        return v.Plain();
    }

    // cc.<name>(...) or cxx.<name>(...): a check function (DSL-044, CXX-019).
    static bool checkCallee(const Expr& callee) {
        return callee.kind == Expr::Kind::member && callee.parts.empty() && callee.args[0]->kind == Expr::Kind::name &&
               callee.args[0]->parts.empty() && (callee.args[0]->text == "cc" || callee.args[0]->text == "cxx");
    }

    static std::string checkFunctionNames() {
        std::string names;
        const auto fns = CheckFunctions();
        for (std::size_t k = 0; k < fns.size(); ++k) names += std::string(k == 0 ? "" : k + 1 == fns.size() ? " and " : ", ") + std::string(fns[k].name);
        return names;
    }

    std::vector<std::string> checkStrings(const Value& v, Pos pos, const std::string& what) const {
        if (v.kind != Value::Kind::list) fail(pos, std::format("{} is a list of strings, found {}", what, v.TypeName()));
        std::vector<std::string> out;
        for (const auto& item : v.items) {
            if (!item.IsPlainString()) {
                fail(pos, std::format("{} is a list of strings, found {} in it", what, item.kind == Value::Kind::string ? "a string with placeholders" : item.TypeName()));
            }
            out.push_back(item.Plain());
        }
        return out;
    }

    Value check(const Expr& e, const Scope& scope) {
        const Expr& callee = *e.args[0];
        const std::string& prefix = callee.args[0]->text;
        const std::string shown = prefix + "." + callee.text;
        const CheckFunction* fn = FindCheckFunction(callee.text);
        if (!fn) fail(callee.pos, std::format("there is no check function {}; the check functions of cc and cxx are {}", shown, checkFunctionNames()));
        // cc names the checks, so nothing else of the task or rule has that
        // name (CXX-019 rule 1). cxx is a family, which no name can be.
        if (prefix == "cc" && scope.Find("cc")) {
            const LetSite* at = scope.Local("cc");
            if (!at) at = scope.LoopVar("cc");
            fail(callee.pos, std::format("{} is a check function, and cc is also a name here{}: give that one another name", shown,
                                         at ? std::format(", defined in {} line {}", at->file, at->pos.line) : std::string()));
        }
        if (!ctx_.checks) {
            fail(callee.pos, std::format("{} is a check, which needs the configuration of a task instance: a check is called in a task or in a rule, not here", shown));
        }
        CheckCall c;
        c.language = prefix == "cc" ? "c" : "cxx";
        c.function = callee.text;
        c.file = ctx_.file;
        c.pos = callee.args[0]->pos;
        if (e.args.size() - 1 != fn->args) {
            fail(e.pos, std::format("{} takes {} argument{} without a name, found {}", shown, fn->args, fn->args == 1 ? "" : "s", e.args.size() - 1));
        }
        for (std::size_t k = 1; k < e.args.size(); ++k) {
            const Expr& a = *e.args[k];
            Value v = notNone(Eval(a, scope), a, std::format("an argument of {}", shown));
            if (fn->source && v.kind == Value::Kind::path) {
                // The source is a workspace file (CXX-019 rule 10).
                if (!v.producer.empty()) fail(a.pos, std::format("the source of {} is a workspace file, and {} is a file that a job produces", shown, v.text));
                // Its text is the check's source, and its content one of the
                // files the evaluation read (ENGINE-020 rule 2).
                const std::string abs = ctx_.workspace + "/" + v.text;
                auto [bytes, err] = gopp::os::ReadFile(abs);
                if (ctx_.disk) ctx_.disk->Add(DiskRead::Kind::file, abs, DiskAnswer(DiskRead::Kind::file, abs, ctx_.workspace));
                if (ctx_.workspace.empty() || err) fail(a.pos, std::format("the source of {} is a workspace file, and there is no file {}", shown, v.text));
                c.source_path = v.text;
                c.args.emplace_back(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                continue;
            }
            if (!v.IsPlainString()) {
                fail(a.pos, std::format("{} of {} is a string, found {}", k == 1 ? "the first argument" : "the second argument", shown,
                                        v.kind == Value::Kind::string ? "a string with placeholders" : v.TypeName()));
            }
            c.args.push_back(v.Plain());
        }
        const auto standards = CheckStandards(c.language);
        c.std = std::string(standards.front());
        std::set<std::string> seen;
        for (const auto& en : e.entries) {
            if (!seen.insert(en.key).second) fail(en.pos, std::format("{} has the argument {} twice", shown, en.key));
            const std::string what = std::format("{} of {}", en.key, shown);
            if (en.key == "requires") {
                // System libraries, each written syslib.<name>, as in a
                // task's requires (DSL-018): names, not values.
                const Expr* list = en.value.get();
                while (list->kind == Expr::Kind::paren) list = list->args[0].get();
                if (list->kind != Expr::Kind::list) fail(en.value->pos, std::format("{} is a list of system libraries, as [syslib.z]", what));
                for (const auto& item : list->args) {
                    const std::string name = dotted(*item);
                    if (!name.starts_with("syslib.") || name.find('.', 7) != std::string::npos || name.size() == 7 || !item->parts.empty()) {
                        fail(item->pos, std::format("{} takes system libraries only, each written syslib.<name> (DSL-018): a check answers for the toolchain and "
                                                    "its libraries, not for a task",
                                                    what));
                    }
                    c.syslibs.push_back(name.substr(7));
                }
                continue;
            }
            const bool list = en.key == "includes" || en.key == "defines" || en.key == "flags" || en.key == "ldflags";
            if (!list && en.key != "prefix" && en.key != "std") {
                fail(en.pos, std::format("{} has no argument \"{}\"; its named arguments are includes, prefix, defines, flags, std{} and requires", shown,
                                         en.key, fn->links ? ", ldflags" : ""));
            }
            if (en.key == "ldflags" && !fn->links) fail(en.pos, std::format("{} doesn't link, so it takes no ldflags", shown));
            Value v = notNone(Eval(*en.value, scope), *en.value, what);
            if (list) {
                auto strings = checkStrings(v, en.value->pos, what);
                (en.key == "includes" ? c.includes : en.key == "defines" ? c.defines : en.key == "flags" ? c.flags : c.ldflags) = std::move(strings);
                continue;
            }
            if (!v.IsPlainString()) {
                fail(en.value->pos, std::format("{} is a string, found {}", what, v.kind == Value::Kind::string ? "a string with placeholders" : v.TypeName()));
            }
            if (en.key == "prefix") {
                c.prefix = v.Plain();
                continue;
            }
            c.std = v.Plain();
            if (std::find(standards.begin(), standards.end(), c.std) == standards.end()) {
                std::string names;
                for (std::size_t k = 0; k < standards.size(); ++k) names += std::string(k == 0 ? "" : ", ") + std::string(standards[k]);
                fail(en.value->pos, std::format("{} can't be \"{}\"; it is one of {}", what, c.std, names));
            }
        }
        auto r = (*ctx_.checks)(c);
        if (auto* err = std::get_if<std::string>(&r)) fail(callee.pos, *err);
        return std::get<Value>(std::move(r));
    }

    Value call(const Expr& e, const Scope& scope) {
        const Expr& callee = *e.args[0];
        if (checkCallee(callee)) return check(e, scope);
        if (callee.kind != Expr::Kind::name) fail(callee.pos, "only built-in functions can be called");
        const std::string& fn = callee.text;
        std::vector<Value> args;
        std::vector<Pos> pos;
        for (std::size_t k = 1; k < e.args.size(); ++k) {
            args.push_back(notNone(Eval(*e.args[k], scope), *e.args[k], std::format("an argument of {}", fn)));
            pos.push_back(e.args[k]->pos);
        }
        auto arity = [&](std::size_t n) {
            if (args.size() != n) fail(e.pos, std::format("{} takes {} argument{}, found {}", fn, n, n == 1 ? "" : "s", args.size()));
        };
        // Named arguments: only outputs' strip (DSL-037 rule 2), which only
        // matters in a value placed with "/" in an export block.
        std::optional<int> strip;
        for (const auto& en : e.entries) {
            if (fn != "outputs" || en.key != "strip") {
                fail(en.pos, fn == "outputs" ? std::format("outputs has no argument \"{}\"; its named argument is strip", en.key)
                                             : std::format("{} takes no named argument, found {}", fn, en.key));
            }
            if (strip) fail(en.pos, "strip is given twice");
            if (!placing_) {
                fail(en.pos, "strip only applies to a value placed with \"/\" in an export block or a param of type layout, as files = \"lib\" / "
                             "outputs(\"lib/\", strip = 1)");
            }
            Value v = notNone(Eval(*en.value, scope), *en.value, "strip");
            if (v.kind == Value::Kind::integer) {
                if (v.i < 0) fail(en.value->pos, std::format("strip can't be {}: it is at least 0, or \"all\"", v.i));
                strip = static_cast<int>(std::min<std::int64_t>(v.i, 1 << 20));
            } else if (v.IsPlainString() && v.kind == Value::Kind::string && v.Plain() == "all") {
                strip = -1;
            } else {
                fail(en.value->pos, std::format("strip is an int, at least 0, or \"all\"; found {}", v.kind == Value::Kind::string ? "\"" + v.String() + "\"" : v.TypeName()));
            }
        }
        // outputs(<pattern>) with * or ** as the source of a "/" placement in
        // a rule's export block: the files the artifact.layout job finds
        // (DSL-037 rule 3, DSL-031 rule 2); with as, an error.
        if (fn == "outputs" && args.size() == 1 && args[0].IsPlainString() && args[0].Plain().find('*') != std::string::npos &&
            ctx_.placed_pattern && (placing_ || asLeft_)) {
            const std::string pattern = args[0].Plain();
            if (!placing_) {
                fail(e.pos, std::format("as can't place outputs(\"{}\"): a pattern's files are found once its job has run, so it isn't known to be one "
                                        "file or directory; place them with \"/\", as \"lib\" / outputs(\"{}\", strip = \"all\")",
                                        pattern, pattern));
            }
            Value v = ctx_.placed_pattern(pattern, e.pos);
            v.place = std::make_shared<const Placement>(Placement{Placement::Kind::strip, {}, strip.value_or(0), true});
            return Value::List({std::move(v)});  // a list, as outputs() gives
        }
        if (strip) {
            if (!ctx_.functions) fail(e.pos, "outputs names the outputs of the rule's jobs, in a rule's body");
            auto v = ctx_.functions(fn, args, e.pos);
            if (!v) fail(e.pos, "outputs names the outputs of the rule's jobs, in a rule's body");
            auto mark = [&](Value& p) {
                if (p.kind == Value::Kind::path && !p.place) p.place = std::make_shared<const Placement>(Placement{Placement::Kind::strip, {}, *strip});
            };
            if (v->kind == Value::Kind::list) {
                for (auto& item : v->items.Mut()) mark(item);
            } else {
                mark(*v);
            }
            return *v;
        }
        // An enum value isn't a string (DSL-041 rule 5): a function takes
        // its name inserted into one.
        for (std::size_t k = 0; k < args.size(); ++k) {
            if (args[k].IsEnum()) {
                fail(pos[k], std::format("{} takes a string here, found {}; insert the value into a string for its name, as \"${{...}}\"", fn,
                                         args[k].TypeName()));
            }
        }
        auto listArg = [&](std::size_t k) -> const Value& {
            if (args[k].kind != Value::Kind::list) fail(pos[k], std::format("{} needs a list, found {}", fn, args[k].TypeName()));
            return args[k];
        };
        if (ctx_.functions) {
            if (auto v = ctx_.functions(fn, args, e.pos)) return *v;
        }
        if (fn == "glob") return glob(args, pos, e.pos);
        if (fn == "join") {
            arity(2);
            std::string sep = stringArg(args[1], pos[1], "join");
            std::string out;
            const Value& l = listArg(0);
            for (std::size_t k = 0; k < l.items.size(); ++k) {
                if (k) out += sep;
                out += stringArg(l.items[k], pos[0], "join");
            }
            return Value::String(out);
        }
        if (fn == "replace") {
            arity(3);
            std::string s = stringArg(args[0], pos[0], "replace"), from = stringArg(args[1], pos[1], "replace"),
                        to = stringArg(args[2], pos[2], "replace");
            if (from.empty()) fail(pos[1], "replace can't replace an empty string");
            std::string out;
            std::size_t k = 0;
            for (std::size_t hit; (hit = s.find(from, k)) != std::string::npos; k = hit + from.size()) {
                out += s.substr(k, hit - k) + to;
            }
            return Value::String(out + s.substr(k));
        }
        if (fn == "starts_with" || fn == "ends_with") {
            arity(2);
            std::string s = stringArg(args[0], pos[0], fn.c_str()), p = stringArg(args[1], pos[1], fn.c_str());
            return Value::Bool(fn == "starts_with" ? s.starts_with(p) : s.ends_with(p));
        }
        if (fn == "split") {
            arity(2);
            std::string s = stringArg(args[0], pos[0], "split"), sep = stringArg(args[1], pos[1], "split");
            if (sep.empty()) fail(pos[1], "split needs a non-empty separator");
            std::vector<Value> out;
            std::size_t k = 0;
            for (std::size_t hit; (hit = s.find(sep, k)) != std::string::npos; k = hit + sep.size()) {
                out.push_back(Value::String(s.substr(k, hit - k)));
            }
            out.push_back(Value::String(s.substr(k)));
            return Value::List(std::move(out));
        }
        if (fn == "filter_ext") {
            arity(2);
            std::string ext = stringArg(args[1], pos[1], "filter_ext");
            std::vector<Value> out;
            for (const auto& item : listArg(0).items) {
                std::string name = item.kind == Value::Kind::path ? item.text : stringArg(item, pos[0], "filter_ext");
                if (name.ends_with(ext)) out.push_back(item);
            }
            return Value::List(std::move(out));
        }
        if (fn == "unique") {
            arity(1);
            std::vector<Value> out;
            for (const auto& item : listArg(0).items) {
                if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
            }
            return Value::List(std::move(out));
        }
        if (fn == "sorted") {
            arity(1);
            std::vector<Value> out = listArg(0).items;
            for (const auto& item : out) {
                bool ok = item.kind == Value::Kind::path || item.kind == Value::Kind::integer || item.IsPlainString();
                if (!ok || item.kind != out.front().kind) fail(pos[0], "sorted needs a list of strings, paths or ints of one type");
            }
            std::stable_sort(out.begin(), out.end(), [](const Value& a, const Value& b) {
                if (a.kind == Value::Kind::integer) return a.i < b.i;
                return (a.kind == Value::Kind::path ? a.text : a.Plain()) < (b.kind == Value::Kind::path ? b.text : b.Plain());
            });
            return Value::List(std::move(out));
        }
        fail(callee.pos, std::format("unknown function \"{}\"; the built-in functions are glob, join, replace, "
                                     "starts_with, ends_with, split, filter_ext, unique and sorted",
                                     fn));
    }

    // glob(patterns...): the files under the workspace that match, sorted,
    // without following symbolic links (DSL-003).
    Value glob(const std::vector<Value>& args, const std::vector<Pos>& pos, Pos callPos) {
        if (args.empty()) fail(callPos, "glob takes at least one pattern");
        std::set<std::string> found;
        for (std::size_t k = 0; k < args.size(); ++k) {
            std::string pat = stringArg(args[k], pos[k], "glob");
            auto norm = ResolvePath(dir_, pat);
            if (!norm) fail(pos[k], std::format("the pattern \"{}\" points outside the workspace", pat));
            std::vector<std::string> matches = GlobMatches(ctx_.workspace, *norm);
            if (ctx_.disk) ctx_.disk->Add(DiskRead::Kind::glob, *norm, GlobAnswer(matches));
            if (ctx_.globs) ctx_.globs->push_back(GlobRecord{*norm, matches});
            found.insert(matches.begin(), matches.end());
        }
        std::vector<Value> out;
        for (const auto& m : found) out.push_back(Value::Path(m));
        return Value::List(std::move(out));
    }

};

}  // namespace

std::variant<ValueType, EvalError> TypeFromAst(const Type& t, const std::string& file, const std::string& param, bool rule_param,
                                               bool optional_ok, bool class_param) {
    using K = ValueType::Kind;
    // list<task> is a type of a class's params only, and task isn't a type
    // on its own (DSL-038).
    if (t.name == "task") {
        return EvalError{file, t.pos,
                         "task isn't a type on its own: a class's param holds task references as list<task>, as param deps: list<task> = []"};
    }
    if (t.name == "list" && t.args.size() == 1 && t.args[0].name == "task") {
        if (!t.args[0].args.empty()) return EvalError{file, t.args[0].pos, "task takes no type arguments"};
        if (t.optional || t.args[0].optional) {
            return EvalError{file, t.pos, std::format("{} can't be optional: a list<task> that may be empty is written as one", FormatType(t))};
        }
        if (!class_param) {
            return EvalError{file, t.pos,
                             param.empty() ? std::string("list<task> is a type of class params only, as param deps: list<task> = [] in a class")
                                           : std::format("the param \"{}\" has the type list<task>, and list<task> is a type of class params only, as "
                                                         "param deps: list<task> = [] in a class",
                                                         param)};
        }
        return ValueType::ListOf(ValueType::Of(K::task));
    }
    // T? (DSL-033): the type of a param or a let only, and of no list's
    // elements or map's values.
    if (t.optional) {
        const std::string written = FormatType(t);
        if (t.name == "list" || t.name == "map") {
            return EvalError{file, t.pos,
                             std::format("{} can't be optional: a list or a map that may be empty is written as one, and T? is a type of a "
                                         "string, bool, int, size, duration or path",
                                         written)};
        }
        if (!optional_ok) {
            return EvalError{file, t.pos,
                             std::format("the optional type {} is allowed only as the type of a param or a let, not here", written)};
        }
        Type inner = t;
        inner.optional = false;
        auto r = TypeFromAst(inner, file, param, rule_param, false);
        if (auto* e = std::get_if<EvalError>(&r)) return *e;
        return ValueType::Optional(std::get<ValueType>(r));
    }
    // An optional element or value type (DSL-033), named with the whole type.
    for (const auto& a : t.args) {
        if (a.optional && (t.name == "list" || t.name == "map")) {
            return EvalError{file, t.pos,
                             std::format("the type {} has an optional {} type, {}: T? is the type of a param or a let, never of a {}'s {}",
                                         FormatType(t), t.name == "list" ? "element" : "value", FormatType(a), t.name,
                                         t.name == "list" ? "elements" : "values")};
        }
    }
    // enum { a, b, ... } (DSL-041 rule 2): at least one name, each an
    // identifier that isn't a reserved word, none twice.
    if (t.is_enum) {
        if (t.names.empty()) return EvalError{file, t.pos, "the type enum {} lists no name: an enum type lists its values, as enum { debug, release }"};
        std::vector<std::string> names;
        for (const auto& n : t.names) {
            auto identifier = [](const std::string& s) {
                if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
                return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
            };
            if (n.quoted || !identifier(n.text)) {
                return EvalError{file, t.pos,
                                 std::format("{} can't be a name of an enum type: a name is an identifier, a letter or _ followed by letters, digits "
                                             "and _; a param with such values is a string with allowed values, as string in [\"{}\"]",
                                             n.quoted ? "\"" + n.text + "\"" : "\"" + n.text + "\"", n.text)};
            }
            if (n.text == "none" || n.text == "true" || n.text == "false") {
                return EvalError{file, t.pos, std::format("\"{}\" is a reserved word and can't be a name of an enum type", n.text)};
            }
            if (std::find(names.begin(), names.end(), n.text) != names.end()) {
                return EvalError{file, t.pos, std::format("the enum type lists \"{}\" twice", n.text)};
            }
            names.push_back(n.text);
        }
        return ValueType::EnumOf(std::move(names));
    }
    // tool is the type of a rule's params only (DSL-008).
    if (t.name == "tool") {
        if (!t.args.empty()) return EvalError{file, t.pos, "tool takes no type arguments"};
        if (!rule_param) {
            return EvalError{file, t.pos,
                             param.empty() ? std::string("tool is the type of a rule's params only, as param protoc: tool = host.protoc; it isn't the "
                                                         "element type of a list or a map")
                                           : std::format("the param \"{}\" has the type tool, which only a rule's params have, as param protoc: "
                                                         "tool = host.protoc",
                                                         param)};
        }
        return ValueType::Of(K::tool);
    }
    // layout is the type of a rule's params only (DSL-039).
    if (t.name == "layout") {
        if (!t.args.empty()) return EvalError{file, t.pos, "layout takes no type arguments"};
        if (!rule_param) {
            return EvalError{file, t.pos,
                             param.empty() ? std::string("layout is the type of a rule's params only, as param files: layout = []; it isn't the "
                                                         "element type of a list or a map")
                                           : std::format("the param \"{}\" has the type layout, which only a rule's params have, as param files: "
                                                         "layout = []",
                                                         param)};
        }
        return ValueType::Of(K::layout);
    }
    auto none = [&](K k) -> std::variant<ValueType, EvalError> {
        if (!t.args.empty()) return EvalError{file, t.pos, std::format("{} takes no type arguments", t.name)};
        return ValueType::Of(k);
    };
    if (t.name == "string") return none(K::string);
    if (t.name == "bool") return none(K::boolean);
    if (t.name == "int") return none(K::integer);
    if (t.name == "size") return none(K::size);
    if (t.name == "duration") return none(K::duration);
    if (t.name == "path") return none(K::path);
    if (t.name == "list") {
        if (t.args.size() != 1) return EvalError{file, t.pos, "list takes one type argument, as list<path>"};
        auto e = TypeFromAst(t.args[0], file);
        if (auto* err = std::get_if<EvalError>(&e)) return *err;
        return ValueType::ListOf(std::get<ValueType>(e));
    }
    if (t.name == "map") {
        if (t.args.size() != 2 || t.args[0].name != "string" || !t.args[0].args.empty()) {
            return EvalError{file, t.pos, "map takes a string key and a value type, as map<string, int>"};
        }
        auto e = TypeFromAst(t.args[1], file);
        if (auto* err = std::get_if<EvalError>(&e)) return *err;
        return ValueType::MapOf(std::get<ValueType>(e));
    }
    return EvalError{file, t.pos,
                     std::format("unknown type \"{}\"; the types are string, bool, int, size, duration, path, list<T>, "
                                 "map<string, T> and enum {{ a, b }}, and a rule's params also tool and layout",
                                 t.name)};
}

bool IsTaskList(const ValueType& t) { return t.kind == ValueType::Kind::list && t.elem && t.elem->kind == ValueType::Kind::task; }

bool IsTaskEntry(const Expr& e) {
    switch (e.kind) {
    case Expr::Kind::name:
    case Expr::Kind::member:
    case Expr::Kind::at_config:
    case Expr::Kind::binding:
    case Expr::Kind::private_: return true;
    default: return false;
    }
}

std::pair<std::string, Pos> TaskSite(const Value& v) {
    if (v.kind != Value::Kind::task || v.segments.empty()) return {};
    const Segment& s = v.segments.front();
    Pos pos;
    if (auto colon = s.producer.find(':'); colon != std::string::npos) {
        pos.line = std::stoi(s.producer.substr(0, colon));
        pos.col = std::stoi(s.producer.substr(colon + 1));
    }
    return {s.text, pos};
}

std::string TaskInString(const std::string& expr) {
    return std::format("{} is a task reference, which can't be part of a string; use its name, as ${{{}.name}}", expr, expr);
}

std::variant<Value, std::string> TaskMember(const Value& v, const std::string& m) {
    if (m == "name") return Value::String(v.text);
    if (m == "config") return v.producer.empty() ? Value::None() : Value::String(v.producer);
    if (m == "private") return Value::Bool(v.b);
    if (m == "params") {
        std::vector<std::pair<std::string, Value>> out;
        for (const auto& [k, b] : v.entries) {
            // As a request writes a param's value (DSL-004).
            std::string text = b.IsPlainString() ? b.Plain() : b.kind == Value::Kind::path ? b.text : b.String();
            out.emplace_back(k, Value::String(std::move(text)));
        }
        std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        return Value::Map(std::move(out));
    }
    return std::format("a task reference has no member \"{}\"; its members are name, config, private and params", m);
}

std::string SessionReadError(const std::string& family, const std::string& name, const std::string& reader, const std::string& owner) {
    const std::string by = reader.empty() ? std::string() : std::format(" in the task \"{}\"", reader);
    return std::format("{}.{}{} reads \"{}\", a session artifact of the task \"{}\", which no job reads: a session artifact is read only by the "
                       "client",
                       family, name, by, name, owner);
}

std::variant<Value, EvalError> Evaluate(const Expr& e, const Scope& scope, const EvalContext& ctx,
                                        const std::optional<ValueType>& expected) {
    try {
        Evaluator ev(ctx);
        // A list<task>'s entries are task references (DSL-038).
        // Where an enum type is expected, or the type is known only later,
        // a single identifier keeps its name (DSL-041 rule 3).
        const bool names = ctx.bare_names || (expected && HasEnum(*expected));
        Value v = expected && IsTaskList(*expected) ? ev.EvalTasks(e, scope) : names ? ev.EvalValue(e, scope) : ev.Eval(e, scope);
        if (expected) v = ev.Coerce(std::move(v), *expected, e.pos);
        return v;
    } catch (const EvalError& err) {
        return err;
    }
}

bool HasEnum(const ValueType& t) {
    if (t.kind == ValueType::Kind::enum_) return true;
    return t.elem && HasEnum(*t.elem);
}

std::string EnumNames(const ValueType& t) {
    std::string s;
    for (std::size_t k = 0; t.names && k < t.names->size(); ++k) s += (k ? ", " : "") + (*t.names)[k];
    return s;
}

std::optional<EnumMisfit> FindEnumMisfit(const Value& v, const ValueType& t) {
    if (t.kind == ValueType::Kind::enum_) {
        if (v.IsBare()) {
            if (t.HasName(v.tag->bare)) return std::nullopt;
            if (!v.tag->unknown.empty()) return EnumMisfit{v.tag->bare, EnumNames(t), v.tag->file, Pos{v.tag->line, v.tag->col}};
        }
        if (v.IsEnum() && !t.HasName(v.Plain())) {
            if (v.IsBare()) return EnumMisfit{v.Plain(), EnumNames(t), v.tag->file, Pos{v.tag->line, v.tag->col}};
            return EnumMisfit{v.Plain(), EnumNames(t), {}, std::nullopt};
        }
        return std::nullopt;
    }
    if (!t.elem || !HasEnum(*t.elem) || v.IsBare()) return std::nullopt;
    if (t.kind == ValueType::Kind::list && v.kind == Value::Kind::list) {
        for (const auto& item : v.items) {
            if (auto m = FindEnumMisfit(item, *t.elem)) return m;
        }
    }
    if (t.kind == ValueType::Kind::map && v.kind == Value::Kind::map) {
        for (const auto& en : v.entries) {
            if (auto m = FindEnumMisfit(en.second, *t.elem)) return m;
        }
    }
    return std::nullopt;
}

EvalError EnumMisfitError(const EnumMisfit& m, const std::string& what, const std::string& file, Pos pos) {
    return EvalError{m.pos && !m.file.empty() ? m.file : file, m.pos ? *m.pos : pos, std::format("{} can't be {}; it is one of {}", what, m.name, m.names)};
}

Value EnumValues(const ValueType& t) {
    std::vector<Value> values;
    for (std::size_t k = 0; t.names && k < t.names->size(); ++k) values.push_back(Value::Enum((*t.names)[k], t.names));
    return Value::List(std::move(values));
}

std::span<const CheckFunction> CheckFunctions() {
    using R = CheckFunction::Result;
    static constexpr CheckFunction fns[] = {
        {"has_header", 1, R::boolean},
        {"check_header", 1, R::boolean},
        {"has_header_symbol", 2, R::boolean},
        {"has_function", 1, R::boolean, true},
        {"has_type", 1, R::boolean},
        {"has_member", 2, R::boolean},
        {"sizeof", 1, R::integer},
        {"alignment", 1, R::integer},
        {"endian", 0, R::string},
        {"compiles", 1, R::boolean, false, true},
        {"links", 1, R::boolean, true, true},
        {"has_argument", 1, R::boolean},
        {"has_link_argument", 1, R::boolean, true},
        {"has_library", 1, R::boolean, true},
    };
    return fns;
}

const CheckFunction* FindCheckFunction(std::string_view name) {
    for (const auto& f : CheckFunctions()) {
        if (f.name == name) return &f;
    }
    return nullptr;
}

std::span<const std::string_view> CheckStandards(std::string_view language) {
    // As cxx.c_std and cxx.std of the builtin rules, their defaults first.
    static constexpr std::string_view c[] = {"c17", "c11", "c23"};
    static constexpr std::string_view cxx[] = {"c++20", "c++17", "c++23", "c++26"};
    if (language == "c") return c;
    return cxx;
}

std::string CheckCall::Shown() const {
    auto quoted = [](const std::string& s) {
        std::string out = "\"";
        for (char ch : s) {
            if (ch == '"' || ch == '\\') out += std::string("\\") + ch;
            else if (ch == '\n') out += "\\n";
            else if (ch == '\t') out += "\\t";
            else out += ch;
        }
        return out + "\"";
    };
    auto list = [&](const std::vector<std::string>& xs) {
        std::string out = "[";
        for (std::size_t k = 0; k < xs.size(); ++k) out += (k ? ", " : "") + quoted(xs[k]);
        return out + "]";
    };
    std::vector<std::string> parts;
    for (const auto& a : args) {
        if (!source_path.empty() && &a == &args.front()) {
            parts.push_back(source_path);
            continue;
        }
        // A source's text is shown by its start.
        const CheckFunction* fn = FindCheckFunction(function);
        parts.push_back(fn && fn->source && a.size() > 60 ? quoted(a.substr(0, 57) + "...") : quoted(a));
    }
    if (!includes.empty()) parts.push_back("includes = " + list(includes));
    if (!prefix.empty()) parts.push_back("prefix = " + quoted(prefix));
    if (!defines.empty()) parts.push_back("defines = " + list(defines));
    if (!flags.empty()) parts.push_back("flags = " + list(flags));
    if (!ldflags.empty()) parts.push_back("ldflags = " + list(ldflags));
    if (std != CheckStandards(language).front()) parts.push_back("std = " + quoted(std));
    if (!syslibs.empty()) {
        std::string out = "requires = [";
        for (std::size_t k = 0; k < syslibs.size(); ++k) out += std::string(k ? ", " : "") + "syslib." + syslibs[k];
        parts.push_back(out + "]");
    }
    std::string out = std::string(language == "c" ? "cc." : "cxx.") + function + "(";
    for (std::size_t k = 0; k < parts.size(); ++k) out += (k ? ", " : "") + parts[k];
    return out + ")";
}

bool IsCheckCall(const Expr& e) {
    return e.kind == Expr::Kind::call && !e.args.empty() && e.args[0] && e.args[0]->kind == Expr::Kind::member && e.args[0]->parts.empty() &&
           !e.args[0]->args.empty() && e.args[0]->args[0] && e.args[0]->args[0]->kind == Expr::Kind::name && e.args[0]->args[0]->parts.empty() &&
           (e.args[0]->args[0]->text == "cc" || e.args[0]->args[0]->text == "cxx");
}

namespace {

void literalChecksIn(const Expr& e, const EvalContext& ctx, std::vector<CheckCall>& out) {
    if (IsCheckCall(e)) {
        // Evaluated with no name to read: only a call whose arguments are
        // literals gives one, and the others are left for the evaluation.
        std::optional<CheckCall> found;
        EvalContext c = ctx;
        c.checks = std::make_shared<const Checker>([&](const CheckCall& call) -> std::variant<Value, std::string> {
            found = call;
            return Value::Bool(false);
        });
        c.disk = nullptr;
        c.globs = nullptr;
        c.config = nullptr;
        c.config_reads = nullptr;
        c.direct = nullptr;
        c.direct_reads = nullptr;
        c.functions = nullptr;
        c.joined = nullptr;
        Scope none;
        (void)Evaluate(e, none, c);
        if (found) out.push_back(std::move(*found));
        return;
    }
    for (const auto& a : e.args) {
        if (a) literalChecksIn(*a, ctx, out);
    }
    for (const auto& en : e.entries) {
        if (en.value) literalChecksIn(*en.value, ctx, out);
    }
    for (const auto& p : e.parts) {
        if (p.expr) literalChecksIn(*p.expr, ctx, out);
    }
}

}  // namespace

void LiteralChecks(const Stmt& s, const EvalContext& ctx, std::vector<CheckCall>& out) {
    for (const ExprPtr* e : {&s.label, &s.base, &s.allowed, &s.value}) {
        if (*e) literalChecksIn(**e, ctx, out);
    }
    if (s.body) LiteralChecks(s.body->stmts, ctx, out);
    for (const auto& c : s.cases) {
        for (const auto& v : c.values) {
            if (v) literalChecksIn(*v, ctx, out);
        }
        LiteralChecks(c.body.stmts, ctx, out);
    }
}

void LiteralChecks(const std::vector<Stmt>& stmts, const EvalContext& ctx, std::vector<CheckCall>& out) {
    for (const auto& s : stmts) LiteralChecks(s, ctx, out);
}

EvalError EnumWithAllowed(const std::string& file, Pos pos) {
    return EvalError{file, pos, "an enum type lists its values, and takes no list of allowed values: remove the in [...]"};
}

std::variant<Value, EvalError> EvaluateFor(const Expr& e, const Scope& scope, const EvalContext& ctx, const ValueType& t, const std::string& what) {
    if (!HasEnum(t) || IsTaskList(t)) return Evaluate(e, scope, ctx, t);
    EvalContext names = ctx;
    names.bare_names = true;
    auto r = Evaluate(e, scope, names);
    if (auto* err = std::get_if<EvalError>(&r)) return *err;
    if (auto m = FindEnumMisfit(std::get<Value>(r), t)) return EnumMisfitError(*m, what, ctx.file, e.pos);
    return Coerce(std::get<Value>(std::move(r)), t, e.pos, ctx);
}

std::variant<Value, EvalError> Coerce(Value v, const ValueType& t, Pos pos, const EvalContext& ctx) {
    try {
        return Evaluator(ctx).Coerce(std::move(v), t, pos);
    } catch (const EvalError& err) {
        return err;
    }
}

namespace {

std::string dottedName(const Expr& e) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
    if (e.kind == Expr::Kind::member) {
        std::string base = dottedName(*e.args[0]);
        return base.empty() ? base : base + "." + e.text;
    }
    return {};
}

// "a", "b" or "c".
std::string oneOf(const std::vector<Value>& values) {
    std::string s;
    for (std::size_t k = 0; k < values.size(); ++k) {
        if (k) s += k + 1 == values.size() ? " or " : ", ";
        s += values[k].String();
    }
    return s;
}

}  // namespace

namespace {
std::string subjectType(const std::shared_ptr<const std::vector<std::string>>& names) {
    ValueType t = ValueType::Of(ValueType::Kind::enum_);
    t.names = names;
    return t.String();
}
}  // namespace

std::variant<const Body*, EvalError> MatchSwitch(const Stmt& s, const Scope& scope, const EvalContext& ctx) {
    auto r = Evaluate(*s.value, scope, ctx);
    if (auto* e = std::get_if<EvalError>(&r)) return *e;
    const Value& subject = std::get<Value>(r);

    // The values the subject can have, where Jolt knows them.
    std::string name = dottedName(*s.value);
    std::optional<std::vector<Value>> possible;
    auto strings = [](const std::vector<std::string>& v) {
        std::vector<Value> out;
        for (const auto& x : v) out.push_back(Value::String(x));
        return out;
    };
    if (!scope.Find("config") && name == "config.os") possible = strings(KnownOses());
    else if (!scope.Find("config") && name == "config.arch") possible = strings(KnownArches());
    else if (!scope.Find("config") && name == "config.toolchain") possible = strings(KnownToolchains());
    else if (subject.kind == Value::Kind::boolean) possible = std::vector{Value::Bool(true), Value::Bool(false)};
    else if (!name.empty()) {  // a param, also a dotted one as cxx.shared (DSL-008)
        if (const auto* a = scope.Allowed(name)) possible = *a;
    }
    // A subject of an enum type has its type's names (DSL-041 rule 7): the
    // case values are names of it, written bare.
    std::shared_ptr<const std::vector<std::string>> names;
    if (subject.IsEnum()) names = subject.tag->names;
    else if (possible && !possible->empty() && possible->front().IsEnum()) names = possible->front().tag->names;
    if (names) {
        possible = std::vector<Value>{};
        for (const auto& n : *names) possible->push_back(Value::Enum(n, names));
    }
    // A param with a range: the ints within it (DSL-043 rule 9).
    const IntRange* range = name.empty() ? nullptr : scope.Range(name);
    // For an error only: a switch in a for each is matched once for each
    // element.
    auto what = [&] { return name.empty() ? FormatExpr(*s.value) : name; };

    const Body* match = nullptr;
    const Body* fallback = nullptr;
    struct Seen {
        Value value;
        std::size_t index;  // of its case
        Pos pos;            // of its case
    };
    std::vector<Seen> seen;
    for (std::size_t k = 0; k < s.cases.size(); ++k) {
        const auto& c = s.cases[k];
        if (c.is_default) {
            if (!fallback) fallback = &c.body;
            continue;
        }
        for (const auto& ve : c.values) {
            std::variant<Value, EvalError> cv;
            if (names && ve->kind == Expr::Kind::name && ve->parts.empty()) {
                cv = Value::Enum(ve->text, names);  // one of the names or not, checked below
            } else if (ve->kind == Expr::Kind::name) {
                return EvalError{ctx.file, ve->pos,
                                 std::format("the case {} is a name, and {} isn't of an enum type: its case values are literal values, a string, a number, true or "
                                             "false",
                                             ve->text, what())};
            } else {
                cv = Evaluate(*ve, Scope(), ctx);
            }
            if (auto* e = std::get_if<EvalError>(&cv)) return *e;
            const Value& v = std::get<Value>(cv);
            if (names && !v.IsEnum()) {
                const bool named = v.kind == Value::Kind::string && v.IsPlainString() && std::find(names->begin(), names->end(), v.Plain()) != names->end();
                return EvalError{ctx.file, ve->pos,
                                 std::format("the case {} is a {}, and {} is an {}{}", v.String(), v.TypeName(), what(), subjectType(names),
                                             named ? std::format(": write {} without the quotes", v.Plain()) : std::string())};
            }
            if (possible && std::find(possible->begin(), possible->end(), v) == possible->end()) {
                return EvalError{ctx.file, ve->pos, std::format("the case {} can never apply: {} is {}", v.String(), what(), oneOf(*possible))};
            }
            if (range && (v.kind != Value::Kind::integer || !range->Contains(v.i))) {
                return EvalError{ctx.file, ve->pos, std::format("the case {} can never apply: {} is {}", v.String(), what(), range->Words())};
            }
            for (const auto& o : seen) {
                if (o.index != k && o.value == v) {
                    return EvalError{ctx.file, ve->pos, std::format("{} is in two cases of the switch, on line {} and line {}", v.String(), o.pos.line, c.pos.line)};
                }
            }
            seen.push_back(Seen{v, k, c.pos});
            if (!match && v == subject) match = &c.body;
        }
    }
    return match ? match : fallback;
}

}  // namespace jolt::dsl

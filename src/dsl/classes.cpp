#include "dsl/classes.hpp"

#include "dsl/eval.hpp"
#include "dsl/lexer.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <map>
#include <set>

namespace jolt::dsl {

namespace {

struct Fail {
    Error err;
};

std::string dottedName(const Expr& e) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
    if (e.kind == Expr::Kind::member) {
        std::string base = dottedName(*e.args[0]);
        return base.empty() ? base : base + "." + e.text;
    }
    return {};
}

std::string joined(const std::vector<std::string>& parts, std::size_t from = 0) {
    std::string s;
    for (std::size_t k = from; k < parts.size(); ++k) s += (k > from ? "." : "") + parts[k];
    return s;
}

// A value written in a use class block, for one param.
struct UsePiece {
    std::string name;
    ValuePiece piece;
};

// A statement of a component or class with the cases of switches it is in
// (DSL-013).
struct Guarded {
    const Stmt* stmt;
    std::vector<Guard> guards;
    std::vector<const Stmt*> lets{};  // the lets before it in its blocks (DSL-029)
};

using Lets = std::vector<const Stmt*>;

// The variables of the for each loops around a statement of a class, each
// with its element (DSL-038).
using LoopVars = std::vector<std::pair<std::string, Value>>;

// The names an expression may read: its names and dotted names, also in
// its strings' ${...}.
void namesIn(const Expr& e, std::set<std::string>& out) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) out.insert(e.text);
    if (e.kind == Expr::Kind::member) {
        if (std::string d = dottedName(e); !d.empty()) out.insert(d);
    }
    for (const auto& p : e.parts) {
        if (p.expr) namesIn(*p.expr, out);
    }
    for (const auto& a : e.args) {
        if (a) namesIn(*a, out);
    }
    for (const auto& en : e.entries) {
        if (en.value) namesIn(*en.value, out);
    }
}

// The lets of a block's statements; a second let of a name is an error
// naming both (DSL-029).
Lets blockLets(const std::vector<Stmt>& stmts, const std::string& file) {
    Lets out;
    for (const auto& s : stmts) {
        if (s.kind != Stmt::Kind::let_) continue;
        for (const Stmt* l : out) {
            if (l->name == s.name) {
                throw Fail{Error{file, s.pos,
                                 std::format("the local \"{}\" is defined twice in one block, on {} line {} and line {}", s.name, file, l->pos.line,
                                             s.pos.line)}};
            }
        }
        out.push_back(&s);
    }
    return out;
}

// A let's name that is also a name the block can read is an error (DSL-029).
void checkLetName(const Stmt& s, const std::string& file, const std::string& what) {
    if (what.empty()) return;
    throw Fail{Error{file, s.pos, std::format("the local \"{}\" has the name of {}, which the block can read; give the local another name", s.name, what)}};
}

class Expander {
public:
    Expander(const ComponentDef& c, const ClassLookup& classes) : c_(c), classes_(classes) {}

    std::vector<TaskDef> Run() {
        std::vector<Guarded> uses, extensions, files;
        std::vector<std::pair<std::string, Pos>> written;  // component values, in order
        collect(c_.stmt->body->stmts, {}, uses, extensions, files, written, {}, {});
        std::vector<Guarded> presets = std::move(presets_);

        // Each class gets the component's values and its own use block
        // only, so the order of the use lines doesn't matter.
        for (const auto& u : uses) expandClass(joined(u.stmt->target, 1), usePieces(*u.stmt, c_.file, u.lets), {}, c_.file, u.stmt->pos, u.guards);
        // A component's local can't have the name of a param of its classes
        // (DSL-029).
        for (const Stmt* l : lets_) {
            if (auto d = declared_.find(l->name); d != declared_.end()) {
                checkLetName(*l, c_.file, std::format("the param \"{}\" of the class \"{}\"", l->name, d->second.second));
            }
        }

        for (const auto& [name, pos] : written) {
            if (!declared_.contains(name)) fail(c_.file, pos, std::format("no class used by the component \"{}\" declares \"{}\"", c_.name, name));
        }

        // task <generated name> { ... } adds to a generated task.
        Scope named;
        named.Set("name", Value::String(c_.name));
        for (const auto& g : extensions) {
            const Stmt* e = g.stmt;
            if (!e->label) fail(c_.file, e->pos, "a task block in a component names a task it generates, as task net.test { ... }");
            auto n = TaskName(*e->label, named, EvalContext(c_.file));
            if (auto* err = std::get_if<Error>(&n)) throw Fail{*err};
            const std::string& name = std::get<std::string>(n);
            auto it = std::find_if(tasks_.begin(), tasks_.end(), [&](const TaskDef& t) { return t.name == name; });
            if (it == tasks_.end()) fail(c_.file, e->pos, std::format("the component \"{}\" generates no task named \"{}\"", c_.name, name));
            // A task's own params are bound by requests and requires
            // entries only, never by assignment (DSL-010).
            std::set<std::string> own;
            for (const auto& tp : it->parts) {
                for (const Stmt* st : tp.stmts) {
                    if (st->kind == Stmt::Kind::param) own.insert(st->name);
                }
            }
            for (const auto& s : e->body->stmts) {
                if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && own.contains(s.target[0])) {
                    fail(c_.file, s.pos,
                         std::format("\"{}\" is a parameter of the task \"{}\": it is bound by a request or a requires entry, not assigned",
                                     s.target[0], name));
                }
            }
            TaskPart p = part(c_.file);
            p.stmts = g.lets;  // the component's locals before it (DSL-029)
            for (const auto& s : e->body->stmts) p.stmts.push_back(&s);
            p.guards = g.guards;
            it->parts.push_back(std::move(p));
        }

        // Its presets apply to every task it generates, before the values
        // the component and its classes give them (DSL-020).
        for (auto& t : tasks_) {
            std::vector<TaskPart> first;
            for (const auto& u : presets) {
                TaskPart p = part(c_.file);
                p.stmts = {u.stmt};
                p.guards = u.guards;
                first.push_back(std::move(p));
            }
            t.parts.insert(t.parts.begin(), first.begin(), first.end());
        }

        // Its file blocks apply to every task it generates (DSL-012).
        for (auto& t : tasks_) {
            for (const auto& f : files) {
                TaskPart p = part(c_.file);
                p.stmts = f.lets;  // the component's locals before it (DSL-029)
                p.stmts.push_back(f.stmt);
                p.component_files = true;
                p.guards = f.guards;
                t.parts.push_back(std::move(p));
            }
        }

        // Its own name follows the naming rule (DSL-004). It is checked
        // after the names it generates, whose error also names the class's
        // task block.
        if (auto bad = BadNamePart(c_.name)) fail(c_.file, c_.pos, BadNameMessage("component", c_.name, *bad));
        return std::move(tasks_);
    }

    // The statements of the component's body, also in its switches' cases.
    void collect(const std::vector<Stmt>& stmts, const std::vector<Guard>& guards, std::vector<Guarded>& uses, std::vector<Guarded>& extensions,
                 std::vector<Guarded>& files, std::vector<std::pair<std::string, Pos>>& written, Lets visible, const Lets& laterOuter) {
        const Lets mine = blockLets(stmts, c_.file);
        std::size_t seen = 0;
        // The lets after the statement, of its block and those around it.
        auto later = [&] {
            Lets out(mine.begin() + static_cast<std::ptrdiff_t>(seen), mine.end());
            out.insert(out.end(), laterOuter.begin(), laterOuter.end());
            return out;
        };
        for (const auto& s : stmts) {
            switch (s.kind) {
            case Stmt::Kind::let_:
                if (s.name == "config" || s.name == "deps" || s.name == "exports") checkLetName(s, c_.file, std::format("\"{}\"", s.name));
                for (const Stmt* l : visible) {
                    if (l->name == s.name) {
                        fail(c_.file, s.pos,
                             std::format("the local \"{}\" hides the local \"{}\" of {} line {}; a let can't hide a local of an enclosing block", s.name,
                                         s.name, c_.file, l->pos.line));
                    }
                }
                visible.push_back(&s);
                lets_.push_back(&s);
                ++seen;
                break;
            case Stmt::Kind::assign: {
                const std::string name = joined(s.target);  // a param name may be dotted (DSL-008)
                for (const Stmt* l : visible) {
                    if (s.target.size() == 1 && l->name == name) {
                        fail(c_.file, s.pos,
                             std::format("\"{}\" is a local, defined by its let on {} line {}, and a local can't be changed", name, c_.file, l->pos.line));
                    }
                }
                if (!values_.contains(name)) written.emplace_back(name, s.pos);
                values_[name].push_back(ValuePiece{s.op, s.value.get(), c_.file, s.value->pos, guards, visible, later()});
                break;
            }
            case Stmt::Kind::use:
                // A use class.<name> line gives no result (DSL-010); the
                // parser keeps inherit to rules' use blocks.
                if (!s.result.empty()) fail(c_.file, s.pos, std::format("\"{} = use ...\": a class use has no result", s.result));
                if (UsedPreset(s)) {
                    presets_.push_back(Guarded{&s, guards});  // DSL-020
                    break;
                }
                if (UsesCapability(s)) throw Fail{MisplacedCapability(c_.file, s)};  // SANDBOX-004
                if (UsesHost(s)) throw Fail{MisplacedHost(c_.file, s)};  // DSL-015
                if (UsesConfig(s)) throw Fail{MisplacedConfig(c_.file, s)};          // DSL-007
                if (s.target.size() < 2 || s.target[0] != "class") {
                    fail(c_.file, s.pos, std::format("a component uses classes and presets, as use class.cxx_component, not \"{}\"", joined(s.target)));
                }
                uses.push_back(Guarded{&s, guards, visible});
                break;
            case Stmt::Kind::switch_:
                for (const auto& c : s.cases) {
                    auto inner = guards;
                    inner.push_back(Guard{&s, &c.body, c_.file, part(c_.file)});
                    collect(c.body.stmts, inner, uses, extensions, files, written, visible, later());
                }
                break;
            case Stmt::Kind::block:
                if (s.keyword == "task") {
                    extensions.push_back(Guarded{&s, guards, visible});
                    break;
                }
                if (s.keyword == "file") {
                    files.push_back(Guarded{&s, guards, visible});
                    break;
                }
                [[fallthrough]];
            default:
                fail(c_.file, s.pos, "a component holds use class and use preset lines, values, lets, task blocks, file blocks and switches");
            }
        }
    }

private:
    std::vector<Guarded> presets_;  // its use preset lines (DSL-020)
    Lets lets_;                     // its lets, in all its blocks (DSL-029)
    const ComponentDef& c_;
    const ClassLookup& classes_;
    std::map<std::string, std::vector<ValuePiece>> values_;  // the component's values
    std::map<std::string, std::pair<std::string, std::string>> declared_;  // param -> type, class
    std::vector<TaskDef> tasks_;

    [[noreturn]] static void fail(const std::string& file, Pos pos, std::string msg) { throw Fail{Error{file, pos, std::move(msg)}}; }

    TaskPart part(const std::string& file) const {
        TaskPart p;
        p.file = file;
        p.component = c_.name;
        p.component_file = c_.file;
        p.component_pos = c_.pos;
        return p;
    }

    static std::vector<UsePiece> usePieces(const Stmt& use, const std::string& file, const Lets& lets) {
        std::vector<UsePiece> out;
        if (!use.body) return out;
        for (const auto& s : use.body->stmts) {
            if (UsesCapability(s)) throw Fail{MisplacedCapability(file, s)};  // a class's use block (SANDBOX-004)
            if (UsesHost(s)) throw Fail{MisplacedHost(file, s)};  // DSL-015
            if (s.kind == Stmt::Kind::inherit) fail(file, s.pos, "\"inherit\" belongs in a rule's use block, as use rule.cxx.library { inherit none }");  // DSL-010
            if (s.kind != Stmt::Kind::assign) fail(file, s.pos, "a use block holds only assignments, as defines += [\"X\"]");
            out.push_back(UsePiece{joined(s.target), ValuePiece{s.op, s.value.get(), file, s.value->pos, {}, lets, {}}});
        }
        return out;
    }

    // Adds the tasks of a class, and of the classes it uses, with the
    // values of the use blocks on the way to it.
    // Returns the params that the class and the classes it uses declare.
    std::set<std::string> expandClass(const std::string& name, const std::vector<UsePiece>& uses, std::vector<std::string> stack,
                                      const std::string& file, Pos pos, const std::vector<Guard>& outer) {
        if (auto at = std::find(stack.begin(), stack.end(), name); at != stack.end()) {
            std::string cycle;
            for (auto it = at; it != stack.end(); ++it) cycle += std::format("\"{}\" -> ", *it);
            fail(file, pos, std::format("a cycle between classes: {}\"{}\"", cycle, name));
        }
        auto def = classes_(name);
        if (!def) fail(file, pos, std::format("there is no class named \"class.{}\"", name));
        stack.push_back(name);

        std::vector<ClassParam> params;
        std::set<std::string> names;
        for (const auto& s : def->stmt->body->stmts) {
            if (s.kind != Stmt::Kind::param) continue;
            auto ty = TypeFromAst(s.type, def->file, s.name, false, false, true);  // list<task> too (DSL-038)
            if (auto* e = std::get_if<EvalError>(&ty)) throw Fail{*e};
            std::string type = std::get<ValueType>(ty).Key();  // enum types agree by their names in any order (DSL-041)
            if (auto it = declared_.find(s.name); it != declared_.end() && it->second.first != type) {
                fail(def->file, s.pos,
                     std::format("the classes \"{}\" and \"{}\" both declare \"{}\", as {} and {}", it->second.second, name, s.name,
                                 it->second.first, type));
            }
            declared_.emplace(s.name, std::pair{type, name});
            names.insert(s.name);
            ClassParam p;
            p.name = s.name;
            p.type = &s.type;
            p.default_value = s.value.get();
            p.class_name = name;
            p.class_file = def->file;
            p.pos = s.pos;
            if (auto v = values_.find(s.name); v != values_.end()) p.pieces = v->second;
            for (const auto& u : uses) {
                if (u.name == s.name) p.pieces.push_back(u.piece);
            }
            params.push_back(std::move(p));
        }
        std::set<std::string> subtree = names;
        Scope named;
        named.Set("name", Value::String(c_.name));
        TaskPart scope = part(def->file);  // what a switch in the class sees
        scope.params = params;
        std::function<void(const Stmt&, const std::vector<Guard>&, const Lets&, const LoopVars&)> forEach;
        // The statements of the class's body; in a for each loop (loops not
        // empty), task blocks and switches of them only (DSL-038).
        std::function<void(const std::vector<Stmt>&, const std::vector<Guard>&, bool, Lets, const LoopVars&)> walk =
            [&](const std::vector<Stmt>& stmts, const std::vector<Guard>& guards, bool top, Lets visible, const LoopVars& loops) {
            blockLets(stmts, def->file);
            for (const auto& s : stmts) {
                if (!loops.empty() && s.kind != Stmt::Kind::switch_ && !(s.kind == Stmt::Kind::block && s.keyword == "task")) {
                    fail(def->file, s.pos, "a for each in a class holds task blocks and switches of task blocks");
                }
                switch (s.kind) {
                case Stmt::Kind::let_:
                    // A class's local (DSL-029): visible in its task blocks
                    // and use blocks after it.
                    if (names.contains(s.name)) checkLetName(s, def->file, std::format("the param \"{}\"", s.name));
                    if (s.name == "config" || s.name == "deps" || s.name == "exports") checkLetName(s, def->file, std::format("\"{}\"", s.name));
                    for (const Stmt* l : visible) {
                        if (l->name == s.name) {
                            fail(def->file, s.pos,
                                 std::format("the local \"{}\" hides the local \"{}\" of {} line {}; a let can't hide a local of an enclosing block",
                                             s.name, s.name, def->file, l->pos.line));
                        }
                    }
                    visible.push_back(&s);
                    break;
                case Stmt::Kind::param:
                    if (!top) fail(def->file, s.pos, "a class declares its params outside switches");
                    break;
                case Stmt::Kind::use: {
                    // A class use has no result (DSL-010).
                    if (!s.result.empty()) fail(def->file, s.pos, std::format("\"{} = use ...\": a class use has no result", s.result));
                    if (UsesCapability(s)) throw Fail{MisplacedCapability(def->file, s)};  // SANDBOX-004
                    if (UsesHost(s)) throw Fail{MisplacedHost(def->file, s)};  // DSL-015
                    if (UsesConfig(s)) throw Fail{MisplacedConfig(def->file, s)};          // DSL-007
                    if (s.target.size() < 2 || s.target[0] != "class") {
                        fail(def->file, s.pos, std::format("a class uses classes, as use class.clang_tidy, not \"{}\"", joined(s.target)));
                    }
                    std::vector<UsePiece> inner = uses;
                    for (auto& p : usePieces(s, def->file, visible)) inner.push_back(std::move(p));
                    auto below = expandClass(joined(s.target, 1), inner, stack, def->file, s.pos, guards);
                    subtree.insert(below.begin(), below.end());
                    break;
                }
                case Stmt::Kind::switch_: {
                    TaskPart seen = scope;
                    seen.loop_vars = loops;  // its subject may read a loop's variable (DSL-038)
                    for (const auto& c : s.cases) {
                        auto inner = guards;
                        inner.push_back(Guard{&s, &c.body, def->file, seen});
                        walk(c.body.stmts, inner, false, visible, loops);
                    }
                    break;
                }
                case Stmt::Kind::for_each:
                    forEach(s, guards, visible, loops);
                    break;
                case Stmt::Kind::block:
                    if (s.keyword == "task") {
                        if (!s.label) fail(def->file, s.pos, "a task needs a name: task ${name}.tidy { ... }");
                        Scope looped = named;  // its name may read the loops' variables (DSL-038)
                        for (const auto& [k, v] : loops) looped.Set(k, v);
                        auto n = TaskName(*s.label, looped, EvalContext(def->file));
                        if (auto* err = std::get_if<Error>(&n)) throw Fail{*err};
                        TaskDef t;
                        t.name = std::get<std::string>(n);
                        if (t.name.empty()) fail(def->file, s.pos, "a task needs a name: task ${name}.tidy { ... }");
                        // A generated name follows the naming rule too; the
                        // error names the component and the class's task
                        // block (DSL-004).
                        if (auto bad = BadNamePart(t.name)) {
                            fail(c_.file, c_.pos,
                                 std::format("{}; the component \"{}\" generates it from the task block in {} line {}",
                                             BadNameMessage("task", t.name, *bad), c_.name, def->file, s.pos.line));
                        }
                        // Unique also across cases that never both apply (DSL-013).
                        for (const auto& other : tasks_) {
                            if (other.name == t.name) {
                                fail(def->file, s.pos,
                                     std::format("the component \"{}\" generates the task \"{}\" twice: from {} line {} and {} line {}", c_.name,
                                                 t.name, other.parts.front().file, other.stmt->pos.line, def->file, s.pos.line));
                            }
                        }
                        t.file = c_.file;
                        t.pos = c_.pos;
                        t.stmt = &s;
                        t.ast = c_.ast;
                        t.keep.push_back(def->ast);
                        t.origin = std::format("the component \"{}\" in {} line {}", c_.name, c_.file, c_.pos.line);
                        t.guards = guards;
                        TaskPart p = part(def->file);
                        p.stmts = visible;  // the class's locals before it (DSL-029)
                        for (const auto& b : s.body->stmts) p.stmts.push_back(&b);
                        p.params = params;
                        p.loop_vars = loops;
                        p.class_name = name;
                        t.parts.push_back(std::move(p));
                        tasks_.push_back(std::move(t));
                        break;
                    }
                    [[fallthrough]];
                default:
                    fail(def->file, s.pos, "a class holds params, lets, task blocks, use class lines, switches and for each loops");
                }
            }
        };
        // for each <var> in <list<task>> { ... } (DSL-038): its body once
        // for each element, which the task blocks in it read as <var>. The
        // list is evaluated when the component is expanded, before any
        // configuration is known.
        forEach = [&](const Stmt& s, const std::vector<Guard>& guards, const Lets& visible, const LoopVars& loops) {
            if (s.name == "none") fail(def->file, s.pos, ReservedNameMessage("the variable of a for each", s.name));  // DSL-033
            for (const auto& [k, v] : loops) {
                if (k == s.name) fail(def->file, s.pos, std::format("the variable \"{}\" of the for each hides the variable of a for each around it", s.name));
            }
            // The params it reads, and those their values read.
            std::set<std::string> reads;
            namesIn(*s.value, reads);
            for (const Stmt* l : visible) namesIn(*l->value, reads);
            for (bool grew = true; grew;) {
                grew = false;
                for (const auto& p : params) {
                    if (!reads.contains(p.name)) continue;
                    std::size_t before = reads.size();
                    if (p.default_value) namesIn(*p.default_value, reads);
                    for (const auto& piece : p.pieces) namesIn(*piece.expr, reads);
                    grew = grew || reads.size() != before;
                }
            }
            TaskPart at = scope;
            at.params.clear();
            at.loop_vars = loops;
            for (const auto& p : params) {
                if (!reads.contains(p.name)) continue;
                // Known without the configuration, so not set in a case of
                // a switch.
                for (const auto& piece : p.pieces) {
                    if (!piece.guards.empty()) {
                        fail(piece.file, piece.pos,
                             std::format("\"{}\" is set in a case of a switch, and the for each in {} line {} iterates over it: a class's for each "
                                         "iterates over values known before the configuration",
                                         p.name, def->file, s.pos.line));
                    }
                }
                at.params.push_back(p);
            }
            EvalContext ctx(def->file);
            auto values = PartValues(at, nullptr, ctx);
            if (auto* e = std::get_if<Error>(&values)) throw Fail{*e};
            Scope sc;
            for (auto& [k, v] : std::get<std::vector<std::pair<std::string, Value>>>(values)) sc.Set(k, std::move(v));
            ctx.path_dir = PathDir(at);
            for (const Stmt* l : visible) {
                if (auto e = DefineLocal(*l, sc, ctx)) throw Fail{*e};
            }
            auto r = Evaluate(*s.value, sc, ctx);
            if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
            const Value& list = std::get<Value>(r);
            bool tasks = list.kind == Value::Kind::list;
            for (const auto& item : list.items) tasks = tasks && item.kind == Value::Kind::task;
            if (!tasks) {
                fail(def->file, s.value->pos, std::format("a for each in a class iterates over a list<task>, found {}", list.TypeName()));
            }
            for (const auto& item : list.items) {
                LoopVars inner = loops;
                inner.emplace_back(s.name, item);
                walk(s.body->stmts, guards, false, visible, inner);
            }
        };
        walk(def->stmt->body->stmts, outer, true, {}, {});
        // The component's use block sets only what its class, or a class it
        // uses, declares (DSL-010).
        for (const auto& u : uses) {
            if (stack.size() == 1 && !subtree.contains(u.name)) {
                fail(u.piece.file, u.piece.pos,
                     std::format("neither the class \"{}\" nor a class it uses declares \"{}\"", name, u.name));
            }
        }
        return subtree;
    }
};

}  // namespace

std::variant<std::vector<ClassDef>, Error> CollectClasses(std::shared_ptr<const File> f) {
    std::vector<ClassDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "class") {
            return Error{f->path, s.pos, "a .classes file may contain only class blocks"};
        }
        std::string name = s.label ? dottedName(*s.label) : std::string();
        if (name.empty()) return Error{f->path, s.pos, "a class needs a name: class <name> { ... }"};
        if (auto bad = BadNamePart(name)) return Error{f->path, s.pos, BadNameMessage("class", name, *bad)};  // DSL-004
        out.push_back(ClassDef{name, f->path, s.pos, &s, f});
    }
    return out;
}

std::variant<std::vector<ComponentDef>, Error> CollectComponents(std::shared_ptr<const File> f) {
    std::vector<ComponentDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "component") continue;
        std::string name = s.label ? dottedName(*s.label) : std::string();
        if (name.empty()) return Error{f->path, s.pos, "a component needs a name: component <name> { ... }"};
        out.push_back(ComponentDef{name, f->path, s.pos, &s, f});
    }
    return out;
}

std::variant<std::vector<TaskDef>, Error> ExpandComponent(const ComponentDef& c, const ClassLookup& classes) {
    try {
        return Expander(c, classes).Run();
    } catch (const Fail& f) {
        return f.err;
    }
}

}  // namespace jolt::dsl

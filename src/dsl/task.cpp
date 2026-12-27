#include "dsl/task.hpp"

#include "dsl/format.hpp"
#include "dsl/lexer.hpp"

#include <algorithm>
#include <format>

namespace jolt::dsl {

namespace {

struct Fail {
    Error err;
};

// The dotted name of a name or member expression, or "" if it isn't one.
std::string dottedName(const Expr& e) {
    if (e.kind == Expr::Kind::name && e.parts.empty()) return e.text;
    if (e.kind == Expr::Kind::member) {
        std::string base = dottedName(*e.args[0]);
        return base.empty() ? base : base + "." + e.text;
    }
    return {};
}

Value evalOrThrow(const Expr& e, const Scope& scope, const EvalContext& ctx, std::optional<ValueType> t = std::nullopt) {
    auto r = Evaluate(e, scope, ctx, t);
    if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
    return std::get<Value>(r);
}

// With the type t expected; a name its enum type doesn't list is an error
// naming what (DSL-041).
Value evalForOrThrow(const Expr& e, const Scope& scope, const EvalContext& ctx, const ValueType& t, const std::string& what) {
    auto r = EvaluateFor(e, scope, ctx, t, what);
    if (auto* err = std::get_if<EvalError>(&r)) throw Fail{*err};
    return std::get<Value>(r);
}

std::string valueText(const Value& v) {
    if (v.IsPlainString()) return v.Plain();
    if (v.kind == Value::Kind::path) return v.text;
    return v.String();
}

std::string taskNameOrThrow(const Expr& e, const Scope& scope, const EvalContext& ctx) {
    if (e.kind == Expr::Kind::name || (e.kind == Expr::Kind::member && !e.parts.empty())) {
        std::string s;
        if (e.kind == Expr::Kind::member) {
            // A later part that is a pattern (DSL-038).
            s = taskNameOrThrow(*e.args[0], scope, ctx);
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
            Value v = evalOrThrow(*p.expr, scope, ctx);
            if (v.kind == Value::Kind::integer) {
                s += std::to_string(v.i);
            } else if (v.IsPlainString()) {
                s += v.Plain();
            } else if (v.kind == Value::Kind::task) {
                throw Fail{Error{ctx.file, p.expr->pos, TaskInString(FormatExpr(*p.expr))}};  // DSL-038
            } else {
                throw Fail{Error{ctx.file, p.expr->pos, std::format("a task name can't contain a {}", v.TypeName())}};
            }
        }
        return s;
    }
    if (e.kind == Expr::Kind::member) {
        std::string base = taskNameOrThrow(*e.args[0], scope, ctx);
        if (base.empty()) return base;
        return base + "." + e.text;
    }
    return {};
}

}  // namespace

std::variant<std::string, Error> TaskName(const Expr& e, const Scope& scope, const EvalContext& ctx) {
    try {
        return taskNameOrThrow(e, scope, ctx);
    } catch (const Fail& f) {
        return f.err;
    }
}

std::vector<TaskPart> PartsOf(const TaskDef& t) {
    if (!t.parts.empty()) return t.parts;
    TaskPart p;
    p.file = t.file;
    if (t.stmt && t.stmt->body) {
        for (const auto& s : t.stmt->body->stmts) p.stmts.push_back(&s);
    }
    return {p};
}

std::string PathDir(const TaskPart& part) {
    const std::string& file = part.component.empty() ? part.file : part.component_file;
    auto slash = file.rfind('/');
    return slash == std::string::npos ? std::string() : file.substr(0, slash);
}

TaskDef Inherit(const TaskDef& task, const TaskDef& base) {
    TaskDef out = task;
    out.parts.clear();
    for (auto part : PartsOf(base)) {
        part.inherited = true;
        if (part.base_task.empty()) part.base_task = base.name;
        part.component_files = false;
        out.parts.push_back(std::move(part));
    }
    for (auto& p : PartsOf(task)) out.parts.push_back(std::move(p));
    out.keep.push_back(base.ast);
    for (const auto& k : base.keep) out.keep.push_back(k);
    out.base.clear();  // composed
    return out;
}

std::variant<std::vector<std::pair<std::string, Value>>, Error> PartValues(const TaskPart& part, const Config* config, EvalContext ctx) {
    std::vector<std::pair<std::string, Value>> out;
    if (part.component.empty()) return out;
    out.emplace_back("name", Value::String(part.component));
    ctx.config = config;
    // The component's values, those of the use class blocks of its classes
    // and the classes' defaults, each in the file it is written in, are all
    // relative to the component's recipe directory (DSL-010).
    ctx.path_dir = PathDir(part);
    try {
        Scope earlier;  // a default may read the params before it
        for (const auto& p : part.params) {
            auto ty = TypeFromAst(*p.type, p.class_file, p.name, false, false, true);  // list<task> too (DSL-038)
            if (auto* e = std::get_if<EvalError>(&ty)) return *e;
            const ValueType& type = std::get<ValueType>(ty);
            std::optional<Value> v;
            for (const auto& piece : p.pieces) {
                // A value set in a case of the component's switch (DSL-013).
                if (!piece.guards.empty()) {
                    if (!config) continue;
                    auto holds = GuardsHold(piece.guards, *config, ctx);
                    if (auto* e = std::get_if<Error>(&holds)) return *e;
                    if (!std::get<bool>(holds)) continue;
                }
                EvalContext c = ctx;
                c.file = piece.file;
                // The locals of the blocks it is written in (DSL-029).
                Scope locals;
                for (const Stmt* l : piece.later) locals.SetPending(l->name, LetSite{piece.file, l->pos, {}});
                for (const Stmt* l : piece.lets) {
                    if (auto e = DefineLocal(*l, locals, c)) return *e;
                }
                // A list<task>'s entries are task references (DSL-038).
                // An enum type's values are its names, written bare (DSL-041).
                Value pv = IsTaskList(type) ? evalOrThrow(*piece.expr, locals, c, type)
                           : HasEnum(type) ? evalForOrThrow(*piece.expr, locals, c, type, std::format("\"{}\"", p.name))
                                           : evalOrThrow(*piece.expr, locals, c);
                auto r = Coerce(std::move(pv), type, piece.pos, c);
                if (auto* e = std::get_if<EvalError>(&r)) return *e;
                pv = std::get<Value>(r);
                if (piece.op == "=" || !v) {
                    if (piece.op == "+=" && type.kind != ValueType::Kind::list) {
                        return Error{piece.file, piece.pos, std::format("\"+=\" adds to a list, and \"{}\" is a {}", p.name, type.String())};
                    }
                    v = std::move(pv);
                } else {
                    if (type.kind != ValueType::Kind::list) {
                        return Error{piece.file, piece.pos, std::format("\"+=\" adds to a list, and \"{}\" is a {}", p.name, type.String())};
                    }
                    v->items.Append(pv.items);
                }
            }
            if (!v && p.default_value) {
                EvalContext c = ctx;
                c.file = p.class_file;
                v = evalForOrThrow(*p.default_value, earlier, c, type, std::format("\"{}\"", p.name));
            }
            if (!v) {
                return Error{part.component_file, part.component_pos,
                             std::format("the class \"{}\" needs a value for \"{}\", which the component \"{}\" doesn't set", p.class_name, p.name,
                                         part.component)};
            }
            earlier.Set(p.name, *v);
            out.emplace_back(p.name, std::move(*v));
        }
        // The variables of the class's for each loops around it (DSL-038).
        for (const auto& lv : part.loop_vars) out.push_back(lv);
    } catch (const Fail& f) {
        return f.err;
    }
    return out;
}

std::variant<bool, Error> GuardsHold(const std::vector<Guard>& guards, const Config& config, EvalContext ctx) {
    ctx.config = &config;
    for (const auto& g : guards) {
        auto values = PartValues(g.scope, &config, ctx);
        if (auto* e = std::get_if<Error>(&values)) return *e;
        Scope scope;
        for (auto& [k, v] : std::get<std::vector<std::pair<std::string, Value>>>(values)) scope.Set(k, std::move(v));
        EvalContext c = ctx;
        c.file = g.file;
        c.path_dir = PathDir(g.scope);
        auto r = MatchSwitch(*g.stmt, scope, c);
        if (auto* e = std::get_if<EvalError>(&r)) return *e;
        if (std::get<const Body*>(r) != g.body) return false;
    }
    return true;
}

std::optional<std::string> UsedPreset(const Stmt& s) {
    if (s.kind != Stmt::Kind::use || s.target.size() < 2 || s.target[0] != "preset") return std::nullopt;
    std::string name;
    for (std::size_t k = 1; k < s.target.size(); ++k) name += (k > 1 ? "." : "") + s.target[k];
    return name;
}

namespace {

std::string dotted(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) out += (out.empty() ? "" : ".") + p;
    return out;
}

}  // namespace

bool UsesCapability(const Stmt& s) { return s.kind == Stmt::Kind::use && !s.target.empty() && s.target[0] == "caps"; }

Error MisplacedCapability(const std::string& file, const Stmt& s) {
    return Error{file, s.pos,
                 std::format("\"use {}\" isn't allowed here: a capability belongs in a rule or a use block, as use rule.oci.build {{ use caps.network }}",
                             dotted(s.target))};
}

std::optional<Error> UnknownCapability(const std::string& file, const Stmt& s, std::string& name) {
    // caps.network (SANDBOX-004), caps.kvm (SANDBOX-005), caps.device.<name>
    // (SANDBOX-006), caps.secret.<name>, a name in lower case (SANDBOX-007),
    // caps.sandbox (SANDBOX-009) and caps.emulation (SANDBOX-010).
    name.clear();
    const auto& t = s.target;
    if (t.size() == 2 && (t[1] == "network" || t[1] == "kvm" || t[1] == "sandbox" || t[1] == "emulation")) {
        name = t[1];
        return std::nullopt;
    }
    if (t.size() == 3 && t[1] == "device") {
        name = "device." + t[2];
        return std::nullopt;
    }
    if (t.size() == 3 && t[1] == "secret") {
        const bool lower = std::none_of(t[2].begin(), t[2].end(), [](char c) { return c >= 'A' && c <= 'Z'; });
        if (!lower) {
            return Error{file, s.pos, std::format("the secret's name in \"{}\" must be in lower case, as caps.secret.signing_key", dotted(t))};
        }
        name = "secret." + t[2];
        return std::nullopt;
    }
    return Error{file, s.pos,
                 std::format("there is no capability \"{}\"; the capabilities there are: network, kvm, sandbox, emulation, device.<name> and secret.<name>", dotted(t))};
}

bool UsesHost(const Stmt& s) { return s.kind == Stmt::Kind::use && !s.target.empty() && s.target[0] == "host"; }

Error MisplacedHost(const std::string& file, const Stmt& s) {
    return Error{file, s.pos,
                 std::format("\"use {}\" isn't allowed here: a task grants a host program in the use block of a rule, as use rule.googletest.run {{ use host.sh }}",
                             dotted(s.target))};
}

bool UsesConfig(const Stmt& s) { return s.kind == Stmt::Kind::use && !s.target.empty() && s.target[0] == "config"; }

Error MisplacedConfig(const std::string& file, const Stmt& s) {
    return Error{file, s.pos,
                 std::format("\"use {}\" isn't allowed here: a task block pins its configuration, not a component, a class or a preset",
                             dotted(s.target))};
}

std::string PinnedConfig::Where() const { return std::format("use config.{} in {} line {}", name, file, pos.line); }

std::variant<std::optional<PinnedConfig>, Error> PinnedConfigOf(const TaskDef& t) {
    std::optional<PinnedConfig> pin;
    std::string pinLevel;
    // A use config line in a switch's case, which can't decide the
    // configuration the switch depends on.
    auto inSwitch = [](auto& self, const Stmt& s, const std::string& file) -> std::optional<Error> {
        if (s.kind != Stmt::Kind::switch_) return std::nullopt;
        for (const auto& c : s.cases) {
            for (const auto& inner : c.body.stmts) {
                if (UsesConfig(inner)) {
                    return Error{file, inner.pos,
                                 std::format("\"use {}\" isn't allowed in a switch: it pins the task's configuration, which the switch depends on",
                                             dotted(inner.target))};
                }
                if (auto e = self(self, inner, file)) return e;
            }
        }
        return std::nullopt;
    };
    for (const auto& part : PartsOf(t)) {
        for (const Stmt* s : part.stmts) {
            if (auto e = inSwitch(inSwitch, *s, part.file)) return *e;
            if (!UsesConfig(*s)) continue;
            if (!part.component.empty()) return MisplacedConfig(part.file, *s);
            if (s->target.size() < 2) {
                return Error{part.file, s->pos,
                             std::format("\"use {}\" names no configuration; a task pins one with use config.<name>", dotted(s->target))};
            }
            // A configuration's name may have parts joined by "." (DSL-005).
            std::string name = dotted(std::vector<std::string>(s->target.begin() + 1, s->target.end()));
            if (name == "exec") {
                return Error{part.file, s->pos, "exec is reserved for the execution platform (@exec) and can't name a configuration"};
            }
            // A use config line of a task deriving from another replaces
            // the one it inherits (DSL-019).
            const std::string level = part.inherited ? part.base_task : std::string();
            if (pin && pinLevel == level) {
                return Error{part.file, s->pos,
                             std::format("the task \"{}\" has more than one use config line; the first is {}", t.name, pin->Where())};
            }
            pin = PinnedConfig{name, part.file, s->pos};
            pinLevel = level;
        }
    }
    return pin;
}

std::variant<std::vector<PresetDef>, Error> CollectPresets(std::shared_ptr<const File> f) {
    std::vector<PresetDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "preset") continue;
        std::string name = s.label ? dottedName(*s.label) : std::string();
        if (name.empty()) return Error{f->path, s.pos, "a preset needs a name: preset <name> { ... }"};
        if (auto bad = BadNamePart(name)) return Error{f->path, s.pos, BadNameMessage("preset", name, *bad)};  // DSL-004
        if (s.base) return Error{f->path, s.base->pos, "a preset doesn't inherit; it uses other presets with use preset.<name>"};
        // Only values, and the presets it uses (DSL-020).
        for (const auto& b : s.body->stmts) {
            if (b.kind == Stmt::Kind::assign && b.op != "-=" && !(b.target.size() == 1 && (b.target[0] == "requires" || b.target[0] == "env"))) continue;
            if (UsedPreset(b)) continue;
            if (b.kind == Stmt::Kind::let_) continue;  // DSL-029
            if (UsesCapability(b)) return MisplacedCapability(f->path, b);  // SANDBOX-004
            if (UsesHost(b)) return MisplacedHost(f->path, b);              // DSL-015
            if (UsesConfig(b)) return MisplacedConfig(f->path, b);          // DSL-007
            std::string what = b.kind == Stmt::Kind::use        ? std::format("the use line \"use {}\"", [&] {
                                                                       std::string t;
                                                                       for (std::size_t k = 0; k < b.target.size(); ++k) t += (k ? "." : "") + b.target[k];
                                                                       return t;
                                                                   }())
                               : b.kind == Stmt::Kind::assign    ? std::format("\"{}\"", b.target.empty() ? std::string() : b.target[0])
                               : b.kind == Stmt::Kind::block     ? std::format("the {} block", b.keyword)
                               : b.kind == Stmt::Kind::param     ? std::string("the param")
                               : b.kind == Stmt::Kind::switch_   ? std::string("the switch")
                                                                 : std::string("this statement");
            return Error{f->path, b.pos, std::format("the preset \"{}\" holds only values, use preset lines and lets, not {}", name, what)};
        }
        out.push_back(PresetDef{name, f->path, s.pos, &s, f});
    }
    return out;
}

namespace {

// A statement an override can't hold, for its error (DSL-028).
std::string overrideStatement(const Stmt& s) {
    switch (s.kind) {
    case Stmt::Kind::assign:
        if (!s.type.name.empty()) return std::format("the typed field \"{}: {}\"", dotted(s.target), s.type.name);
        return std::format("\"{} {}\"", dotted(s.target), s.op);
    case Stmt::Kind::use: return std::format("\"{}use {}\"", s.result.empty() ? "" : s.result + " = ", dotted(s.target));
    case Stmt::Kind::param: return std::format("the param \"{}\"", s.name);
    case Stmt::Kind::block: return std::format("the {} block", s.keyword);
    case Stmt::Kind::inherit: return "\"inherit\" outside a use block";
    case Stmt::Kind::switch_: return "the switch";
    case Stmt::Kind::for_each: return "the for each loop";
    case Stmt::Kind::tool: return std::format("the tool \"{}\"", s.name);
    case Stmt::Kind::provides: return std::format("\"provide {}\"", s.name);
    case Stmt::Kind::host: return std::format("the host \"{}\"", s.name);
    case Stmt::Kind::let_: return std::format("the let \"{}\"", s.name);
    }
    return "this statement";
}

}  // namespace

std::variant<std::vector<OverrideDef>, Error> CollectOverrides(std::shared_ptr<const File> f) {
    std::vector<OverrideDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "override") continue;
        std::string name = s.label ? dottedName(*s.label) : std::string();
        // The word after override names the kind of definition it amends,
        // and task is the only one.
        if (s.name.empty() && s.label) {
            return Error{f->path, s.pos,
                         std::format("\"override {}\" doesn't name the kind of definition it amends: override task is what there is, as "
                                     "override task {} {{ ... }}",
                                     FormatExpr(*s.label), FormatExpr(*s.label))};
        }
        if (s.name != "task") {
            return Error{f->path, s.pos,
                         s.name.empty() ? std::string("override needs a task: override task is what there is, as override task <task> { ... }")
                                        : std::format("there is no \"override {}\": override task is what there is, as override task <task> {{ ... }}",
                                                      s.name)};
        }
        if (name.empty()) {
            return Error{f->path, s.pos,
                         s.label ? std::format("override task names a task by its name, as requires does, not \"{}\"", FormatExpr(*s.label))
                                 : std::string("override task needs the task it amends: override task <task> { ... }")};
        }
        // Values, requires, use preset lines, use blocks of the task's rules,
        // resources blocks, and switch blocks whose cases hold only these;
        // the use blocks' rules are checked against the task's when it is
        // evaluated.
        std::function<std::optional<Error>(const std::vector<Stmt>&)> check = [&](const std::vector<Stmt>& stmts) -> std::optional<Error> {
            for (const auto& b : stmts) {
                bool allowed = false;
                if (b.kind == Stmt::Kind::assign) {
                    const std::string target = dotted(b.target);
                    allowed = b.type.name.empty() && (b.op == "=" || b.op == "+=") && target != "env" && target != "local";
                } else if (b.kind == Stmt::Kind::use) {
                    const bool rule = b.result.empty() && b.target.size() >= 2 && b.target[0] == "rule";
                    // A use line without a block would change nothing.
                    if (rule && !b.body) {
                        return Error{f->path, b.pos,
                                     std::format("the override of the task \"{}\" can't hold \"use {}\" without a block: it would change nothing; an "
                                                 "override amends a rule the task uses with a use block, as use {} {{ ... }}",
                                                 name, dotted(b.target), dotted(b.target))};
                    }
                    allowed = UsedPreset(b) || rule;
                } else if (b.kind == Stmt::Kind::block && b.keyword == "resources") {
                    allowed = true;  // DSL-014
                } else if (b.kind == Stmt::Kind::let_) {
                    allowed = true;  // DSL-029
                } else if (b.kind == Stmt::Kind::switch_) {
                    for (const auto& c : b.cases) {
                        if (auto e = check(c.body.stmts)) return e;
                    }
                    allowed = true;  // DSL-013
                }
                if (allowed) continue;
                return Error{f->path, b.pos,
                             std::format("the override of the task \"{}\" can't hold {}: an override holds values, requires, use preset lines, use "
                                         "blocks of the task's rules, resources blocks and switch blocks of these",
                                         name, overrideStatement(b))};
            }
            return std::nullopt;
        };
        if (auto e = check(s.body->stmts)) return *e;
        out.push_back(OverrideDef{name, f->path, s.pos, &s, f});
    }
    return out;
}

void Amend(TaskDef& t, const OverrideDef& o, std::function<std::optional<PresetDef>(const std::string&)> presets) {
    if (t.parts.empty()) t.parts = PartsOf(t);
    TaskPart p;
    p.file = o.file;
    for (const auto& s : o.stmt->body->stmts) p.stmts.push_back(&s);
    p.override_ = true;
    p.presets = std::move(presets);
    t.parts.push_back(std::move(p));
    t.keep.push_back(o.ast);
}

std::variant<std::vector<TaskDef>, Error> CollectTasks(std::shared_ptr<const File> f) {
    std::vector<TaskDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "task") continue;
        std::string name = s.label ? dottedName(*s.label) : std::string();
        if (name.empty()) return Error{f->path, s.pos, "a task needs a name: task <name> { ... }"};
        if (auto bad = BadNamePart(name)) return Error{f->path, s.pos, BadNameMessage("task", name, *bad)};  // DSL-004
        TaskDef t;
        t.name = name;
        t.file = f->path;
        t.pos = s.pos;
        t.stmt = &s;
        t.ast = f;
        t.abstract_ = s.abstract_;
        if (s.base) {
            t.base = dottedName(*s.base);
            t.base_pos = s.base->pos;
            if (t.base.empty()) return Error{f->path, s.base->pos, "a task inherits from a task named by its name: task <name> : <base> { ... }"};
        }
        out.push_back(std::move(t));
    }
    return out;
}

std::variant<std::vector<ParamDecl>, Error> DeclaredParams(const TaskDef& t) {
    std::vector<ParamDecl> out;
    std::vector<std::string> levels;  // of each, the task of the chain that declares it
    for (const auto& part : PartsOf(t)) {
    EvalContext ctx{part.file, {}, nullptr};
    // The task of its chain of bases whose body this part is (DSL-019).
    const std::string level = part.inherited ? part.base_task : std::string();
    for (const Stmt* sp : part.stmts) {
        const Stmt& s = *sp;
        if (s.kind != Stmt::Kind::param) continue;
        if (ReservedNamePart(s.name)) return Error{part.file, s.pos, ReservedNameMessage("a param", s.name)};  // DSL-033
        auto ty = TypeFromAst(s.type, part.file, s.name, false, true);  // T? too (DSL-033)
        if (auto* e = std::get_if<EvalError>(&ty)) return *e;
        ParamDecl d{s.name, std::get<ValueType>(ty), std::nullopt, s.value.get(), s.pos, part.file};
        if (s.allowed) {
            if (d.type.kind == ValueType::Kind::enum_) return EnumWithAllowed(part.file, s.allowed->pos);  // DSL-041 rule 6
            auto r = Evaluate(*s.allowed, Scope(), ctx, ValueType::ListOf(d.type));
            if (auto* e = std::get_if<EvalError>(&r)) return *e;
            d.allowed = std::get<Value>(r);
        }
        // An enum type's names are what its param can be (DSL-041).
        if (d.type.kind == ValueType::Kind::enum_) d.allowed = EnumValues(d.type);
        auto range = RangeOf(s, d.type, part.file);  // DSL-043
        if (auto* e = std::get_if<EvalError>(&range)) return *e;
        d.range = std::get<std::optional<IntRange>>(range);
        auto earlier = std::find_if(out.begin(), out.end(), [&](const ParamDecl& p) { return p.name == s.name; });
        if (earlier != out.end()) {
            // A task may declare a param it inherits again, with the same
            // type, to give it another default or allowed values (DSL-019).
            const std::size_t k = static_cast<std::size_t>(earlier - out.begin());
            if (levels[k] == level) return Error{part.file, s.pos, std::format("the parameter \"{}\" is declared twice", s.name)};
            if (!earlier->type.Same(d.type)) {
                return Error{part.file, s.pos,
                             std::format("the param \"{}\" is declared as a {} here and as a {} in {} line {}, which the task inherits; a task "
                                         "declares an inherited param again with the same type",
                                         s.name, d.type.String(), earlier->type.String(), earlier->file, earlier->pos.line)};
            }
            *earlier = std::move(d);
            levels[k] = level;
            continue;
        }
        out.push_back(std::move(d));
        levels.push_back(level);
    }
    }
    return out;
}

namespace {

// A command-line value, as text, converted to a parameter's type; with
// none, an unquoted none (DSL-033).
Value fromText(const std::string& text, const ParamDecl& p, const TaskDef& t, bool none = false) {
    using K = ValueType::Kind;
    if (none) {
        if (p.type.optional) return Value::None();
        if (auto e = NoneForParam(t, p)) throw Fail{Error{t.file, p.pos, *e}};
    }
    auto bad = [&]() -> Value {
        throw Fail{Error{t.file, p.pos,
                         std::format("the parameter \"{}\" of \"{}\" is a {}, and \"{}\" isn't one", p.name, t.name, p.type.String(), text)}};
    };
    switch (p.type.kind) {
    case K::string: return Value::String(text);
    // The name of an enum type's value (DSL-041 rule 8); any other text
    // isn't one of the param's values, which the caller reports.
    case K::enum_: return p.type.HasName(text) ? Value::Enum(text, p.type.names) : Value::String(text);
    case K::boolean:
        if (text == "true" || text == "false") return Value::Bool(text == "true");
        return bad();
    case K::integer: {
        if (text.empty() || !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; }) || text.size() > 18) return bad();
        return Value::Int(std::stoll(text));
    }
    default:
        throw Fail{Error{t.file, p.pos,
                         std::format("the parameter \"{}\" of \"{}\" is a {}, which can't be set on the command line", p.name, t.name,
                                     p.type.String())}};
    }
}

}  // namespace

std::optional<std::string> NoneForParam(const TaskDef& t, const ParamDecl& p) {
    if (p.type.optional || p.type.kind == ValueType::Kind::string) return std::nullopt;
    return std::format("the parameter \"{}\" of \"{}\" is a {}, and none needs an optional type, as {}?; quote it, as '{}', for the string none",
                       p.name, t.name, p.type.String(), p.type.String(), "none");
}

namespace {

// The error of a value outside the range of the parameter p of the task
// t, naming the limit in words (DSL-043 rule 4); none isn't checked
// against it (rule 7).
std::optional<std::string> OutsideRange(const TaskDef& t, const ParamDecl& p, const Value& v) {
    if (!p.range || v.kind != Value::Kind::integer || p.range->Contains(v.i)) return std::nullopt;
    return std::format("the parameter \"{}\" of \"{}\" can't be {}; it is {}", p.name, t.name, v.i, p.range->Words());
}

}  // namespace

std::variant<Value, std::string> ParamFromText(const TaskDef& t, const ParamDecl& p, const std::string& text, bool none) {
    Value v;
    try {
        v = fromText(text, p, t, none);
    } catch (const Fail& f) {
        return f.err.message;
    }
    if (p.allowed && !v.IsNone() && std::find(p.allowed->items.begin(), p.allowed->items.end(), v) == p.allowed->items.end()) {
        std::string list;
        for (const auto& a : p.allowed->items) list += (list.empty() ? "" : ", ") + std::format("\"{}\"", valueText(a));
        return std::format("the parameter \"{}\" of \"{}\" can't be \"{}\"; its allowed values are {}", p.name, t.name, text, list);
    }
    if (auto e = OutsideRange(t, p, v)) return *e;
    return v;
}

Scope ParamScope(const BoundParams& params, const std::vector<ParamDecl>& decls) {
    Scope s;
    for (const auto& [k, v] : params) s.Set(k, v);
    for (const auto& d : decls) {
        if (d.allowed) s.SetAllowed(d.name, d.allowed->items);
        if (d.range) s.SetRange(d.name, *d.range);
    }
    return s;
}

std::variant<BoundParams, Error> BindParams(const TaskDef& t, const std::vector<Binding>& bindings, const Config& config,
                                            EvalContext ctx) {
    auto declared = DeclaredParams(t);
    if (auto* e = std::get_if<Error>(&declared)) return *e;
    const auto& params = std::get<std::vector<ParamDecl>>(declared);
    ctx.file = t.file;
    ctx.config = &config;
    try {
        for (const auto& b : bindings) {
            bool known = std::any_of(params.begin(), params.end(), [&](const ParamDecl& p) { return p.name == b.name; });
            if (!known) {
                std::string list;
                for (const auto& p : params) list += (list.empty() ? "" : ", ") + p.name;
                std::string where = b.where.empty() ? std::string("the command line") : std::format("{} line {}", b.where, b.pos.line);
                throw Fail{Error{b.where.empty() ? t.file : b.where, b.where.empty() ? t.pos : b.pos,
                                 std::format("the task \"{}\" has no parameter \"{}\" (from {}); its parameters are: {}", t.name,
                                             b.name, where, list.empty() ? "none" : list)}};
            }
        }
        BoundParams out;
        for (const auto& p : params) {
            const Binding* b = nullptr;
            for (const auto& cand : bindings) {
                if (cand.name == p.name) b = &cand;
            }
            Value v;
            if (b) {
                if (auto* text = std::get_if<std::string>(&b->value)) {
                    v = fromText(*text, p, t, b->none);
                } else {
                    EvalContext at{b->where, ctx.workspace, nullptr};
                    at.path_dir = b->path_dir;
                    // A name the param's enum type doesn't list (DSL-041 rule 4).
                    if (auto m = FindEnumMisfit(std::get<Value>(b->value), p.type)) {
                        throw Fail{EnumMisfitError(*m, std::format("the parameter \"{}\"", p.name), b->where, b->value_pos.value_or(b->pos))};
                    }
                    auto r = Coerce(std::get<Value>(b->value), p.type, b->pos, at);
                    if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
                    v = std::get<Value>(r);
                }
            } else if (p.default_value) {
                v = evalForOrThrow(*p.default_value, ParamScope(out), ctx, p.type, std::format("the parameter \"{}\"", p.name));
            } else {
                throw Fail{Error{t.file, p.pos, std::format("the parameter \"{}\" of the task \"{}\" has no default and isn't bound", p.name, t.name)}};
            }
            // none, the value of an optional param without one, isn't one of its values (DSL-033).
            if (p.allowed && !v.IsNone() && std::find(p.allowed->items.begin(), p.allowed->items.end(), v) == p.allowed->items.end()) {
                std::string list;
                for (const auto& a : p.allowed->items) list += (list.empty() ? "" : ", ") + std::format("\"{}\"", valueText(a));
                // At the value a requires entry gives; a request's or a
                // default's at the declaration (DSL-004 rule 7).
                bool here = b && !b->where.empty();
                throw Fail{Error{here ? b->where : t.file, here ? b->value_pos.value_or(b->pos) : p.pos,
                                 std::format("the parameter \"{}\" can't be \"{}\"; its allowed values are {}", p.name, valueText(v), list)}};
            }
            if (auto e = OutsideRange(t, p, v)) {
                // At the value a requires entry gives, or at the default; a
                // request's at the declaration (DSL-043 rule 4).
                bool here = b && !b->where.empty();
                throw Fail{Error{here ? b->where : t.file, here ? b->value_pos.value_or(b->pos) : b ? p.pos : p.default_value->pos, *e}};
            }
            out.emplace_back(p.name, std::move(v));
        }
        return out;
    } catch (const Fail& f) {
        return f.err;
    }
}

std::string RequestValue(const std::string& v) {
    bool quote = v.find_first_of(",:@ '\"") != std::string::npos;
    if (!quote) return v;
    const char q = v.find('\'') == std::string::npos ? '\'' : '"';
    return q + v + q;
}

std::string InstanceName(const std::string& task, const BoundParams& params, const std::string& config) {
    std::string s = task;
    for (std::size_t k = 0; k < params.size(); ++k) {
        const Value& v = params[k].second;
        // The string none quoted, the literal none bare, as a request
        // writes them (DSL-033).
        const std::string text = v.IsPlainString() && v.Plain() == "none" ? std::string("'none'") : RequestValue(valueText(v));
        s += (k ? "," : ":") + params[k].first + "=" + text;
    }
    return s + "@" + config;
}

BoundParams PrintedParams(const TaskDef& t, const BoundParams& params, const Config& config, EvalContext ctx) {
    auto declared = DeclaredParams(t);
    if (!std::holds_alternative<std::vector<ParamDecl>>(declared)) return params;
    ctx.file = t.file;
    ctx.config = &config;
    ctx.config_reads = nullptr;  // naming the instance reads nothing of it
    ctx.globs = nullptr;
    BoundParams out, sofar;
    for (const auto& [k, v] : params) {
        const ParamDecl* d = nullptr;
        for (const auto& p : std::get<std::vector<ParamDecl>>(declared)) {
            if (p.name == k) d = &p;
        }
        bool isDefault = false;
        if (d && d->default_value) {
            auto dv = Evaluate(*d->default_value, ParamScope(sofar), ctx, d->type);
            isDefault = std::holds_alternative<Value>(dv) && std::get<Value>(dv) == v;
        }
        if (!isDefault) out.emplace_back(k, v);
        sofar.emplace_back(k, v);
    }
    return out;
}

namespace {

class RequiresEvaluator {
public:
    RequiresEvaluator(const TaskDef& t, const BoundParams& params, const Config& config, EvalContext ctx)
        : t_(t), params_(params), config_(config), ctx_(std::move(ctx)) {
        ctx_.config = &config;
    }

    std::vector<DepRef> Run() {
        auto declared = DeclaredParams(t_);
        if (auto* e = std::get_if<Error>(&declared)) throw Fail{*e};
        holds(t_.guards);  // its reads are the task instance's (DSL-013)
        for (const auto& part : PartsOf(t_)) {
            if (part.component_files) continue;
            if (!holds(part.guards)) continue;
            ctx_.file = part.file;
            ctx_.path_dir = PathDir(part);
            scope_ = ParamScope(params_, std::get<std::vector<ParamDecl>>(declared));
            auto values = PartValues(part, &config_, ctx_);
            if (auto* e = std::get_if<Error>(&values)) throw Fail{*e};
            for (auto& [k, v] : std::get<std::vector<std::pair<std::string, Value>>>(values)) scope_.Set(k, std::move(v));
            if (auto e = BlockLets(part.stmts, scope_, part.file)) throw Fail{*e};
            for (const Stmt* s : part.stmts) stmt(*s);
        }
        return std::move(out_);
    }

    bool Local() const { return local_; }

private:
    const TaskDef& t_;
    const BoundParams& params_;
    const Config& config_;
    Scope scope_;
    EvalContext ctx_;
    std::vector<DepRef> out_;
    bool local_ = false;  // DIST-006

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{ctx_.file, pos, std::move(msg)}}; }

    bool holds(const std::vector<Guard>& guards) const {
        if (guards.empty()) return true;
        auto r = GuardsHold(guards, config_, ctx_);
        if (auto* e = std::get_if<Error>(&r)) throw Fail{*e};
        return std::get<bool>(r);
    }

    void stmt(const Stmt& s) {
        if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "requires") {
            if (s.op == "=") out_.clear();
            entries(*s.value, s);
        } else if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "local") {
            local(s);
        } else if (s.kind == Stmt::Kind::let_) {
            // A local that requires may read (DSL-029). One whose value is
            // known only when the task's rules run (a result, an artifact of
            // a dependency) isn't one requires can read, and its errors are
            // reported then; a read of it here, by requires, reports why
            // it has no value (rule 2).
            Scope tried = scope_;
            if (auto e = DefineLocal(s, tried, ctx_)) scope_.SetFailed(s.name, *e, "for the task's requires, which are found before its rules run");
            else scope_ = std::move(tried);
        } else if (s.kind == Stmt::Kind::switch_) {
            if (const Body* b = matchingCase(s)) {
                // A case's lets are visible in it only (DSL-029).
                Scope outer = scope_;
                BlockLets(b->stmts, scope_, ctx_.file);
                for (const auto& inner : b->stmts) stmt(inner);
                scope_ = std::move(outer);
            }
        }
    }

    // local = <bool> (DIST-006): whether the task's jobs run on the client
    // in a remote build.
    void local(const Stmt& s) {
        if (s.op != "=") fail(s.pos, std::format("\"{}\" adds to or removes from a list, and \"local\" is a bool", s.op));
        Value v = evalOrThrow(*s.value, scope_, ctx_);
        if (v.kind != Value::Kind::boolean) fail(s.value->pos, std::format("\"local\" is a bool, as local = true, and {} isn't one", v.String()));
        local_ = v.b;
    }

    const Body* matchingCase(const Stmt& s) {
        auto r = MatchSwitch(s, scope_, ctx_);
        if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
        return std::get<const Body*>(r);
    }

    void entries(const Expr& list, const Stmt& s) {
        if (list.kind == Expr::Kind::list) {
            for (const auto& item : list.args) out_.push_back(entry(*item));
            return;
        }
        // A list<task> value (DSL-038): a param of that type, + of such
        // values and requires lists, a condition or a comprehension.
        switch (list.kind) {
        case Expr::Kind::name:
        case Expr::Kind::member:
        case Expr::Kind::binary:
        case Expr::Kind::paren:
        case Expr::Kind::conditional:
        case Expr::Kind::comprehension:
        case Expr::Kind::index: break;
        default: fail(list.pos, "requires is a list of tasks, as requires = [lib, zlib]");
        }
        Value v = evalOrThrow(list, scope_, ctx_, ValueType::ListOf(ValueType::Of(ValueType::Kind::task)));
        for (const auto& item : v.items) out_.push_back(fromValue(item, s));
    }

    // A requires entry from a task reference (DSL-038), exactly as if it
    // were written in the requires statement s: its file and position are
    // where it is written, and s is where it is used.
    DepRef fromValue(const Value& v, const Stmt& s) {
        DepRef d;
        auto [file, pos] = TaskSite(v);
        d.file = file;
        d.pos = pos;
        d.task = v.text;
        if (v.producer == "exec") d.exec = true;
        else if (!v.producer.empty()) d.config = v.producer;
        d.private_ = v.b;
        for (const auto& [k, b] : v.entries) d.bindings.push_back(Binding{k, b, file, pos, ctx_.path_dir, pos});
        if (file != ctx_.file || pos.line != s.pos.line) {
            d.via_file = ctx_.file;
            d.via_pos = s.pos;
        }
        return d;
    }

    DepRef entry(const Expr& e) {
        DepRef d;
        d.file = ctx_.file;
        d.pos = e.pos;
        const Expr* cur = &e;
        if (cur->kind == Expr::Kind::private_) {
            d.private_ = true;
            cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Kind::binding) {
            for (const auto& en : cur->entries) {
                // Converted to the param's type when the task is bound (DSL-041 rule 3).
                EvalContext names = ctx_;
                names.bare_names = true;
                d.bindings.push_back(Binding{en.key, evalOrThrow(*en.value, scope_, names), ctx_.file, en.pos, ctx_.path_dir, en.value->pos});
            }
            cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Kind::at_config) {
            if (cur->text == "exec") d.exec = true;
            else d.config = cur->text;
            cur = cur->args[0].get();
        }
        d.task = taskNameOrThrow(*cur, scope_, ctx_);
        if (d.task.empty()) fail(cur->pos, "a dependency names a task, as lib, lib { debug = true } or tool@exec");
        return d;
    }
};

}  // namespace

std::variant<std::vector<DepRef>, Error> EvaluateRequires(const TaskDef& t, const BoundParams& params, const Config& config,
                                                          EvalContext ctx, bool* local) {
    // First without the checks (DSL-044): a local whose value is a check's
    // result is left out, as one whose value is known only when the rules
    // run, and requires seldom reads one. Then no check job is declared
    // for what the task requires, which a build needs of every task
    // instance, also of one whose kept evaluation it uses (rule 12). If
    // that fails and a check was called, requires, local or a switch may
    // have read its result: again, with the checks.
    if (ctx.checks) {
        bool asked = false;
        EvalContext without = ctx;
        without.checks = std::make_shared<const Checker>([&asked](const CheckCall&) -> std::variant<Value, std::string> {
            asked = true;
            return std::string("the result of a check isn't known yet");
        });
        try {
            RequiresEvaluator ev(t, params, config, std::move(without));
            auto deps = ev.Run();
            if (local) *local = ev.Local();
            return deps;
        } catch (const Fail& f) {
            if (!asked) return f.err;
        }
    }
    try {
        RequiresEvaluator ev(t, params, config, std::move(ctx));
        auto deps = ev.Run();
        if (local) *local = ev.Local();
        return deps;
    } catch (const Fail& f) {
        return f.err;
    }
}

}  // namespace jolt::dsl

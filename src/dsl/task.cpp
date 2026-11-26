#include "dsl/task.hpp"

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

std::string valueText(const Value& v) {
    if (v.IsPlainString()) return v.Plain();
    if (v.kind == Value::Kind::path) return v.text;
    return v.String();
}

}  // namespace

std::variant<std::vector<TaskDef>, Error> CollectTasks(std::shared_ptr<const File> f) {
    std::vector<TaskDef> out;
    for (const auto& s : f->stmts) {
        if (s.kind != Stmt::Kind::block || s.keyword != "task") continue;
        std::string name = s.label ? dottedName(*s.label) : std::string();
        if (name.empty()) return Error{f->path, s.pos, "a task needs a name: task <name> { ... }"};
        out.push_back(TaskDef{name, f->path, s.pos, &s, f});
    }
    return out;
}

std::variant<std::vector<ParamDecl>, Error> DeclaredParams(const TaskDef& t) {
    std::vector<ParamDecl> out;
    EvalContext ctx{t.file, {}, nullptr};
    for (const auto& s : t.stmt->body->stmts) {
        if (s.kind != Stmt::Kind::param) continue;
        for (const auto& p : out) {
            if (p.name == s.name) return Error{t.file, s.pos, std::format("the parameter \"{}\" is declared twice", s.name)};
        }
        auto ty = TypeFromAst(s.type, t.file);
        if (auto* e = std::get_if<EvalError>(&ty)) return *e;
        ParamDecl d{s.name, std::get<ValueType>(ty), std::nullopt, s.value.get(), s.pos};
        if (s.allowed) {
            auto r = Evaluate(*s.allowed, Scope(), ctx, ValueType::ListOf(d.type));
            if (auto* e = std::get_if<EvalError>(&r)) return *e;
            d.allowed = std::get<Value>(r);
        }
        out.push_back(std::move(d));
    }
    return out;
}

namespace {

// A command-line value, as text, converted to a parameter's type.
Value fromText(const std::string& text, const ParamDecl& p, const TaskDef& t) {
    using K = ValueType::Kind;
    auto bad = [&]() -> Value {
        throw Fail{Error{t.file, p.pos,
                         std::format("the parameter \"{}\" of \"{}\" is a {}, and \"{}\" isn't one", p.name, t.name, p.type.String(), text)}};
    };
    switch (p.type.kind) {
    case K::string: return Value::String(text);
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

Scope ParamScope(const BoundParams& params) {
    Scope s;
    for (const auto& [k, v] : params) s.Set(k, v);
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
                    v = fromText(*text, p, t);
                } else {
                    auto r = Coerce(std::get<Value>(b->value), p.type, b->pos, EvalContext{b->where, ctx.workspace, nullptr});
                    if (auto* e = std::get_if<EvalError>(&r)) throw Fail{*e};
                    v = std::get<Value>(r);
                }
            } else if (p.default_value) {
                v = evalOrThrow(*p.default_value, ParamScope(out), ctx, p.type);
            } else {
                throw Fail{Error{t.file, p.pos, std::format("the parameter \"{}\" of the task \"{}\" has no default and isn't bound", p.name, t.name)}};
            }
            if (p.allowed && std::find(p.allowed->items.begin(), p.allowed->items.end(), v) == p.allowed->items.end()) {
                std::string list;
                for (const auto& a : p.allowed->items) list += (list.empty() ? "" : ", ") + std::format("\"{}\"", valueText(a));
                throw Fail{Error{t.file, p.pos,
                                 std::format("the parameter \"{}\" can't be \"{}\"; its allowed values are {}", p.name, valueText(v), list)}};
            }
            out.emplace_back(p.name, std::move(v));
        }
        return out;
    } catch (const Fail& f) {
        return f.err;
    }
}

std::string InstanceName(const std::string& task, const BoundParams& params, const std::string& config) {
    std::string s = task;
    for (const auto& [k, v] : params) s += ":" + k + "=" + valueText(v);
    return s + "@" + config;
}

namespace {

class RequiresEvaluator {
public:
    RequiresEvaluator(const TaskDef& t, const BoundParams& params, const Config& config, EvalContext ctx)
        : t_(t), scope_(ParamScope(params)), ctx_(std::move(ctx)) {
        ctx_.file = t.file;
        ctx_.config = &config;
    }

    std::vector<DepRef> Run() {
        stmts(t_.stmt->body->stmts);
        return std::move(out_);
    }

private:
    const TaskDef& t_;
    Scope scope_;
    EvalContext ctx_;
    std::vector<DepRef> out_;

    [[noreturn]] void fail(Pos pos, std::string msg) const { throw Fail{Error{t_.file, pos, std::move(msg)}}; }

    void stmts(const std::vector<Stmt>& list) {
        for (const auto& s : list) {
            if (s.kind == Stmt::Kind::assign && s.target.size() == 1 && s.target[0] == "requires") {
                if (s.op == "=") out_.clear();
                entries(*s.value);
            } else if (s.kind == Stmt::Kind::switch_) {
                if (const Body* b = matchingCase(s)) stmts(b->stmts);
            }
        }
    }

    const Body* matchingCase(const Stmt& s) {
        Value subject = evalOrThrow(*s.value, scope_, ctx_);
        for (const auto& c : s.cases) {
            if (c.is_default) return &c.body;
            for (const auto& v : c.values) {
                if (evalOrThrow(*v, Scope(), ctx_) == subject) return &c.body;
            }
        }
        return nullptr;
    }

    void entries(const Expr& list) {
        if (list.kind != Expr::Kind::list) fail(list.pos, "requires is a list of tasks, as requires = [lib, zlib]");
        for (const auto& item : list.args) out_.push_back(entry(*item));
    }

    DepRef entry(const Expr& e) {
        DepRef d;
        d.file = t_.file;
        d.pos = e.pos;
        const Expr* cur = &e;
        if (cur->kind == Expr::Kind::private_) {
            d.private_ = true;
            cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Kind::attributes) {
            for (const auto& en : cur->entries) {
                if (en.key != "config") fail(en.pos, std::format("a dependency has no attribute \"{}\"; it has config", en.key));
                std::string name = dottedName(*en.value);
                if (name.empty()) fail(en.value->pos, "config names a configuration, as [config = linux-amd64-gcc] or [config = exec]");
                if (name == "exec") d.exec = true;
                else d.config = name;
            }
            cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Kind::binding) {
            for (const auto& en : cur->entries) {
                d.bindings.push_back(Binding{en.key, evalOrThrow(*en.value, scope_, ctx_), t_.file, en.pos});
            }
            cur = cur->args[0].get();
        }
        d.task = dottedName(*cur);
        if (d.task.empty()) fail(cur->pos, "a dependency names a task, as lib, lib { debug = true } or tool [config = exec]");
        return d;
    }
};

}  // namespace

std::variant<std::vector<DepRef>, Error> EvaluateRequires(const TaskDef& t, const BoundParams& params, const Config& config,
                                                          EvalContext ctx) {
    try {
        return RequiresEvaluator(t, params, config, std::move(ctx)).Run();
    } catch (const Fail& f) {
        return f.err;
    }
}

}  // namespace jolt::dsl

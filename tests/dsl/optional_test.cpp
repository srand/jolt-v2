// Tests of optional values (DSL-033): T? types, the literal none and ??,
// in the parser, the formatter and the evaluator. The scenarios run end to
// end in tests/acceptance/optional_test.cpp.
#include "dsl/eval.hpp"
#include "dsl/format.hpp"
#include "dsl/lexer.hpp"
#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace jolt::dsl;

namespace {

struct Parsed {
    std::shared_ptr<File> file;
    const Expr* expr = nullptr;
};

// Parses text as the value of x in a task.
Parsed parseExpr(const std::string& text) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  x = " + text + "\n}\n", FileKind::build});
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    auto f = std::make_shared<File>(std::move(*r.file));
    return Parsed{f, f->stmts[0].body->stmts[0].value.get()};
}

std::variant<Value, EvalError> eval(const std::string& text, const Scope& scope = Scope(), std::optional<ValueType> expected = std::nullopt) {
    Parsed p = parseExpr(text);
    if (!p.expr) return EvalError{"lib/jolt.build", {}, "parse failed"};
    return Evaluate(*p.expr, scope, EvalContext{"lib/jolt.build"}, expected);
}

Value ok(const std::variant<Value, EvalError>& r) {
    if (auto* e = std::get_if<EvalError>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<Value>(r);
}

EvalError err(const std::variant<Value, EvalError>& r) {
    if (auto* v = std::get_if<Value>(&r)) {
        ADD_FAILURE() << "expected an error, got " << v->String();
        return {};
    }
    return std::get<EvalError>(r);
}

// The type of the first param of a task in text, or its error.
std::variant<ValueType, EvalError> paramType(const std::string& decl, bool optional_ok = true) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  " + decl + "\n}\n", FileKind::build});
    if (r.error) return EvalError{"lib/jolt.build", r.error->pos, r.error->message};
    return TypeFromAst(r.file->stmts[0].body->stmts[0].type, "lib/jolt.build", "p", false, optional_ok);
}

std::string format(const std::string& text) {
    auto r = Format(SourceFile{"lib/jolt.build", text, FileKind::build});
    if (auto* e = std::get_if<SyntaxError>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<std::string>(r);
}

Scope withNone(const std::string& name) {
    Scope s;
    s.Set(name, Value::None());
    return s;
}

}  // namespace

// ---- rule 1: T? and where it is allowed

TEST(DSL033, OptionalTypesOfTheScalarTypes) {
    for (const char* t : {"string", "bool", "int", "size", "duration", "path"}) {
        auto ty = paramType(std::format("param p: {}? = none", t));
        ASSERT_TRUE(std::holds_alternative<ValueType>(ty)) << std::get<EvalError>(ty).String();
        EXPECT_TRUE(std::get<ValueType>(ty).optional);
        EXPECT_EQ(std::get<ValueType>(ty).String(), std::string(t) + "?");
    }
}

TEST(DSL033, S07_AnOptionalElementTypeIsAnErrorNamingTheType) {
    auto ty = paramType("param files: list<path?> = []");
    ASSERT_TRUE(std::holds_alternative<EvalError>(ty));
    const EvalError& e = std::get<EvalError>(ty);
    EXPECT_NE(e.message.find("list<path?>"), std::string::npos) << e.message;
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 16);
    auto m = paramType("param env: map<string, int?> = {}");
    ASSERT_TRUE(std::holds_alternative<EvalError>(m));
    EXPECT_NE(std::get<EvalError>(m).message.find("map<string, int?>"), std::string::npos) << std::get<EvalError>(m).message;
}

TEST(DSL033, AnOptionalListOrMapIsAnError) {
    auto ty = paramType("param files: list<path>? = none");
    ASSERT_TRUE(std::holds_alternative<EvalError>(ty));
    EXPECT_NE(std::get<EvalError>(ty).message.find("list<path>?"), std::string::npos) << std::get<EvalError>(ty).message;
}

TEST(DSL033, AnOptionalTypeOutsideAParamOrALetIsAnError) {
    auto ty = paramType("param p: path? = none", /*optional_ok=*/false);
    ASSERT_TRUE(std::holds_alternative<EvalError>(ty));
    EXPECT_NE(std::get<EvalError>(ty).message.find("path?"), std::string::npos) << std::get<EvalError>(ty).message;
}

// ---- rule 2: none where an optional value is expected

TEST(DSL033, NoneIsAValueOfAnOptionalTypeOnly) {
    auto path = ValueType::Optional(ValueType::Of(ValueType::Kind::path));
    EXPECT_EQ(ok(eval("none", Scope(), path)), Value::None());
    // A value of T is one of T? too, converted as a T.
    EXPECT_EQ(ok(eval("\"h.txt\"", Scope(), path)), Value::Path("lib/h.txt"));
    auto e = err(eval("none", Scope(), ValueType::Of(ValueType::Kind::string)));
    EXPECT_NE(e.message.find("expected string, found none"), std::string::npos) << e.message;
}

TEST(DSL033, AConditionMayGiveNone) {
    auto s = ValueType::Optional(ValueType::Of(ValueType::Kind::string));
    EXPECT_EQ(ok(eval("true ? \"a\" : none", Scope(), s)), Value::String("a"));
    EXPECT_EQ(ok(eval("false ? \"a\" : none", Scope(), s)), Value::None());
}

// ---- rule 4: the operations on none

TEST(DSL033, EqualityWithNone) {
    Scope s = withNone("x");
    s.Set("y", Value::String(""));
    EXPECT_EQ(ok(eval("x == none", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval("x != none", s)), Value::Bool(false));
    EXPECT_EQ(ok(eval("none == x", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval("y == none", s)), Value::Bool(false));
    EXPECT_EQ(ok(eval("y != none", s)), Value::Bool(true));
}

TEST(DSL033, CoalesceGivesTheFallbackForNone) {
    Scope s = withNone("x");
    s.Set("y", Value::String("set"));
    EXPECT_EQ(ok(eval("x ?? \"default\"", s)), Value::String("default"));
    EXPECT_EQ(ok(eval("y ?? \"default\"", s)), Value::String("set"));
    EXPECT_EQ(ok(eval("x ?? x ?? \"last\"", s)), Value::String("last"));
    // The fallback is evaluated only when it is needed.
    EXPECT_EQ(ok(eval("y ?? nosuch", s)), Value::String("set"));
}

TEST(DSL033, ATestedValueIsUsedThroughACondition) {
    Scope s = withNone("pch");
    EXPECT_EQ(ok(eval("pch != none ? [pch] : []", s)), Value::List({}));
    s.Set("pch", Value::Path("src/pch.hpp"));
    EXPECT_EQ(ok(eval("pch != none ? [pch] : []", s)), Value::List({Value::Path("src/pch.hpp")}));
}

TEST(DSL033, S05_NoneInAStringIsAnErrorAtTheInterpolation) {
    auto e = err(eval("\"-include ${header}\"", withNone("header")));
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 19);  // the expression inside ${...}
    EXPECT_NE(e.message.find("is none"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("header"), std::string::npos) << e.message;
}

TEST(DSL033, EveryOtherUseOfNoneIsAnErrorSayingItIsNone) {
    Scope s = withNone("x");
    for (const char* text : {"x / \"a\"", "x.dir", "x + []", "[] + x", "[x]", "{ a = x }", "[for i in x: i]", "join(x, \",\")", "!x",
                             "x && true", "x in []", "x[0]", "x ? 1 : 2"}) {
        SCOPED_TRACE(text);
        auto e = err(eval(text, s));
        EXPECT_NE(e.message.find("none"), std::string::npos) << e.message;
    }
    EXPECT_NE(err(eval("[x]", s)).message.find("the value of x is none"), std::string::npos);
}

// ---- rule 5: none is reserved

TEST(DSL033, NoneIsReservedInDefinitionNames) {
    EXPECT_EQ(BadNamePart("none"), std::optional<std::string>("none"));
    EXPECT_EQ(BadNamePart("lib.none.x"), std::optional<std::string>("none"));
    EXPECT_EQ(BadNamePart("nonempty"), std::nullopt);
    EXPECT_NE(BadNameMessage("task", "lib.none", "none").find("reserved"), std::string::npos);
    EXPECT_TRUE(ReservedNamePart("none"));
    EXPECT_TRUE(ReservedNamePart("a.none"));
    EXPECT_FALSE(ReservedNamePart("nones"));
}

TEST(DSL033, S08_ALetNamedNoneIsAnError) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  let none = 1\n}\n", FileKind::build});
    ASSERT_FALSE(r.error) << r.error->String();
    Scope s;
    auto e = DefineLocal(r.file->stmts[0].body->stmts[0], s, EvalContext{"lib/jolt.build"});
    ASSERT_TRUE(e);
    EXPECT_EQ(e->pos.line, 2);
    EXPECT_NE(e->message.find("\"none\" is a reserved word"), std::string::npos) << e->message;
}

TEST(DSL033, ALetOfAnOptionalType) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  let suffix: string? = none\n}\n", FileKind::build});
    ASSERT_FALSE(r.error) << r.error->String();
    Scope s;
    auto e = DefineLocal(r.file->stmts[0].body->stmts[0], s, EvalContext{"lib/jolt.build"});
    ASSERT_FALSE(e) << e->String();
    ASSERT_TRUE(s.Find("suffix"));
    EXPECT_EQ(*s.Find("suffix"), Value::None());
    EXPECT_EQ(s.Local("suffix")->type, "string?");
}

TEST(DSL033, AStringNoneIsAnOrdinaryString) {
    EXPECT_EQ(ok(eval("\"none\" == none")), Value::Bool(false));
    EXPECT_EQ(ok(eval("\"none\"")), Value::String("none"));
}

// ---- rule 10: jolt fmt

TEST(DSL033, FmtWritesTheQuestionMarkAfterTheTypeAndCoalesceWithSpaces) {
    EXPECT_EQ(format("task t {\n  param pch: path  ? =   none\n  let n: string? = x??\"d\"\n}\n"),
              "task t {\n  param pch: path? = none\n  let n: string? = x ?? \"d\"\n}\n");
}

TEST(DSL033, ParserDumpsOptionalTypesNoneAndCoalesce) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  param a: int? = none\n  x = a ?? b ?? 1\n}\n", FileKind::build});
    ASSERT_FALSE(r.error) << r.error->String();
    EXPECT_EQ(Dump(*r.file->stmts[0].body->stmts[1].value), "(?? a (?? b 1))");
    EXPECT_TRUE(r.file->stmts[0].body->stmts[0].type.optional);
    EXPECT_EQ(r.file->stmts[0].body->stmts[0].value->kind, Expr::Kind::none_);
}

TEST(DSL033, LexerReadsCoalesceAsOneToken) {
    auto l = Lex("a ?? b ? c : d");
    ASSERT_FALSE(l.error);
    ASSERT_GE(l.tokens.size(), 7u);
    EXPECT_EQ(l.tokens[1].kind, Tok::coalesce);
    EXPECT_EQ(l.tokens[3].kind, Tok::question);
}

// ---- rule 8: none in values' identity

TEST(DSL033, NoneIsDistinctFromEmptyValues) {
    for (const Value& v : {Value::String(""), Value::List({}), Value::Map({}), Value::Bool(false)}) {
        EXPECT_FALSE(Value::None() == v) << v.String();
        EXPECT_NE(ValueHash{}(Value::None()), ValueHash{}(v)) << v.String();
    }
    EXPECT_EQ(Value::None(), Value::None());
    EXPECT_EQ(Value::None().String(), "none");
}

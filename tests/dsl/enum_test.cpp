// Tests of enum types (DSL-041): enum { a, b, ... } in the parser, the
// formatter and the evaluator. The scenarios run end to end in
// tests/acceptance/enum_test.cpp.
#include "dsl/config.hpp"
#include "dsl/eval.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "keep/codec.hpp"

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

// The type of the param a task declares with decl, or its error.
std::variant<ValueType, EvalError> paramType(const std::string& decl) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  " + decl + "\n}\n", FileKind::build});
    if (r.error) return EvalError{"lib/jolt.build", r.error->pos, r.error->message};
    return TypeFromAst(r.file->stmts[0].body->stmts[0].type, "lib/jolt.build", "p", false, true);
}

std::string format(const std::string& text) {
    auto r = Format(SourceFile{"lib/jolt.build", text, FileKind::build});
    if (auto* e = std::get_if<SyntaxError>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<std::string>(r);
}

ValueType warnings() { return ValueType::EnumOf({"default", "all", "extra"}); }

// A scope where warnings is the value name of the warnings type.
Scope withWarnings(const std::string& name) {
    Scope s;
    s.Set("warnings", Value::Enum(name, warnings().names));
    return s;
}

void expectHas(const std::string& text, std::initializer_list<const char*> parts) {
    for (const char* p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
}

}  // namespace

// ---- rules 1 and 2: the type

TEST(DSL041, AnEnumTypeListsItsNames) {
    auto ty = paramType("param w: enum { default, all, extra } = default");
    ASSERT_TRUE(std::holds_alternative<ValueType>(ty)) << std::get<EvalError>(ty).String();
    const ValueType& t = std::get<ValueType>(ty);
    EXPECT_EQ(t.kind, ValueType::Kind::enum_);
    ASSERT_TRUE(t.names);
    EXPECT_EQ(*t.names, (std::vector<std::string>{"default", "all", "extra"}));
    EXPECT_EQ(t.String(), "enum { default, all, extra }");
}

TEST(DSL041, AnEnumTypeIsAnElementAValueAndAnOptionalType) {
    auto list = paramType("param c: list<enum { address, undefined, thread }> = []");
    ASSERT_TRUE(std::holds_alternative<ValueType>(list)) << std::get<EvalError>(list).String();
    EXPECT_EQ(std::get<ValueType>(list).String(), "list<enum { address, undefined, thread }>");
    auto map = paramType("param m: map<string, enum { a, b }> = {}");
    ASSERT_TRUE(std::holds_alternative<ValueType>(map)) << std::get<EvalError>(map).String();
    EXPECT_EQ(std::get<ValueType>(map).String(), "map<string, enum { a, b }>");
    auto opt = paramType("param o: enum { a, b }? = none");
    ASSERT_TRUE(std::holds_alternative<ValueType>(opt)) << std::get<EvalError>(opt).String();
    EXPECT_TRUE(std::get<ValueType>(opt).optional);
    EXPECT_EQ(std::get<ValueType>(opt).String(), "enum { a, b }?");
}

TEST(DSL041, S11_AMalformedEnumTypeIsAnErrorAtTheType) {
    struct Case {
        const char* decl;
        const char* named;
    };
    for (const Case& c : {Case{"param p: enum {} = a", "lists no name"}, Case{"param p: enum { all, all } = all", "\"all\" twice"},
                          Case{"param p: enum { all, none } = all", "\"none\" is a reserved word"},
                          Case{"param p: enum { all, true } = all", "\"true\" is a reserved word"},
                          Case{"param p: enum { all, false } = all", "\"false\" is a reserved word"},
                          Case{"param p: enum { \"c++17\", c17 } = c17", "\"c++17\""}, Case{"param p: enum { tar, tar.gz } = tar", "\"tar.gz\""},
                          Case{"param p: enum { a-b } = a", "\"a-b\""}}) {
        auto ty = paramType(c.decl);
        ASSERT_TRUE(std::holds_alternative<EvalError>(ty)) << c.decl;
        const EvalError& e = std::get<EvalError>(ty);
        EXPECT_NE(e.message.find(c.named), std::string::npos) << c.decl << "\n" << e.message;
        EXPECT_EQ(e.pos.line, 2) << c.decl;
        EXPECT_EQ(e.pos.col, 12) << c.decl;  // where the type starts
    }
}

TEST(DSL041, DefaultIsANameOfAnEnumType) {
    auto ty = paramType("param v: enum { default, hidden } = default");
    ASSERT_TRUE(std::holds_alternative<ValueType>(ty)) << std::get<EvalError>(ty).String();
    EXPECT_EQ(ok(eval("default", Scope(), std::get<ValueType>(ty))).Plain(), "default");
}

TEST(DSL041, TwoEnumTypesAgreeByTheirNamesInAnyOrder) {
    EXPECT_TRUE(ValueType::EnumOf({"a", "b"}).Same(ValueType::EnumOf({"b", "a"})));
    EXPECT_FALSE(ValueType::EnumOf({"a", "b"}).Same(ValueType::EnumOf({"a", "b", "c"})));
    EXPECT_EQ(ValueType::EnumOf({"a", "b"}).Key(), ValueType::EnumOf({"b", "a"}).Key());
    EXPECT_NE(ValueType::EnumOf({"a", "b"}).Key(), ValueType::EnumOf({"a", "c"}).Key());
    EXPECT_FALSE(ValueType::EnumOf({"a"}).Same(ValueType::Of(ValueType::Kind::string)));
}

// ---- rule 3: a value is its bare name where the type is expected

TEST(DSL041, ABareNameIsTheValueWhereTheTypeIsExpected) {
    Value v = ok(eval("extra", Scope(), warnings()));
    EXPECT_TRUE(v.IsEnum());
    EXPECT_FALSE(v.IsBare());
    EXPECT_EQ(v.Plain(), "extra");
    EXPECT_EQ(v.TypeName(), "enum { default, all, extra }");
    EXPECT_EQ(v.String(), "extra");
}

TEST(DSL041, S10_AnEnumNameWinsOverALocalOfThatName) {
    Scope s;
    s.Set("all", Value::String("something else"));
    Value v = ok(eval("all", s, warnings()));
    EXPECT_TRUE(v.IsEnum());
    EXPECT_EQ(v.Plain(), "all");
    // Where no enum type is expected, the name reads the local.
    EXPECT_EQ(ok(eval("all", s, ValueType::Of(ValueType::Kind::string))), Value::String("something else"));
    EXPECT_FALSE(ok(eval("all", s)).IsEnum());
}

TEST(DSL041, AnyOtherNameIsReadAsUsual) {
    Value v = ok(eval("warnings", withWarnings("all"), warnings()));
    EXPECT_TRUE(v.IsEnum());
    EXPECT_EQ(v.Plain(), "all");
    EXPECT_FALSE(v.IsBare());
}

TEST(DSL041, BranchesParenthesesAndCoalescePassTheTypeOn) {
    EXPECT_EQ(ok(eval("true ? all : extra", Scope(), warnings())).Plain(), "all");
    EXPECT_EQ(ok(eval("false ? all : (extra)", Scope(), warnings())).Plain(), "extra");
    Scope s;
    s.Set("maybe", Value::None());
    Value v = ok(eval("maybe ?? extra", s, ValueType::Optional(warnings())));
    EXPECT_TRUE(v.IsEnum());
    EXPECT_EQ(v.Plain(), "extra");
    EXPECT_EQ(ok(eval("none", Scope(), ValueType::Optional(warnings()))), Value::None());
}

TEST(DSL041, ListsAndMapsOfAnEnumType) {
    Value l = ok(eval("[all, extra]", Scope(), ValueType::ListOf(warnings())));
    ASSERT_EQ(l.items.size(), 2u);
    EXPECT_TRUE(l.items[0].IsEnum());
    EXPECT_EQ(l.items[1].Plain(), "extra");
    Value m = ok(eval("{ debug = all, release = extra }", Scope(), ValueType::MapOf(warnings())));
    ASSERT_EQ(m.entries.size(), 2u);
    EXPECT_TRUE(m.entries[0].second.IsEnum());
    EXPECT_EQ(m.entries[0].second.Plain(), "all");
}

// ---- rule 4: what isn't a value of the type

TEST(DSL041, S03_ANameTheTypeDoesntListIsAnErrorNamingItsNames) {
    auto e = err(eval("pedantic", Scope(), warnings()));
    expectHas(e.message, {"pedantic", "enum { default, all, extra }", "default, all, extra"});
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 7);
}

TEST(DSL041, S04_AStringIsATypeErrorThatSaysToDropTheQuotes) {
    auto e = err(eval("\"extra\"", Scope(), warnings()));
    expectHas(e.message, {"expected enum { default, all, extra }, found string", "extra", "without the quotes"});
    // A string that isn't a name: the type error alone.
    auto other = err(eval("\"pedantic\"", Scope(), warnings()));
    expectHas(other.message, {"expected enum { default, all, extra }, found string"});
    EXPECT_EQ(other.message.find("without the quotes"), std::string::npos) << other.message;
    auto number = err(eval("3", Scope(), warnings()));
    expectHas(number.message, {"expected enum { default, all, extra }, found int"});
}

TEST(DSL041, AValueOfAnotherEnumTypeIsAcceptedByItsName) {
    Scope s;
    s.Set("level", Value::Enum("all", ValueType::EnumOf({"all", "pedantic"}).names));
    Value v = ok(eval("level", s, warnings()));
    EXPECT_EQ(v.Plain(), "all");
    EXPECT_EQ(v.TypeName(), "enum { default, all, extra }");
    s.Set("level", Value::Enum("pedantic", ValueType::EnumOf({"all", "pedantic"}).names));
    auto e = err(eval("level", s, warnings()));
    expectHas(e.message, {"pedantic", "default, all, extra"});
}

TEST(DSL041, AnEnumValueIsntAString) {
    auto e = err(eval("warnings", withWarnings("all"), ValueType::Of(ValueType::Kind::string)));
    expectHas(e.message, {"expected string, found enum { default, all, extra }"});
    auto p = err(eval("warnings", withWarnings("all"), ValueType::Of(ValueType::Kind::path)));
    expectHas(p.message, {"expected path, found enum { default, all, extra }"});
    // Nor for a function; inserted into a string, it is its name.
    auto f = err(eval("starts_with(warnings, \"a\")", withWarnings("all")));
    expectHas(f.message, {"starts_with", "found enum { default, all, extra }"});
    EXPECT_EQ(ok(eval("starts_with(\"${warnings}\", \"a\")", withWarnings("all"))), Value::Bool(true));
}

TEST(DSL041, AnUnknownNameIsItsUsualErrorWhereNoEnumTypeIsExpected) {
    auto e = err(eval("pedantic", Scope(), ValueType::Of(ValueType::Kind::string)));
    expectHas(e.message, {"unknown name \"pedantic\""});
    // Also when the type is known only later: the error of reading it,
    // where it is written.
    Parsed p = parseExpr("pedantic");
    EvalContext later{"lib/jolt.build"};
    later.bare_names = true;
    auto v = Evaluate(*p.expr, Scope(), later);
    ASSERT_TRUE(std::holds_alternative<Value>(v));
    EXPECT_TRUE(std::get<Value>(v).IsBare());
    auto c = Coerce(std::get<Value>(v), ValueType::Of(ValueType::Kind::string), Pos{9, 9}, EvalContext{"other/jolt.build"});
    ASSERT_TRUE(std::holds_alternative<EvalError>(c));
    EXPECT_EQ(std::get<EvalError>(c).path, "lib/jolt.build");
    EXPECT_EQ(std::get<EvalError>(c).pos.line, 2);
    expectHas(std::get<EvalError>(c).message, {"unknown name \"pedantic\""});
    // An enum type that lists it takes it.
    auto en = Coerce(std::get<Value>(v), ValueType::EnumOf({"pedantic"}), Pos{9, 9}, EvalContext{"other/jolt.build"});
    ASSERT_TRUE(std::holds_alternative<Value>(en));
    EXPECT_TRUE(std::get<Value>(en).IsEnum());
}

TEST(DSL041, AMisfitNamesTheNameAndWhereItIsWritten) {
    Parsed p = parseExpr("[all, memory]");
    EvalContext later{"lib/jolt.build"};
    later.bare_names = true;
    auto v = Evaluate(*p.expr, Scope(), later);
    ASSERT_TRUE(std::holds_alternative<Value>(v));
    auto m = FindEnumMisfit(std::get<Value>(v), ValueType::ListOf(ValueType::EnumOf({"all", "extra"})));
    ASSERT_TRUE(m);
    EXPECT_EQ(m->name, "memory");
    EXPECT_EQ(m->names, "all, extra");
    ASSERT_TRUE(m->pos);
    EXPECT_EQ(m->pos->col, 13);
    EXPECT_FALSE(FindEnumMisfit(std::get<Value>(v), ValueType::ListOf(ValueType::EnumOf({"all", "memory"}))));
    EXPECT_FALSE(FindEnumMisfit(std::get<Value>(v), ValueType::ListOf(ValueType::Of(ValueType::Kind::string))));
}

// ---- rule 5: the operations

TEST(DSL041, EqualityWithABareName) {
    EXPECT_EQ(ok(eval("warnings == all", withWarnings("all"))), Value::Bool(true));
    EXPECT_EQ(ok(eval("warnings == extra", withWarnings("all"))), Value::Bool(false));
    EXPECT_EQ(ok(eval("warnings != extra", withWarnings("all"))), Value::Bool(true));
    EXPECT_EQ(ok(eval("all == warnings", withWarnings("all"))), Value::Bool(true));
    EXPECT_EQ(ok(eval("(warnings) == (all)", withWarnings("all"))), Value::Bool(true));
    // The name wins over a local of that name.
    Scope s = withWarnings("all");
    s.Set("all", Value::String("something else"));
    EXPECT_EQ(ok(eval("warnings == all", s)), Value::Bool(true));
    // Two values of the type.
    s.Set("other", Value::Enum("all", warnings().names));
    EXPECT_EQ(ok(eval("warnings == other", s)), Value::Bool(true));
}

TEST(DSL041, ComparingWithAStringOrAnUnknownNameIsAnError) {
    auto e = err(eval("warnings == \"all\"", withWarnings("all")));
    expectHas(e.message, {"\"==\" compares values of one type", "enum { default, all, extra }", "string", "without the quotes"});
    auto u = err(eval("warnings == pedantic", withWarnings("all")));
    expectHas(u.message, {"unknown name \"pedantic\"", "enum { default, all, extra }"});
    expectHas(err(eval("pedantic != warnings", withWarnings("all"))).message, {"unknown name \"pedantic\"", "enum { default, all, extra }"});
    expectHas(err(eval("warnings in [all, pedantic]", withWarnings("all"))).message, {"unknown name \"pedantic\"", "enum { default, all, extra }"});
    // Other comparisons are as they were.
    EXPECT_EQ(ok(eval("\"a\" == \"a\"")), Value::Bool(true));
    Scope s;
    s.Set("x", Value::String("a"));
    EXPECT_EQ(ok(eval("x == \"a\"", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval("x in [\"a\", \"b\"]", s)), Value::Bool(true));
    expectHas(err(eval("x == y", s)).message, {"unknown name \"y\""});
}

TEST(DSL041, InWithAListOfNames) {
    EXPECT_EQ(ok(eval("warnings in [all, extra]", withWarnings("all"))), Value::Bool(true));
    EXPECT_EQ(ok(eval("warnings in [default]", withWarnings("all"))), Value::Bool(false));
    Scope s = withWarnings("all");
    s.Set("strict", ok(eval("[all, extra]", Scope(), ValueType::ListOf(warnings()))));
    EXPECT_EQ(ok(eval("warnings in strict", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval("extra in strict", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval("default in strict", s)), Value::Bool(false));
    auto e = err(eval("warnings in [\"all\"]", withWarnings("all")));
    expectHas(e.message, {"\"in\" compares values of one type", "without the quotes"});
}

TEST(DSL041, InsertedIntoAStringAnEnumValueIsItsName) {
    Value v = ok(eval("\"-W${warnings}\"", withWarnings("extra")));
    EXPECT_EQ(v, Value::String("-Wextra"));
    EXPECT_FALSE(v.IsEnum());
}

TEST(DSL041, S09_EnumNamesHaveNoOrder) {
    // The language has no ordering operators: >= isn't one for any type.
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  let strict = warnings >= all\n}\n", FileKind::build});
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->pos.line, 2);
    EXPECT_EQ(r.error->pos.col, 25);
    // + joins lists only.
    auto e = err(eval("warnings + warnings", withWarnings("all")));
    expectHas(e.message, {"\"+\" joins two lists", "enum { default, all, extra }"});
}

// ---- rule 9: an enum value counts as its name

TEST(DSL041, AnEnumValueEqualsAndHashesAsTheStringOfItsName) {
    Value e = Value::Enum("all", warnings().names);
    EXPECT_EQ(e, Value::String("all"));
    EXPECT_EQ(ValueHash{}(e), ValueHash{}(Value::String("all")));
    EXPECT_EQ(e, Value::Enum("all", ValueType::EnumOf({"all"}).names));
    // But one doesn't stand for the other where it is read.
    EXPECT_FALSE(Identical(e, Value::String("all")));
    EXPECT_TRUE(Identical(e, Value::Enum("all", warnings().names)));
}

TEST(DSL041, AKeptValueKeepsItsEnumType) {
    Value e = Value::List({Value::Enum("all", warnings().names), Value::String("all")});
    jolt::keep::Writer w;
    jolt::keep::Put(w, e);
    const std::string bytes = std::move(w.out);
    jolt::keep::Reader r(bytes);
    Value back;
    jolt::keep::Get(r, back);
    ASSERT_TRUE(r.ok);
    EXPECT_TRUE(Identical(e, back));
    ASSERT_EQ(back.items.size(), 2u);
    EXPECT_TRUE(back.items[0].IsEnum());
    EXPECT_FALSE(back.items[1].IsEnum());
}

// ---- rule 12: jolt fmt

TEST(DSL041, FmtWritesTheTypeWithASpaceInsideEachBrace) {
    EXPECT_EQ(format("task t {\n  param w: enum {default,all ,  extra} = default\n  let c: list<enum{a,b}> = [a]\n}\n"),
              "task t {\n  param w: enum { default, all, extra } = default\n  let c: list<enum { a, b }> = [a]\n}\n");
    EXPECT_EQ(format("task t {\n  param w: enum { a, b }  ? = none\n}\n"), "task t {\n  param w: enum { a, b }? = none\n}\n");
    const std::string canonical = "task t {\n  param w: enum { default, all, extra } = default\n}\n";
    EXPECT_EQ(format(canonical), canonical);
}

TEST(DSL041, ParserDumpsAnEnumType) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  param w: enum { default, all } = all\n}\n", FileKind::build});
    ASSERT_FALSE(r.error) << r.error->String();
    const Type& t = r.file->stmts[0].body->stmts[0].type;
    EXPECT_TRUE(t.is_enum);
    ASSERT_EQ(t.names.size(), 2u);
    EXPECT_EQ(t.names[1].text, "all");
    EXPECT_NE(Dump(*r.file).find("enum { default, all }"), std::string::npos) << Dump(*r.file);
    // A param named enum, and a type enum without braces, are as before.
    auto bad = paramType("param p: enum = 1");
    ASSERT_TRUE(std::holds_alternative<EvalError>(bad));
    EXPECT_NE(std::get<EvalError>(bad).message.find("unknown type \"enum\""), std::string::npos) << std::get<EvalError>(bad).message;
}

// A configuration's own attributes (DSL-041 rule 14).
namespace {

std::variant<std::map<std::string, Config>, Error> configsOf(const std::string& blocks) {
    auto r = Parse(SourceFile{"jolt.workspace", "workspace {\n  default_config = a\n}\n\n" + blocks, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadConfigs(*r.file, BuiltinToolchains());
}

std::string configBlock(const std::string& name, const std::string& lines) {
    return "config " + name + " {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n" + lines + "}\n\n";
}

std::string configError(const std::string& blocks) {
    auto r = configsOf(blocks);
    if (auto* e = std::get_if<Error>(&r)) return e->String();
    ADD_FAILURE() << "expected an error";
    return {};
}

}  // namespace

TEST(DSL041, R14_AConfigurationsOwnAttributeWrittenAsANameIsAnEnumValue) {
    auto r = configsOf(configBlock("a", "  optimize = off\n") + configBlock("b", "  optimize = speed\n") + configBlock("c", "  board = \"nrf52\"\n"));
    ASSERT_FALSE(std::holds_alternative<Error>(r)) << std::get<Error>(r).String();
    const auto& m = std::get<std::map<std::string, Config>>(r);
    const Value& a = m.at("a").attrs.at("optimize");
    const Value& b = m.at("b").attrs.at("optimize");
    ASSERT_TRUE(a.IsEnum());
    ASSERT_TRUE(b.IsEnum());
    EXPECT_FALSE(a.IsBare());
    EXPECT_EQ(a.Plain(), "off");
    EXPECT_EQ(b.Plain(), "speed");
    // One type for the attribute: the names its configurations give it, in
    // the order they are first written.
    const std::vector<std::string> names{"off", "speed"};
    EXPECT_EQ(*a.tag->names, names);
    EXPECT_EQ(*b.tag->names, names);
    // A string stays a string, and a configuration without the attribute has none.
    EXPECT_FALSE(m.at("c").attrs.at("board").IsEnum());
    EXPECT_FALSE(m.at("c").attrs.contains("optimize"));
}

TEST(DSL041, R14_AConfigurationsListOfNamesIsAListOfEnumValues) {
    auto r = configsOf(configBlock("a", "  sanitize = [address, thread]\n") + configBlock("b", "  sanitize = undefined\n") +
                       configBlock("c", "  sanitize = [\n    address,\n  ]\n  flags    = [\"-g\", fast]\n"));
    ASSERT_FALSE(std::holds_alternative<Error>(r)) << std::get<Error>(r).String();
    const auto& m = std::get<std::map<std::string, Config>>(r);
    const Value& a = m.at("a").attrs.at("sanitize");
    ASSERT_EQ(a.kind, Value::Kind::list);
    ASSERT_EQ(a.items.size(), 2u);
    const std::vector<std::string> names{"address", "thread", "undefined"};
    for (const auto& item : a.items) {
        ASSERT_TRUE(item.IsEnum());
        EXPECT_FALSE(item.IsBare());
        EXPECT_EQ(*item.tag->names, names);
    }
    EXPECT_EQ(a.items[0].Plain(), "address");
    EXPECT_EQ(a.items[1].Plain(), "thread");
    // Alone in one configuration and in a list in another: one type.
    ASSERT_TRUE(m.at("b").attrs.at("sanitize").IsEnum());
    EXPECT_EQ(*m.at("b").attrs.at("sanitize").tag->names, names);
    // The other elements of a list are what they were.
    const Value& flags = m.at("c").attrs.at("flags");
    ASSERT_EQ(flags.items.size(), 2u);
    EXPECT_FALSE(flags.items[0].IsEnum());
    EXPECT_EQ(flags.items[0].Plain(), "-g");
    EXPECT_TRUE(flags.items[1].IsEnum());
}

TEST(DSL041, R14_AnInheritedAttributeKeepsItsEnumValue) {
    auto r = configsOf(configBlock("a", "  optimize = off\n") + "config b : a {\n  board = \"x\"\n}\n\nconfig c : a {\n  optimize = speed\n}\n");
    ASSERT_FALSE(std::holds_alternative<Error>(r)) << std::get<Error>(r).String();
    const auto& m = std::get<std::map<std::string, Config>>(r);
    ASSERT_TRUE(m.at("b").attrs.at("optimize").IsEnum());
    EXPECT_EQ(m.at("b").attrs.at("optimize").Plain(), "off");
    EXPECT_EQ(m.at("c").attrs.at("optimize").Plain(), "speed");
    const std::vector<std::string> names{"off", "speed"};
    EXPECT_EQ(*m.at("b").attrs.at("optimize").tag->names, names);
}

TEST(DSL041, R14_AnIdentifierAnywhereElseInAConfigBlockIsUnknown) {
    for (const char* line : {"  optimize = (off)\n", "  optimize = true ? off : speed\n", "  optimize = { level = off }\n", "  optimize = [[off]]\n",
                             "  optimize = off.x\n", "  sysroot = off\n", "  sysroot = [off]\n"}) {
        const std::string e = configError(configBlock("a", line));
        EXPECT_NE(e.find("jolt.workspace:9:"), std::string::npos) << line << e;
        EXPECT_NE(e.find("off"), std::string::npos) << line << e;
        EXPECT_TRUE(e.find("unknown name") != std::string::npos || e.find("no configuration applies") != std::string::npos ||
                    e.find("has no member") != std::string::npos)
            << line << e;
    }
    // os, arch and toolchain take what they took.
    EXPECT_NE(configError("config a {\n  os        = linux\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n").find("jolt.workspace:6:"), std::string::npos);
}

TEST(DSL041, R14_AConfigurationsEnumValueIsKeptWithItsNames) {
    auto r = configsOf(configBlock("a", "  optimize = off\n") + configBlock("b", "  optimize = speed\n"));
    ASSERT_FALSE(std::holds_alternative<Error>(r)) << std::get<Error>(r).String();
    const auto& m = std::get<std::map<std::string, Config>>(r);
    // What a kept evaluation is kept under says the type too (ENGINE-020):
    // another configuration's name changes it.
    auto other = configsOf(configBlock("a", "  optimize = off\n") + configBlock("b", "  optimize = size\n"));
    ASSERT_FALSE(std::holds_alternative<Error>(other)) << std::get<Error>(other).String();
    EXPECT_NE(jolt::keep::DigestOf(m.at("a")), jolt::keep::DigestOf(std::get<std::map<std::string, Config>>(other).at("a")));
    auto same = configsOf(configBlock("a", "  optimize = off\n") + configBlock("b", "  optimize = speed\n  board    = \"x\"\n"));
    ASSERT_FALSE(std::holds_alternative<Error>(same)) << std::get<Error>(same).String();
    EXPECT_EQ(jolt::keep::DigestOf(m.at("a")), jolt::keep::DigestOf(std::get<std::map<std::string, Config>>(same).at("a")));
}

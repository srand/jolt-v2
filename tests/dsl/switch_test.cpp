// Tests of switch statements (DSL-013): which case applies, and the errors
// for case values the subject can never have and for a value in two cases.
#include "dsl/eval.hpp"

#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <set>
#include <string>

using namespace jolt::dsl;

namespace {

// A parsed task whose first statement is a switch, kept alive with it.
struct Parsed {
    std::shared_ptr<File> file;
    const Stmt* sw = nullptr;
};

Parsed parseSwitch(const std::string& text) {
    std::string src = "task t {\n" + text + "}\n";
    auto r = Parse(SourceFile{"lib/jolt.build", src, FileKind::build});
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    auto f = std::make_shared<File>(std::move(*r.file));
    return Parsed{f, &f->stmts[0].body->stmts[0]};
}

Config linuxConfig() {
    Config c;
    c.name = "c";
    c.attrs["os"] = Value::String("linux");
    c.attrs["arch"] = Value::String("amd64");
    c.attrs["toolchain"] = Value::String("gcc");
    c.attrs["board"] = Value::String("x");
    return c;
}

// The first statement of the case that applies, as "name op value", or
// "none" if no case applies.
std::string applied(const std::variant<const Body*, EvalError>& r) {
    if (auto* e = std::get_if<EvalError>(&r)) {
        ADD_FAILURE() << e->String();
        return "error";
    }
    const Body* b = std::get<const Body*>(r);
    if (!b) return "none";
    if (b->stmts.empty()) return "empty";
    return b->stmts[0].target[0];
}

std::string error(const std::variant<const Body*, EvalError>& r) {
    if (auto* e = std::get_if<EvalError>(&r)) return e->String();
    ADD_FAILURE() << "expected an error";
    return {};
}

std::variant<const Body*, EvalError> match(const Parsed& p, const Scope& scope, const Config* config = nullptr,
                                           std::set<std::string>* reads = nullptr) {
    EvalContext ctx("lib/jolt.build");
    ctx.config = config;
    ctx.config_reads = reads;
    return MatchSwitch(*p.sw, scope, ctx);
}

}  // namespace

TEST(DSL013, S01_TheCaseOfTheParametersValueApplies) {
    auto p = parseSwitch("  switch tls {\n    case true { on = 1 }\n    case false { off = 1 }\n  }\n");
    Scope s;
    s.Set("tls", Value::Bool(true));
    EXPECT_EQ(applied(match(p, s)), "on");
    s.Set("tls", Value::Bool(false));
    EXPECT_EQ(applied(match(p, s)), "off");
}

TEST(DSL013, S02_OneCaseCanListSeveralValues) {
    auto p = parseSwitch(
        "  switch config.os {\n    case \"windows\" { ws2_32 = 1 }\n    case \"linux\", \"macos\" { pthread = 1 }\n  }\n");
    Config c = linuxConfig();
    EXPECT_EQ(applied(match(p, Scope(), &c)), "pthread");
    c.attrs["os"] = Value::String("macos");
    EXPECT_EQ(applied(match(p, Scope(), &c)), "pthread");
    c.attrs["os"] = Value::String("windows");
    EXPECT_EQ(applied(match(p, Scope(), &c)), "ws2_32");
}

TEST(DSL013, S03_DefaultAppliesWhenNoCaseMatches) {
    auto p = parseSwitch("  switch config.os {\n    case \"linux\" { pthread = 1 }\n    default { c = 1 }\n  }\n");
    Config c = linuxConfig();
    c.attrs["os"] = Value::String("none");
    EXPECT_EQ(applied(match(p, Scope(), &c)), "c");
}

TEST(DSL013, DefaultAppliesOnlyWhenNoCaseMatchesWhereverItIsWritten) {
    auto p = parseSwitch("  switch config.os {\n    default { c = 1 }\n    case \"linux\" { pthread = 1 }\n  }\n");
    Config c = linuxConfig();
    EXPECT_EQ(applied(match(p, Scope(), &c)), "pthread");
    c.attrs["os"] = Value::String("none");
    EXPECT_EQ(applied(match(p, Scope(), &c)), "c");
}

TEST(DSL013, FirstMatchingCaseApplies) {
    auto p = parseSwitch("  switch n {\n    case 1 { one = 1 }\n    case 2 { two = 1 }\n  }\n");
    Scope s;
    s.Set("n", Value::Int(2));
    EXPECT_EQ(applied(match(p, s)), "two");
}

TEST(DSL013, S04_NoMatchAndNoDefaultAddsNothing) {
    auto p = parseSwitch("  switch config.os {\n    case \"linux\" { pthread = 1 }\n  }\n");
    Config c = linuxConfig();
    c.attrs["os"] = Value::String("none");
    EXPECT_EQ(applied(match(p, Scope(), &c)), "none");
}

TEST(DSL013, S05_AnImpossibleCaseValueOfConfigOsIsAnError) {
    auto p = parseSwitch("  switch config.os {\n    case \"linux\" { pthread = 1 }\n    case \"widnows\" { ws2_32 = 1 }\n  }\n");
    Config c = linuxConfig();
    std::string e = error(match(p, Scope(), &c));
    EXPECT_NE(e.find("lib/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"widnows\""), std::string::npos) << e;
    EXPECT_NE(e.find("config.os"), std::string::npos) << e;
}

TEST(DSL013, AnImpossibleCaseValueOfConfigArchOrToolchainIsAnError) {
    Config c = linuxConfig();
    auto arch = parseSwitch("  switch config.arch {\n    case \"x86_64\" { a = 1 }\n  }\n");
    std::string e = error(match(arch, Scope(), &c));
    EXPECT_NE(e.find("\"x86_64\""), std::string::npos) << e;
    EXPECT_NE(e.find("config.arch"), std::string::npos) << e;
    auto tc = parseSwitch("  switch config.toolchain {\n    case \"icc\" { a = 1 }\n  }\n");
    e = error(match(tc, Scope(), &c));
    EXPECT_NE(e.find("\"icc\""), std::string::npos) << e;
    EXPECT_NE(e.find("config.toolchain"), std::string::npos) << e;
}

TEST(DSL013, AnImpossibleCaseValueOfABoolIsAnError) {
    auto p = parseSwitch("  switch tls {\n    case \"yes\" { on = 1 }\n  }\n");
    Scope s;
    s.Set("tls", Value::Bool(true));
    std::string e = error(match(p, s));
    EXPECT_NE(e.find("lib/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"yes\""), std::string::npos) << e;
    EXPECT_NE(e.find("tls"), std::string::npos) << e;
}

TEST(DSL013, AValueOutsideAParametersAllowedValuesIsAnError) {
    auto p = parseSwitch("  switch backend {\n    case \"epoll\" { a = 1 }\n    case \"kqueue\" { b = 1 }\n  }\n");
    Scope s;
    s.Set("backend", Value::String("epoll"));
    s.SetAllowed("backend", {Value::String("epoll"), Value::String("uring")});
    std::string e = error(match(p, s));
    EXPECT_NE(e.find("lib/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"kqueue\""), std::string::npos) << e;
    EXPECT_NE(e.find("backend"), std::string::npos) << e;
}

TEST(DSL013, AParameterWithoutAllowedValuesCanHaveAnyCase) {
    auto p = parseSwitch("  switch backend {\n    case \"epoll\" { a = 1 }\n    case \"kqueue\" { b = 1 }\n  }\n");
    Scope s;
    s.Set("backend", Value::String("kqueue"));
    EXPECT_EQ(applied(match(p, s)), "b");
}

TEST(DSL013, AnInnerNameHidesTheAllowedValuesOfAnOuterOne) {
    auto p = parseSwitch("  switch backend {\n    case \"kqueue\" { b = 1 }\n  }\n");
    Scope outer;
    outer.Set("backend", Value::String("epoll"));
    outer.SetAllowed("backend", {Value::String("epoll")});
    Scope inner(&outer);
    inner.Set("backend", Value::String("kqueue"));
    EXPECT_EQ(applied(match(p, inner)), "b");
}

TEST(DSL013, S06_TheSameValueInTwoCasesIsAnError) {
    auto p = parseSwitch("  switch config.os {\n    case \"linux\" { a = 1 }\n    case \"macos\", \"linux\" { b = 1 }\n  }\n");
    Config c = linuxConfig();
    std::string e = error(match(p, Scope(), &c));
    EXPECT_NE(e.find("\"linux\""), std::string::npos) << e;
    EXPECT_NE(e.find("line 3 and line 4"), std::string::npos) << e;
}

TEST(DSL013, CasesAreCheckedWhicheverCaseApplies) {
    // The impossible value comes after the case that applies.
    auto p = parseSwitch("  switch config.os {\n    case \"linux\" { a = 1 }\n    case \"linux\" { b = 1 }\n  }\n");
    Config c = linuxConfig();
    error(match(p, Scope(), &c));
}

TEST(DSL013, S09_OnlyTheSubjectIsRead) {
    auto p = parseSwitch(
        "  switch config.os {\n    case \"none\" { defines += [\"BOARD_${config.board}\"] }\n    default {}\n  }\n");
    Config c = linuxConfig();
    std::set<std::string> reads;
    EXPECT_EQ(applied(match(p, Scope(), &c, &reads)), "empty");
    EXPECT_EQ(reads, (std::set<std::string>{"os"}));
}

TEST(DSL013, S10_ACaseForAToolchainNoConfigurationHasIsAllowed) {
    auto p = parseSwitch("  switch config.toolchain {\n    case \"msvc\" { a = 1 }\n    default {}\n  }\n");
    Config c = linuxConfig();
    EXPECT_EQ(applied(match(p, Scope(), &c)), "empty");
}

// A param with a range has possible values (DSL-043 rule 9): a case value
// outside the range can never apply.
TEST(DSL043, ACaseValueOutsideTheSubjectsRangeIsAnError) {
    auto p = parseSwitch("  switch level {\n    case 3 { a = 1 }\n    case 12 { b = 1 }\n  }\n");
    Scope s;
    s.Set("level", Value::Int(3));
    s.SetRange("level", IntRange{std::nullopt, 9});
    std::string e = error(match(p, s));
    EXPECT_NE(e.find("lib/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("the case 12 can never apply: level is at most 9"), std::string::npos) << e;
    // Within the range, the cases needn't cover it.
    auto ok = parseSwitch("  switch level {\n    case 0, 9 { a = 1 }\n  }\n");
    EXPECT_EQ(applied(match(ok, s)), "none");
    // A case of another type is as before: no value of the range.
    auto str = parseSwitch("  switch level {\n    case \"3\" { a = 1 }\n  }\n");
    EXPECT_NE(error(match(str, s)).find("can never apply"), std::string::npos) << error(match(str, s));
}

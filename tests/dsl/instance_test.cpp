// Binding a build request's parameters and naming the task instance it
// becomes (ENGINE-002, DSL-004), and the dependencies one instance creates
// (DSL-007).
#include "dsl/parser.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

using namespace jolt::dsl;

namespace {

TaskDef task(const std::string& text) {
    ParseResult r = Parse(SourceFile{"lib/jolt.build", text, FileKind::build});
    EXPECT_FALSE(r.error) << r.error->String();
    auto ts = CollectTasks(std::make_shared<const File>(std::move(*r.file)));
    return std::get<std::vector<TaskDef>>(ts).at(0);
}

std::variant<BoundParams, Error> bind(const TaskDef& t, const std::vector<std::pair<std::string, std::string>>& args) {
    std::vector<Binding> bs;
    for (const auto& [k, v] : args) bs.push_back(Binding{k, v, "", {}});
    Config config;
    return BindParams(t, bs, config, EvalContext(t.file));
}

const char* lib = R"(task lib {
  param debug: bool = false
  param variant: string = "small"
  param jobs: int = 2
}
)";

}  // namespace

TEST(ENGINE002, AnInstanceIsNamedWithEveryParameterInDeclarationOrder) {
    TaskDef t = task(lib);
    auto r = bind(t, {{"jobs", "4"}, {"debug", "true"}});
    ASSERT_TRUE(std::holds_alternative<BoundParams>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(InstanceName("lib", std::get<BoundParams>(r), "linux-amd64-gcc"),
              "lib:debug=true,variant=small,jobs=4@linux-amd64-gcc");
}

TEST(ENGINE002, AnInstanceWithoutParametersIsNamedByItsTaskAndConfiguration) {
    EXPECT_EQ(InstanceName("jolt.lib", {}, "cortex-m4-gcc"), "jolt.lib@cortex-m4-gcc");
}

TEST(ENGINE002, TheSameBindingsInAnyOrderNameTheSameInstance) {
    TaskDef t = task(lib);
    auto a = bind(t, {{"variant", "big"}, {"debug", "true"}});
    auto b = bind(t, {{"debug", "true"}, {"variant", "big"}});
    ASSERT_TRUE(std::holds_alternative<BoundParams>(a));
    ASSERT_TRUE(std::holds_alternative<BoundParams>(b));
    EXPECT_EQ(InstanceName("lib", std::get<BoundParams>(a), "c"), InstanceName("lib", std::get<BoundParams>(b), "c"));
}

TEST(ENGINE002, BindingAnUndeclaredParameterNamesTheTaskTheParameterAndTheDeclaredOnes) {
    TaskDef t = task(lib);
    auto r = bind(t, {{"optimize", "true"}});
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const std::string m = std::get<Error>(r).message;
    EXPECT_NE(m.find("the task \"lib\" has no parameter \"optimize\" (from the command line)"), std::string::npos) << m;
    EXPECT_NE(m.find("its parameters are: debug, variant, jobs"), std::string::npos) << m;
}

TEST(ENGINE002, BindingAParameterOfATaskWithoutParametersSaysItHasNone) {
    TaskDef t = task("task app {\n}\n");
    auto r = bind(t, {{"debug", "true"}});
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).message.find("its parameters are: none"), std::string::npos) << std::get<Error>(r).message;
}

TEST(ENGINE002, AnUndeclaredParameterBoundInRequiresNamesItsLocation) {
    TaskDef t = task(lib);
    Config config;
    auto r = BindParams(t, {Binding{"optimize", Value::Bool(true), "app/jolt.build", Pos{3, 15}}}, config, EvalContext(t.file));
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_EQ(std::get<Error>(r).path, "app/jolt.build");
    EXPECT_EQ(std::get<Error>(r).pos.line, 3);
    EXPECT_NE(std::get<Error>(r).message.find("(from app/jolt.build line 3)"), std::string::npos) << std::get<Error>(r).message;
}

TEST(ENGINE002, EachRequiresEntryIsOneDependencyInOrderWithItsBindingsAndConfiguration) {
    TaskDef t = task("task app {\n  requires = [zlib, lib { debug = true }, gen@exec, tools@cortex-m4-gcc]\n}\n");
    Config config;
    auto r = EvaluateRequires(t, {}, config, EvalContext(t.file));
    ASSERT_TRUE(std::holds_alternative<std::vector<DepRef>>(r)) << std::get<Error>(r).String();
    const auto& ds = std::get<std::vector<DepRef>>(r);
    ASSERT_EQ(ds.size(), 4u);
    EXPECT_EQ(ds[0].task, "zlib");
    EXPECT_EQ(ds[1].task, "lib");
    ASSERT_EQ(ds[1].bindings.size(), 1u);
    EXPECT_EQ(ds[1].bindings[0].name, "debug");
    EXPECT_EQ(ds[1].bindings[0].where, "lib/jolt.build");
    EXPECT_EQ(ds[2].task, "gen");
    EXPECT_TRUE(ds[2].exec);
    EXPECT_EQ(ds[3].task, "tools");
    EXPECT_EQ(ds[3].config, std::optional<std::string>("cortex-m4-gcc"));
    for (const auto& d : ds) EXPECT_EQ(d.pos.line, 2);
}

// ---- DSL-004: binding parameters

TEST(DSL004, AParameterWithoutADefaultMustBeBound) {
    TaskDef t = task("task lib {\n  param debug: bool = false\n  param backend: string in [\"epoll\", \"iocp\"]\n}\n");
    auto r = bind(t, {});
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_EQ(std::get<Error>(r).pos.line, 3);
    EXPECT_NE(std::get<Error>(r).message.find("the parameter \"backend\" of the task \"lib\" has no default and isn't bound"),
              std::string::npos)
        << std::get<Error>(r).message;
}

TEST(DSL004, AValueOutsideTheAllowedValuesListsThem) {
    TaskDef t = task("task lib {\n  param backend: string in [\"epoll\", \"iocp\"]\n}\n");
    auto r = bind(t, {{"backend", "kqueue"}});
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).message.find("the parameter \"backend\" can't be \"kqueue\"; its allowed values are \"epoll\", \"iocp\""),
              std::string::npos)
        << std::get<Error>(r).message;
    ASSERT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"backend", "iocp"}})));
}

TEST(DSL004, CommandLineTextIsConvertedToTheParametersType) {
    TaskDef t = task(lib);
    auto r = bind(t, {{"debug", "true"}, {"jobs", "16"}});
    ASSERT_TRUE(std::holds_alternative<BoundParams>(r)) << std::get<Error>(r).String();
    const auto& ps = std::get<BoundParams>(r);
    EXPECT_EQ(ps[0].second, Value::Bool(true));
    EXPECT_EQ(ps[1].second, Value::String("small")) << "the default";
    EXPECT_EQ(ps[2].second, Value::Int(16));
}

TEST(DSL004, CommandLineTextThatIsntOfTheParametersTypeIsAnError) {
    TaskDef t = task(lib);
    for (const auto& [k, v] : std::vector<std::pair<std::string, std::string>>{{"debug", "yes"}, {"jobs", "-1"}, {"jobs", "x"}}) {
        auto r = bind(t, {{k, v}});
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << k << "=" << v;
        EXPECT_NE(std::get<Error>(r).message.find("\"" + v + "\" isn't one"), std::string::npos) << std::get<Error>(r).message;
    }
}

// ---- DSL-043: an int param's range

// Both ends of a range are included, and an open end has no limit.
TEST(DSL043, ARangeAllowsItsBoundsAndWhatIsBetweenThem) {
    TaskDef t = task("task lib {\n  param jobs: int in 2..4 = 2\n  param low: int in 3.. = 3\n  param high: int in ..5 = 0\n}\n");
    for (const char* v : {"2", "3", "4"}) EXPECT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"jobs", v}}))) << v;
    for (const char* v : {"0", "1", "5", "999999999999999999"}) {
        auto r = bind(t, {{"jobs", v}});
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << v;
        EXPECT_NE(std::get<Error>(r).message.find(std::string("the parameter \"jobs\" of \"lib\" can't be ") + v + "; it is from 2 to 4"), std::string::npos)
            << std::get<Error>(r).message;
    }
    EXPECT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"low", "3"}})));
    EXPECT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"low", "999999999999999999"}})));
    auto low = bind(t, {{"low", "2"}});
    ASSERT_TRUE(std::holds_alternative<Error>(low));
    EXPECT_NE(std::get<Error>(low).message.find("can't be 2; it is at least 3"), std::string::npos) << std::get<Error>(low).message;
    EXPECT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"high", "0"}})));
    EXPECT_TRUE(std::holds_alternative<BoundParams>(bind(t, {{"high", "5"}})));
    auto high = bind(t, {{"high", "6"}});
    ASSERT_TRUE(std::holds_alternative<Error>(high));
    EXPECT_NE(std::get<Error>(high).message.find("can't be 6; it is at most 5"), std::string::npos) << std::get<Error>(high).message;
}

// The command line's value, as -d checks it (rule 5).
TEST(DSL043, ParamFromTextChecksTheRange) {
    TaskDef t = task("task lib {\n  param jobs: int in 1..64 = 4\n  param retries: int? in 1.. = none\n}\n");
    auto ps = std::get<std::vector<ParamDecl>>(DeclaredParams(t));
    ASSERT_EQ(ps.size(), 2u);
    ASSERT_TRUE(ps[0].range);
    EXPECT_EQ(ps[0].range->min, std::optional<std::int64_t>(1));
    EXPECT_EQ(ps[0].range->max, std::optional<std::int64_t>(64));
    EXPECT_EQ(ps[0].range->Text(), "1..64");
    EXPECT_EQ(ps[1].range->Text(), "1..");
    EXPECT_FALSE(ps[0].allowed);
    auto bad = ParamFromText(t, ps[0], "65");
    ASSERT_TRUE(std::holds_alternative<std::string>(bad));
    EXPECT_EQ(std::get<std::string>(bad), "the parameter \"jobs\" of \"lib\" can't be 65; it is from 1 to 64");
    EXPECT_TRUE(std::holds_alternative<Value>(ParamFromText(t, ps[0], "64")));
    // none isn't checked against the range (rule 7).
    auto none = ParamFromText(t, ps[1], "none", true);
    ASSERT_TRUE(std::holds_alternative<Value>(none));
    EXPECT_TRUE(std::get<Value>(none).IsNone());
}

// The errors of the declaration (rule 3).
TEST(DSL043, ARangeThatAllowsNothingOrIsntOfAnIntParamIsAnError) {
    auto err = [](const std::string& decl) {
        TaskDef t = task("task lib {\n  param jobs: " + decl + "\n}\n");
        auto r = DeclaredParams(t);
        if (!std::holds_alternative<Error>(r)) return std::string("no error");
        const Error& e = std::get<Error>(r);
        return std::format("{}:{}: {}", e.pos.line, e.pos.col, e.message);
    };
    // At the range: line 2, column 22.
    EXPECT_EQ(err("int in 9..0"), "2:22: the range 9..0 of the param \"jobs\" allows no value: 9 is larger than 0");
    EXPECT_EQ(err("bool in ..1"), "2:23: the param \"jobs\" is a bool: a range, as ..1, is for an int param");
    EXPECT_EQ(err("duration in 1.."), "2:27: the param \"jobs\" is a duration: a range, as 1.., is for an int param");
    EXPECT_NE(err("int in 1..99999999999999999999").find("too large"), std::string::npos) << err("int in 1..99999999999999999999");
    EXPECT_EQ(err("int in 0..0"), "no error");
    EXPECT_EQ(err("int? in 7..7 = none"), "no error");
}

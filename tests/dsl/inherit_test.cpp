// A task defined from another with task <name> : <base> (DSL-019): what
// Inherit gives the new task, and how its requires and values are
// evaluated.
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

using namespace jolt::dsl;

namespace {

std::shared_ptr<const File> parse(const std::string& path, const std::string& text, FileKind kind) {
    ParseResult r = Parse(SourceFile{path, text, kind});
    EXPECT_FALSE(r.error) << r.error->String();
    return std::make_shared<const File>(std::move(*r.file));
}

const char* rulesText = R"(rule c {
  param sources: list<path> = []
  param defines: list<string> = []
  job {
    inputs  = sources
    outputs = ["c.o"]
    run     = ["cc"] + defines
  }
}

rule link {
  job {
    outputs = ["app"]
    run     = ["ld"]
  }
  export bin { files = outputs("app") }
}
)";

// The tasks of several recipes, by name, and the rules above.
class Tasks {
public:
    explicit Tasks(const std::vector<std::pair<std::string, std::string>>& recipes) {
        auto rf = CollectRules(parse("rules/r.rules", rulesText, FileKind::rules));
        rules_ = std::get<RuleFile>(rf);
        for (const auto& [path, text] : recipes) {
            auto ts = CollectTasks(parse(path, text, FileKind::build));
            if (auto* e = std::get_if<Error>(&ts)) {
                ADD_FAILURE() << e->String();
                continue;
            }
            for (auto& t : std::get<std::vector<TaskDef>>(ts)) tasks_.insert_or_assign(t.name, t);
        }
    }

    // The task, composed with its chain of bases from the first.
    TaskDef Composed(const std::string& name) const {
        const TaskDef& t = tasks_.at(name);
        if (t.base.empty()) return t;
        return Inherit(t, Composed(t.base));
    }

    std::variant<TaskEvaluation, Error> Evaluate(const std::string& name) const {
        TaskDef t = Composed(name);
        Config config;
        return EvaluateTask(
            t, {}, config,
            [&](const std::string& n) -> std::optional<RuleDef> {
                for (const auto& d : rules_.rules) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            },
            [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), Value::Map({}),
            name + "/");
    }

    std::vector<std::string> Requires(const std::string& name) const {
        TaskDef t = Composed(name);
        Config config;
        auto r = EvaluateRequires(t, {}, config, EvalContext(t.file));
        if (auto* e = std::get_if<Error>(&r)) {
            ADD_FAILURE() << e->String();
            return {};
        }
        std::vector<std::string> out;
        for (const auto& d : std::get<std::vector<DepRef>>(r)) out.push_back(d.task);
        return out;
    }

    const TaskDef& Def(const std::string& name) const { return tasks_.at(name); }

private:
    RuleFile rules_;
    std::map<std::string, TaskDef> tasks_;
};

TaskEvaluation ok(const std::variant<TaskEvaluation, Error>& r) {
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<TaskEvaluation>(r);
}

const DeclaredJob* jobOf(const TaskEvaluation& e, const std::string& output) {
    for (const auto& j : e.jobs) {
        if (j.outputs.at(0) == output) return &j;
    }
    return nullptr;
}

std::string text(const std::vector<Value>& vs) {
    std::string s;
    for (const auto& v : vs) s += (s.empty() ? "" : " ") + v.String();
    return s;
}

const char* baseRecipe = R"(task base {
  param mode: string = "fast"
  requires = [x, y]
  use rule.c
  use rule.link
  c.sources = ["src/a.c"]
  c.defines = ["BASE"]
  export bin { extra = ["e"] }
}
)";

}  // namespace

TEST(DSL019, TheBaseTaskIsNamedAndCollected) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  use rule.c\n}\n"}});
    EXPECT_EQ(ts.Def("derived").base, "base");
    EXPECT_EQ(ts.Def("derived").base_pos.line, 1);
    EXPECT_EQ(ts.Def("base").base, "");
}

TEST(DSL019, InheritPutsTheBasesPartsFirstAndKeepsTheirFiles) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  c.defines += [\"D\"]\n}\n"}});
    TaskDef t = ts.Composed("derived");
    EXPECT_EQ(t.name, "derived");
    EXPECT_EQ(t.base, "") << "composed";
    auto parts = PartsOf(t);
    ASSERT_EQ(parts.size(), 2u);
    EXPECT_EQ(parts[0].file, "base/jolt.build");
    EXPECT_TRUE(parts[0].inherited);
    EXPECT_EQ(parts[0].base_task, "base");
    EXPECT_EQ(parts[1].file, "d/jolt.build");
    EXPECT_FALSE(parts[1].inherited);
    // All of the base's statements, its use lines and export blocks too.
    EXPECT_EQ(parts[0].stmts.size(), ts.Def("base").stmt->body->stmts.size());
}

TEST(DSL019, TheNewTaskGetsTheBasesParams) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  param extra: bool = false\n}\n"}});
    auto ps = DeclaredParams(ts.Composed("derived"));
    ASSERT_TRUE(std::holds_alternative<std::vector<ParamDecl>>(ps)) << std::get<Error>(ps).String();
    std::vector<std::string> names;
    for (const auto& p : std::get<std::vector<ParamDecl>>(ps)) names.push_back(p.name);
    EXPECT_EQ(names, (std::vector<std::string>{"mode", "extra"})) << "the base's first";
}

TEST(DSL019, TheNewTaskGetsTheBasesValuesRulesAndExportBlocks) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  c.defines += [\"D\"]\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    EXPECT_EQ(e.rules, (std::vector<std::string>{"c", "link"}));
    ASSERT_EQ(e.jobs.size(), 2u);
    EXPECT_EQ(text(jobOf(e, "c.o")->run), "\"cc\" \"BASE\" \"D\"");
    ASSERT_TRUE(e.exports.find("bin") != e.exports.end()) << "the base's export block is inherited";
    EXPECT_TRUE(e.exports.at("bin").contains("extra"));
}

TEST(DSL019, AnInheritedRelativePathStaysRelativeToTheBasesRecipe) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  c.defines += [\"D\"]\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    const DeclaredJob* j = jobOf(e, "c.o");
    ASSERT_NE(j, nullptr);
    EXPECT_EQ(text(j->inputs), "path:base/src/a.c");
}

TEST(DSL019, AssignmentReplacesAnInheritedValueAndPlusEqualsAppends) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  c.sources = [\"b.c\"]\n  c.defines += [\"MORE\"]\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    const DeclaredJob* j = jobOf(e, "c.o");
    ASSERT_NE(j, nullptr);
    EXPECT_EQ(text(j->inputs), "path:d/b.c");
    EXPECT_EQ(text(j->run), "\"cc\" \"BASE\" \"MORE\"");
}

TEST(DSL019, AnInheritedValueNoRuleOfTheNewTaskDeclaresIsNotAnError) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.link\n  c.defines = [\"X\"]\n}\n"}, {"d/jolt.build", "task derived : base {\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    EXPECT_EQ(e.rules, std::vector<std::string>{"link"});
}

TEST(DSL019, AValueInTheNewTasksOwnBodyMustBeDeclaredByOneOfItsRules) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.link\n}\n"}, {"d/jolt.build", "task derived : base {\n  use rule.link { }\n  c.defines += [\"X\"]\n}\n"}});
    auto r = ts.Evaluate("derived");
    ASSERT_TRUE(std::holds_alternative<Error>(r)) << "c isn't one of its rules";
    EXPECT_EQ(std::get<Error>(r).path, "d/jolt.build");
    EXPECT_EQ(std::get<Error>(r).pos.line, 3);
}

TEST(DSL019, ValuesInTheBasesUseBlocksArePassedOn) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.c {\n    defines = [\"BLOCK\"]\n  }\n}\n"}, {"d/jolt.build", "task derived : base {\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    ASSERT_EQ(e.jobs.size(), 1u);
    EXPECT_EQ(text(e.jobs[0].run), "\"cc\" \"BLOCK\"");
}

TEST(DSL019, AUseBlockOfTheNewTaskAmendsTheInheritedOne) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.c {\n    defines = [\"BLOCK\"]\n  }\n}\n"},
              {"d/jolt.build", "task derived : base {\n  use rule.c { defines += [\"MORE\"] }\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    EXPECT_EQ(e.rules, std::vector<std::string>{"c"}) << "the rule runs once";
    ASSERT_EQ(e.jobs.size(), 1u);
    EXPECT_EQ(text(e.jobs[0].run), "\"cc\" \"BLOCK\" \"MORE\"");
}

TEST(DSL019, AUseLineOfAnInheritedRuleWithoutABlockIsAnError) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.c\n}\n"}, {"d/jolt.build", "task derived : base {\n  use rule.c\n}\n"}});
    auto r = ts.Evaluate("derived");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_EQ(std::get<Error>(r).path, "d/jolt.build");
    EXPECT_EQ(std::get<Error>(r).pos.line, 2);
    EXPECT_NE(std::get<Error>(r).message.find("base/jolt.build line 2"), std::string::npos) << std::get<Error>(r).message;
    EXPECT_NE(std::get<Error>(r).message.find("already uses rule.c"), std::string::npos) << std::get<Error>(r).message;
}

TEST(DSL019, AMiddleTaskAmendsTheFirstsUseBlockAndTheLastAmendsItAgain) {
    Tasks ts({{"base/jolt.build", "task base {\n  use rule.c { defines = [\"A\"] }\n}\n"},
              {"m/jolt.build", "task middle : base {\n  use rule.c { defines += [\"B\"] }\n}\n"},
              {"d/jolt.build", "task derived : middle {\n  use rule.c { defines += [\"C\"] }\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    ASSERT_EQ(e.jobs.size(), 1u);
    EXPECT_EQ(text(e.jobs[0].run), "\"cc\" \"A\" \"B\" \"C\"");
}

TEST(DSL019, ATaskMayUseARuleTwiceItself) {
    Tasks ts({{"d/jolt.build", "task t {\n  use rule.c { defines = [\"A\"] }\n  use rule.c { defines = [\"B\"] }\n}\n"}});
    const auto e = ok(ts.Evaluate("t"));
    EXPECT_EQ(e.rules, (std::vector<std::string>{"c", "c"}));
}

TEST(DSL019, RedeclaringAnInheritedParamWithTheSameTypeReplacesItsDefault) {
    Tasks ts({{"base/jolt.build", "task base {\n  param board: string\n}\n"}, {"d/jolt.build", "task derived : base {\n  param board: string = \"nrf52\"\n}\n"}});
    auto ps = DeclaredParams(ts.Composed("derived"));
    ASSERT_TRUE(std::holds_alternative<std::vector<ParamDecl>>(ps)) << std::get<Error>(ps).String();
    const auto& list = std::get<std::vector<ParamDecl>>(ps);
    ASSERT_EQ(list.size(), 1u);
    EXPECT_NE(list[0].default_value, nullptr);
    EXPECT_EQ(list[0].file, "d/jolt.build");
}

TEST(DSL019, RedeclaringAParamInOneTaskIsStillAnError) {
    Tasks ts({{"d/jolt.build", "task t {\n  param board: string\n  param board: string = \"x\"\n}\n"}});
    auto ps = DeclaredParams(ts.Def("t"));
    ASSERT_TRUE(std::holds_alternative<Error>(ps));
    EXPECT_EQ(std::get<Error>(ps).pos.line, 3);
}

TEST(DSL019, ATaskDerivedFromAnotherReplacesItsUseConfigLine) {
    Tasks ts({{"base/jolt.build", "task base {\n  use config.a\n}\n"}, {"d/jolt.build", "task derived : base {\n  use config.b\n}\n"}});
    auto pin = PinnedConfigOf(ts.Composed("derived"));
    ASSERT_TRUE(std::holds_alternative<std::optional<PinnedConfig>>(pin)) << std::get<Error>(pin).String();
    ASSERT_TRUE(std::get<std::optional<PinnedConfig>>(pin).has_value());
    EXPECT_EQ(std::get<std::optional<PinnedConfig>>(pin)->name, "b");
    auto inherited = PinnedConfigOf(ts.Composed("base"));
    EXPECT_EQ(std::get<std::optional<PinnedConfig>>(inherited)->name, "a");
}

TEST(DSL019, AnAbstractTaskIsCollectedAsAbstract) {
    Tasks ts({{"base/jolt.build", "abstract task base {\n  param board: string\n}\n\ntask fw : base {\n}\n"}});
    EXPECT_TRUE(ts.Def("base").abstract_);
    EXPECT_FALSE(ts.Def("fw").abstract_);
}

TEST(DSL019, RequiresPlusEqualsAddsToTheBasesDependencies) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  requires += [z]\n}\n"}});
    EXPECT_EQ(ts.Requires("derived"), (std::vector<std::string>{"x", "y", "z"}));
}

TEST(DSL019, RequiresEqualsReplacesTheBasesDependencies) {
    Tasks ts({{"base/jolt.build", baseRecipe}, {"d/jolt.build", "task derived : base {\n  requires = [z]\n}\n"}});
    EXPECT_EQ(ts.Requires("derived"), std::vector<std::string>{"z"});
}

TEST(DSL019, AChainOfBasesIsAppliedFromTheFirst) {
    Tasks ts({{"base/jolt.build", baseRecipe},
              {"m/jolt.build", "task middle : base {\n  c.defines += [\"MIDDLE\"]\n  requires += [m]\n}\n"},
              {"d/jolt.build", "task derived : middle {\n  c.defines += [\"LAST\"]\n}\n"}});
    const auto e = ok(ts.Evaluate("derived"));
    ASSERT_EQ(e.jobs.size(), 2u);
    EXPECT_EQ(text(jobOf(e, "c.o")->run), "\"cc\" \"BASE\" \"MIDDLE\" \"LAST\"");
    EXPECT_EQ(ts.Requires("derived"), (std::vector<std::string>{"x", "y", "m"}));
}

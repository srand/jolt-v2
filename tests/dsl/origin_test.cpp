// Where each rule param's value came from, as the evaluator records it for
// jolt inspect (ENGINE-009): presets (DSL-020), base tasks (DSL-019),
// classes and components (DSL-010), use blocks and provides (DSL-008), and
// per-file values (DSL-012).
#include "dsl/classes.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace jolt::dsl;

namespace {

const char* rulesText = R"(rule r {
  param sources: list<path> = []
  param flags: list<string> = []
  param mode: string = "plain"
  param defs: list<string> = [] per_file
}

rule r.p {
  provides flags += ["provided"]
}

rule tidy.run {
  param sources: list<path> = []
  param defines: list<string> = [] per_file
}
)";

class Recipes {
public:
    Recipes() { add("rules/r.rules", rulesText, FileKind::rules); }

    void add(const std::string& path, const std::string& text, FileKind kind) {
        ParseResult r = Parse(SourceFile{path, text, kind});
        ASSERT_FALSE(r.error) << r.error->String();
        auto f = std::make_shared<const File>(std::move(*r.file));
        if (kind == FileKind::rules) {
            auto rf = CollectRules(f);
            ASSERT_TRUE(std::holds_alternative<RuleFile>(rf)) << std::get<Error>(rf).String();
            for (auto& d : std::get<RuleFile>(rf).rules) rules_.push_back(d);
        } else if (kind == FileKind::classes) {
            auto cs = CollectClasses(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<ClassDef>>(cs)) << std::get<Error>(cs).String();
            for (auto& c : std::get<std::vector<ClassDef>>(cs)) classes_.push_back(c);
        } else {
            auto ts = CollectTasks(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(ts)) << std::get<Error>(ts).String();
            for (auto& t : std::get<std::vector<TaskDef>>(ts)) tasks_.push_back(t);
            auto ps = CollectPresets(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<PresetDef>>(ps)) << std::get<Error>(ps).String();
            for (auto& p : std::get<std::vector<PresetDef>>(ps)) presets_.push_back(p);
            auto cs = CollectComponents(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<ComponentDef>>(cs)) << std::get<Error>(cs).String();
            for (auto& c : std::get<std::vector<ComponentDef>>(cs)) components_.push_back(c);
        }
    }

    // A task of the recipes, with its base's statements first, or one a
    // component generates.
    TaskDef task(const std::string& name) {
        for (const auto& c : components_) {
            auto ts = ExpandComponent(c, [this](const std::string& n) -> std::optional<ClassDef> {
                for (const auto& d : classes_) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            });
            if (auto* e = std::get_if<Error>(&ts)) ADD_FAILURE() << e->String();
            else {
                for (const auto& t : std::get<std::vector<TaskDef>>(ts)) {
                    if (t.name == name) return t;
                }
            }
        }
        for (const auto& t : tasks_) {
            if (t.name != name) continue;
            if (t.base.empty()) return t;
            return Inherit(t, task(t.base));
        }
        ADD_FAILURE() << "no task " << name;
        return {};
    }

    TaskEvaluation evaluate(const std::string& name) {
        TaskDef t = task(name);
        auto r = EvaluateTask(
            t, {}, config_,
            [this](const std::string& n) -> std::optional<RuleDef> {
                for (const auto& d : rules_) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            },
            [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), Value::Map({}), name + "/",
            [this](const std::string& n) -> std::optional<PresetDef> {
                for (const auto& d : presets_) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            },
            /*inspect=*/true);
        if (auto* e = std::get_if<Error>(&r)) {
            ADD_FAILURE() << e->String();
            return {};
        }
        return std::get<TaskEvaluation>(r);
    }

private:
    Config config_;
    std::vector<RuleDef> rules_;
    std::vector<ClassDef> classes_;
    std::vector<TaskDef> tasks_;
    std::vector<PresetDef> presets_;
    std::vector<ComponentDef> components_;
};

const RuleParamValue* param(const TaskEvaluation& e, const std::string& rule, const std::string& name) {
    for (const auto& r : e.rule_params) {
        if (r.rule != rule) continue;
        for (const auto& p : r.params) {
            if (p.name == name) return &p;
        }
    }
    return nullptr;
}

}  // namespace

TEST(ENGINE009, EachRuleParamHasItsValueAndOriginInTheRulesOrder) {
    Recipes rs;
    rs.add("lib/jolt.build", "task lib {\n  use rule.r\n  r.mode = \"fast\"\n}\n", FileKind::build);
    auto e = rs.evaluate("lib");
    ASSERT_EQ(e.rule_params.size(), 1u);
    EXPECT_EQ(e.rule_params[0].rule, "r");
    ASSERT_EQ(e.rule_params[0].params.size(), 4u);
    EXPECT_EQ(e.rule_params[0].params[0].name, "r.sources");
    const auto* mode = param(e, "r", "r.mode");
    ASSERT_TRUE(mode);
    EXPECT_EQ(mode->value, Value::String("fast"));
    EXPECT_EQ(mode->origin.kind, "task");
    EXPECT_EQ(mode->origin.name, "lib");
    EXPECT_EQ(mode->origin.file, "lib/jolt.build");
    EXPECT_EQ(mode->origin.pos.line, 3);
    EXPECT_FALSE(mode->origin.others);
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->origin.kind, "default");
    EXPECT_EQ(flags->origin.file, "rules/r.rules");
    EXPECT_EQ(flags->origin.pos.line, 3);
}

TEST(ENGINE009, AnAssignmentAfterAnAppendIsTheOnlyContribution) {
    Recipes rs;
    rs.add("lib/jolt.build", "task lib {\n  use rule.r\n  use preset.p\n  r.flags = [\"b\"]\n}\n\npreset p {\n  r.flags += [\"a\"]\n}\n", FileKind::build);
    auto e = rs.evaluate("lib");
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->value, Value::List({Value::String("b")}));
    EXPECT_EQ(flags->origin.kind, "task");
    EXPECT_EQ(flags->origin.pos.line, 4);
    EXPECT_FALSE(flags->origin.others);
}

TEST(ENGINE009, AnAppendAfterAnAssignmentSaysThatOthersBuiltTheValue) {
    Recipes rs;
    rs.add("lib/jolt.build", "task lib {\n  use rule.r\n  use preset.p\n  r.flags += [\"b\"]\n}\n\npreset p {\n  r.flags = [\"a\"]\n}\n", FileKind::build);
    auto e = rs.evaluate("lib");
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->value, Value::List({Value::String("a"), Value::String("b")}));
    EXPECT_EQ(flags->origin.kind, "task");
    EXPECT_EQ(flags->origin.pos.line, 4);
    EXPECT_TRUE(flags->origin.others);
}

TEST(ENGINE009, APresetThatAnotherPresetUsesIsNamedForItsOwnValues) {
    Recipes rs;
    rs.add("lib/jolt.build",
           "task lib {\n  use rule.r\n  use preset.outer\n}\n\npreset outer {\n  use preset.inner\n  r.flags += [\"o\"]\n}\n\npreset inner {\n  r.mode = \"i\"\n  r.flags = [\"i\"]\n}\n",
           FileKind::build);
    auto e = rs.evaluate("lib");
    const auto* mode = param(e, "r", "r.mode");
    ASSERT_TRUE(mode);
    EXPECT_EQ(mode->origin.kind, "preset");
    EXPECT_EQ(mode->origin.name, "inner");
    EXPECT_EQ(mode->origin.file, "lib/jolt.build");
    EXPECT_EQ(mode->origin.pos.line, 12);
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->value, Value::List({Value::String("i"), Value::String("o")}));
    EXPECT_EQ(flags->origin.name, "outer");
    EXPECT_EQ(flags->origin.pos.line, 8);
    EXPECT_TRUE(flags->origin.others);
}

TEST(ENGINE009, ABaseTasksValueNamesTheBaseTask) {
    Recipes rs;
    rs.add("base/jolt.build", "task base {\n  r.mode = \"b\"\n}\n\ntask top : base {\n  use rule.r\n  r.flags = [\"t\"]\n}\n", FileKind::build);
    auto e = rs.evaluate("top");
    const auto* mode = param(e, "r", "r.mode");
    ASSERT_TRUE(mode);
    EXPECT_EQ(mode->origin.kind, "base_task");
    EXPECT_EQ(mode->origin.name, "base");
    EXPECT_EQ(mode->origin.pos.line, 2);
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->origin.kind, "task");
    EXPECT_EQ(flags->origin.name, "top");
}

TEST(ENGINE009, ClassAndComponentValuesNameTheClassAndTheComponent) {
    Recipes rs;
    rs.add("rules/c.classes", "class c {\n  param m: string\n  task ${name}.x {\n    use rule.r\n    r.mode = m\n  }\n}\n", FileKind::classes);
    rs.add("net/jolt.build", "component net {\n  use class.c\n  m = \"cm\"\n  task net.x {\n    r.flags += [\"z\"]\n  }\n}\n", FileKind::build);
    auto e = rs.evaluate("net.x");
    const auto* mode = param(e, "r", "r.mode");
    ASSERT_TRUE(mode);
    EXPECT_EQ(mode->value, Value::String("cm"));
    EXPECT_EQ(mode->origin.kind, "class");
    EXPECT_EQ(mode->origin.name, "c");
    EXPECT_EQ(mode->origin.file, "rules/c.classes");
    EXPECT_EQ(mode->origin.pos.line, 5);
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->origin.kind, "component");
    EXPECT_EQ(flags->origin.name, "net");
    EXPECT_EQ(flags->origin.file, "net/jolt.build");
    EXPECT_EQ(flags->origin.pos.line, 5);
}

TEST(ENGINE009, UseBlocksAndProvidedValuesAreNamed) {
    Recipes rs;
    rs.add("lib/jolt.build", "task lib {\n  use rule.r.p\n  use rule.r {\n    mode = \"u\"\n  }\n}\n", FileKind::build);
    auto e = rs.evaluate("lib");
    ASSERT_EQ(e.rule_params.size(), 2u);
    EXPECT_EQ(e.rule_params[0].rule, "r.p");
    EXPECT_TRUE(e.rule_params[0].params.empty());
    const auto* mode = param(e, "r", "r.mode");
    ASSERT_TRUE(mode);
    EXPECT_EQ(mode->origin.kind, "use_block");
    EXPECT_EQ(mode->origin.file, "lib/jolt.build");
    EXPECT_EQ(mode->origin.pos.line, 4);
    const auto* flags = param(e, "r", "r.flags");
    ASSERT_TRUE(flags);
    EXPECT_EQ(flags->value, Value::List({Value::String("provided")}));
    EXPECT_EQ(flags->origin.kind, "provided");
    EXPECT_EQ(flags->origin.name, "r.p");
    EXPECT_EQ(flags->origin.file, "rules/r.rules");
    EXPECT_EQ(flags->origin.pos.line, 9);
}

TEST(ENGINE009, PerFileValuesOnlyWhereTheyDiffer) {
    Recipes rs;
    rs.add("lib/jolt.build",
           "task lib {\n  use rule.r\n  r.sources = [\"a.c\", \"b.c\", \"c.c\"]\n  r.defs = [\"X\"]\n  file \"b.c\" {\n    r.defs = [\"Y\"]\n  }\n  file \"*.c\" {\n"
           "    r.defs += [\"Z\"]\n  }\n  file \"c.c\" {\n    r.defs = [\"X\"]\n  }\n}\n",
           FileKind::build);
    auto e = rs.evaluate("lib");
    // a.c: X, Z (the *.c block); b.c: Y, Z (the *.c block); c.c: X again (the c.c block), as task-wide.
    ASSERT_EQ(e.per_file.size(), 2u);
    EXPECT_EQ(e.per_file[0].source, Value::Path("lib/a.c"));
    ASSERT_EQ(e.per_file[0].params.size(), 1u);
    EXPECT_EQ(e.per_file[0].params[0].name, "r.defs");
    EXPECT_EQ(e.per_file[0].params[0].value, Value::List({Value::String("X"), Value::String("Z")}));
    EXPECT_EQ(e.per_file[0].params[0].pos.line, 8);
    EXPECT_EQ(e.per_file[1].source, Value::Path("lib/b.c"));
    EXPECT_EQ(e.per_file[1].params[0].value, Value::List({Value::String("Y"), Value::String("Z")}));
    EXPECT_EQ(e.per_file[1].params[0].file, "lib/jolt.build");
    EXPECT_EQ(e.per_file[1].params[0].pos.line, 8);
}

// A per_file param whose use block reads a task-scope value gets that
// value's per-file values (DSL-012, DSL-008), and inspect lists them as the
// jobs get them, with the file block that changed them.
TEST(ENGINE009, PerFileValuesThatReachAParamThroughItsUseBlockAreListed) {
    Recipes rs;
    rs.add("lib/jolt.build",
           "task lib {\n  use rule.r\n  r.sources = [\"a.c\", \"b.c\"]\n  r.defs = [\"X\"]\n  use rule.tidy.run {\n    sources = r.sources\n"
           "    defines = r.defs\n  }\n  file \"b.c\" {\n    r.defs += [\"Y\"]\n  }\n}\n",
           FileKind::build);
    auto e = rs.evaluate("lib");
    const auto* defines = param(e, "tidy.run", "tidy.defines");
    ASSERT_TRUE(defines);
    EXPECT_EQ(defines->value, Value::List({Value::String("X")}));
    EXPECT_EQ(defines->origin.kind, "use_block");
    EXPECT_EQ(defines->origin.pos.line, 7);
    // a.c: no file block matches it.
    ASSERT_EQ(e.per_file.size(), 1u);
    EXPECT_EQ(e.per_file[0].source, Value::Path("lib/b.c"));
    ASSERT_EQ(e.per_file[0].params.size(), 2u);
    EXPECT_EQ(e.per_file[0].params[0].name, "r.defs");
    EXPECT_EQ(e.per_file[0].params[0].value, Value::List({Value::String("X"), Value::String("Y")}));
    const auto& tidy = e.per_file[0].params[1];
    EXPECT_EQ(tidy.name, "tidy.defines");
    EXPECT_EQ(tidy.value, Value::List({Value::String("X"), Value::String("Y")}));
    // Where it changed: the file block that set the value its use block reads.
    EXPECT_EQ(tidy.file, "lib/jolt.build");
    EXPECT_EQ(tidy.pos.line, 9);
}

// A per_file param changed both by a file block that sets the value its use
// block reads and by one that sets its own address names the later one. Its
// use block's += builds on the file block's value at its own address, which
// comes first (DSL-012 rule 11).
TEST(ENGINE009, APerFileValueThroughAUseBlockNamesTheLastFileBlockThatChangedIt) {
    auto lib = [](const std::string& op) {
        return "task lib {\n  use rule.r\n  r.sources = [\"a.c\"]\n  use rule.tidy.run {\n    sources = r.sources\n    defines " + op +
               " r.defs + [\"T\"]\n  }\n  file \"*.c\" {\n    r.defs += [\"A\"]\n  }\n  file \"a.c\" {\n    tidy.defines += [\"B\"]\n  }\n}\n";
    };
    Recipes rs;
    rs.add("lib/jolt.build", lib("+="), FileKind::build);
    auto e = rs.evaluate("lib");
    ASSERT_EQ(e.per_file.size(), 1u);
    ASSERT_EQ(e.per_file[0].params.size(), 2u);
    const auto& tidy = e.per_file[0].params[1];
    EXPECT_EQ(tidy.name, "tidy.defines");
    EXPECT_EQ(tidy.value, Value::List({Value::String("B"), Value::String("A"), Value::String("T")}));
    EXPECT_EQ(tidy.pos.line, 11);
}

// A use block's = replaces the file block's value at its own address, so
// the file block that changed it is the one setting the value it reads
// (DSL-012 rule 11, S13).
TEST(ENGINE009, AUseBlocksAssignmentReplacesAFileBlocksValueInThePerFileValues) {
    Recipes rs;
    rs.add("lib/jolt.build",
           "task lib {\n  use rule.r\n  r.sources = [\"a.c\"]\n  use rule.tidy.run {\n    sources = r.sources\n    defines = r.defs + [\"T\"]\n  }\n"
           "  file \"*.c\" {\n    r.defs += [\"A\"]\n  }\n  file \"a.c\" {\n    tidy.defines += [\"B\"]\n  }\n}\n",
           FileKind::build);
    auto e = rs.evaluate("lib");
    ASSERT_EQ(e.per_file.size(), 1u);
    ASSERT_EQ(e.per_file[0].params.size(), 2u);
    const auto& tidy = e.per_file[0].params[1];
    EXPECT_EQ(tidy.name, "tidy.defines");
    EXPECT_EQ(tidy.value, Value::List({Value::String("A"), Value::String("T")}));
    EXPECT_EQ(tidy.pos.line, 8);
}

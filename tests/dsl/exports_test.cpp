// A task's named artifacts and its dependencies' artifacts (DSL-009), and
// the environment variables and toolchain a task exports (DSL-016), as one
// task instance's evaluation finds them.
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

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

// A library rule whose headers artifact has a typed field, and whose job,
// after the export block, reads the task's own artifact; a consumer rule
// that reads its dependencies' headers.
const char* rulesText = R"(rule library {
  export headers {
    incpaths: list<path> = []
    defines: list<string> = []
  }
  job {
    outputs = ["lib.a"]
    run     = ["ar"] + exports.headers.incpaths
  }
  export archive { files = outputs(".a") }
}

rule consumer {
  job {
    outputs = ["main.o"]
    run     = ["cc"] + deps.headers.incpaths + deps.headers.defines
  }
}
)";

// Evaluates the task "t" of t/jolt.build with the rules above, its rules
// reading deps as its dependencies' artifacts.
std::variant<TaskEvaluation, Error> evaluate(const std::string& build, const Value& deps = Value::Map({})) {
    auto rf = CollectRules(parse("rules/r.rules", rulesText, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    const RuleFile file = std::get<RuleFile>(rf);
    auto ts = CollectTasks(parse("t/jolt.build", build, FileKind::build));
    if (auto* e = std::get_if<Error>(&ts)) return *e;
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    Config config;
    return EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : file.rules) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), deps, "t/");
}

TaskEvaluation ok(const std::variant<TaskEvaluation, Error>& r) {
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<TaskEvaluation>(r);
}

Error err(const std::variant<TaskEvaluation, Error>& r) {
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error";
        return {};
    }
    return std::get<Error>(r);
}

std::string args(const TaskEvaluation& e, const std::string& output) {
    for (const auto& j : e.jobs) {
        if (j.outputs.at(0) != output) continue;
        std::string s;
        for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
        return s;
    }
    ADD_FAILURE() << "no job with the output " << output;
    return {};
}

std::string field(const TaskEvaluation& e, const std::string& artifact, const std::string& name) {
    auto a = e.exports.find(artifact);
    if (a == e.exports.end()) return "(no artifact)";
    auto f = a->second.find(name);
    return f == a->second.end() ? "(no field)" : f->second.String();
}

}  // namespace

// ---- DSL-009

TEST(DSL009, ATaskExportsTheNamedArtifactsItsRulesDefine) {
    const auto e = ok(evaluate("task t {\n  use rule.library\n}\n"));
    EXPECT_EQ(field(e, "headers", "incpaths"), "[]");
    EXPECT_EQ(field(e, "archive", "files"), "[out:t/library#0/lib.a]");
}

TEST(DSL009, AStringInATypedListOfPathsBecomesAPathRelativeToTheRecipe) {
    const auto e = ok(evaluate("task t {\n  use rule.library\n  export headers { incpaths = [\"include\", \"gen/inc\"] }\n}\n"));
    EXPECT_EQ(field(e, "headers", "incpaths"), "[path:t/include, path:t/gen/inc]");
}

TEST(DSL009, AStringInATypedListOfStringsStaysAString) {
    const auto e = ok(evaluate("task t {\n  use rule.library\n  export headers { defines = [\"X=1\"] }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"X=1\"]");
}

TEST(DSL009, TheTasksExportBlockIsAppliedBeforeTheRulesLaterStatements) {
    const auto e = ok(evaluate("task t {\n  use rule.library\n  export headers { incpaths = [\"include\"] }\n}\n"));
    EXPECT_EQ(args(e, "lib.a"), "\"ar\" \"${path:t/include}\"");
}

TEST(DSL009, PlusEqualsInATasksExportBlockAddsToTheRulesValue) {
    const auto e = ok(evaluate(
        "task t {\n  use rule.library\n  export headers { incpaths = [\"a\"] }\n  export headers { incpaths += [\"b\"] }\n}\n"));
    EXPECT_EQ(field(e, "headers", "incpaths"), "[path:t/a, path:t/b]");
}

TEST(DSL009, ATaskCantDeclareAFieldsType) {
    auto e = err(evaluate("task t {\n  use rule.library\n  export headers {\n    incpaths: list<path> = []\n  }\n}\n"));
    EXPECT_EQ(e.path, "t/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("a field's type is declared in the rule's export block"), std::string::npos) << e.message;
}

TEST(DSL009, AddingToAFieldThatIsntAListIsAnError) {
    auto e = err(evaluate("task t {\n  use rule.library\n  export info { name = \"x\" }\n  export info { name += [\"y\"] }\n}\n"));
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("the field \"name\" isn't one"), std::string::npos) << e.message;
}

TEST(DSL009, RulesReadTheDependenciesArtifactsAsDeps) {
    Value deps = Value::Map({{"headers", Value::Map({{"incpaths", Value::List({Value::Path("lib/include")})},
                                                     {"defines", Value::List({Value::String("LIB=1")})}})}});
    const auto e = ok(evaluate("task t {\n  use rule.consumer\n}\n", deps));
    EXPECT_EQ(args(e, "main.o"), "\"cc\" \"${path:lib/include}\" \"LIB=1\"");
}

// ---- DSL-016

TEST(DSL016, AnExportEnvBlockExportsAssignmentsAndAdditionsInOrder) {
    const auto e = ok(evaluate(
        "task t {\n  use rule.library\n  export env {\n    SDK = \"${root}/sdk\"\n    PATH += [\"${root}/bin\", \"${root}/sbin\"]\n  }\n}\n"));
    ASSERT_EQ(e.env_exports.size(), 2u);
    EXPECT_EQ(e.env_exports[0].name, "SDK");
    EXPECT_EQ(e.env_exports[0].op, "=");
    ASSERT_EQ(e.env_exports[0].values.size(), 1u);
    EXPECT_EQ(e.env_exports[0].values[0].String(), "\"${root}/sdk\"") << "${root} stays a placeholder";
    EXPECT_EQ(e.env_exports[0].file, "t/jolt.build");
    EXPECT_EQ(e.env_exports[0].pos.line, 4);
    EXPECT_EQ(e.env_exports[1].name, "PATH");
    EXPECT_EQ(e.env_exports[1].op, "+=");
    ASSERT_EQ(e.env_exports[1].values.size(), 2u);
    EXPECT_EQ(e.env_exports[1].values[1].String(), "\"${root}/sbin\"");
    EXPECT_TRUE(e.exports.find("env") == e.exports.end()) << "env isn't an ordinary named artifact";
}

TEST(DSL016, ExportingAVariableTheSandboxSetsIsAnErrorNamingItAndTheLocation) {
    for (const char* name : {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "USER", "LOGNAME", "SystemRoot",
                             "NUMBER_OF_PROCESSORS"}) {
        auto e = err(evaluate(std::string("task t {\n  use rule.library\n  export env {\n    ") + name + " = \"x\"\n  }\n}\n"));
        EXPECT_EQ(e.path, "t/jolt.build") << name;
        EXPECT_EQ(e.pos.line, 4) << name;
        EXPECT_NE(e.message.find(std::string(name) + " is set by the sandbox"), std::string::npos) << e.message;
    }
}

TEST(DSL016, SettingPathWithEqualsIsAnErrorButAddingToItIsnt) {
    auto e = err(evaluate("task t {\n  use rule.library\n  export env {\n    PATH = \"/bin\"\n  }\n}\n"));
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("PATH can only be added to"), std::string::npos) << e.message;
    ok(evaluate("task t {\n  use rule.library\n  export env {\n    PATH += [\"${root}/bin\"]\n  }\n}\n"));
}

TEST(DSL016, AnExportEnvBlockHoldsOnlyAssignments) {
    auto e = err(evaluate("task t {\n  use rule.library\n  export env {\n    job { }\n  }\n}\n"));
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("an export env block holds NAME = \"value\""), std::string::npos) << e.message;
}

TEST(DSL016, ExportToolchainIsANamedArtifact) {
    const auto e = ok(evaluate(
        "task t {\n  use rule.library\n  export toolchain {\n    kind = \"gcc\"\n    cc = \"bin/gcc\"\n    cxx = \"bin/g++\"\n    ar = \"bin/ar\"\n  }\n}\n"));
    EXPECT_EQ(field(e, "toolchain", "kind"), "\"gcc\"");
    EXPECT_EQ(field(e, "toolchain", "cxx"), "\"bin/g++\"");
}

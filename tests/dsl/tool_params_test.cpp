// Tool-valued params of rules (DSL-008 rules 32 to 34), and a task's export
// block that reads the result of the use line that applies it (DSL-008
// rule 18), as one task instance's evaluation finds them. The builds that
// run a tool param's program are in tests/acceptance/tool_params_test.cpp.
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <algorithm>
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

// rule idl.gen of DSL-008-S52, and rule tree.gen of DSL-008-S59 and S60.
const char* rulesText = R"(rule idl.gen {
  param idlc: tool = host.idlc
  param idls: list<path>
  job {
    inputs  = idls
    outputs = ["gen/"]
    run     = ["${idlc}", "--out=${out}/gen"] + idls
  }
}

rule idl.named {
  param idlc: tool = host.idlc
  job {
    outputs = ["x"]
    run     = ["${idlc.compile}"]
  }
}

rule idl.unused {
  param idlc: tool = host.idlc
  param other: tool = host.other
  job {
    outputs = ["x"]
    run     = ["${idlc}"]
  }
}

rule tree.gen {
  job {
    outputs = ["tree/"]
    run     = ["gen", "${out}/tree"]
  }
  provides dir = outputs("tree/")[0]
  export headers { incpaths: list<path> = [] }
  provides docs = outputs("tree/")[0]
}
)";

std::variant<TaskEvaluation, Error> evaluateWith(const std::string& rules, const std::string& build) {
    auto rf = CollectRules(parse("build/rules/idl.rules", rules, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    const RuleFile file = std::get<RuleFile>(rf);
    auto ts = CollectTasks(parse("api/jolt.build", build, FileKind::build));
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
        // The host programs build/rules/hosts.rules defines (DSL-015).
        [](const std::string& n) -> std::optional<HostDef> {
            if (n != "idlc" && n != "other") return std::nullopt;
            HostDef h;
            h.name = n;
            h.file = "build/rules/hosts.rules";
            return h;
        },
        EvalContext(t.file), Value::Map({}), "api/");
}

std::variant<TaskEvaluation, Error> evaluate(const std::string& build) { return evaluateWith(rulesText, build); }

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

std::string args(const DeclaredJob& j) {
    std::string s;
    for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
    return s;
}

bool has(const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); }

}  // namespace

// ---- DSL-008 rules 32 to 34: tool params

TEST(DSL008, S52_AToolParamDefaultsToAHostProgram) {
    const auto e = ok(evaluate("task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n}\n"));
    ASSERT_EQ(e.jobs.size(), 1u);
    // ${idlc} is ${host.idlc}: the job runs the host program idlc, whose
    // identity is part of its fingerprint (DSL-015).
    EXPECT_EQ(args(e.jobs[0]), "\"${host.idlc}\" \"--out=${out}/gen\" \"${path:api/api.idl}\"");
    EXPECT_TRUE(has(e.jobs[0].hosts, "idlc"));
    EXPECT_TRUE(e.tools.empty());
}

TEST(DSL008, S53_ATaskSetsAToolParamInTaskScopeToTheProgramOfATask) {
    const auto e = ok(evaluate("task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  idl.idlc = task idlc@exec\n}\n"));
    ASSERT_EQ(e.jobs.size(), 1u);
    // The param works as a tool line naming the task (DSL-008 rule 33).
    EXPECT_EQ(args(e.jobs[0]), "\"${tool:idlc}\" \"--out=${out}/gen\" \"${path:api/api.idl}\"");
    EXPECT_TRUE(has(e.jobs[0].tools, "idlc"));
    EXPECT_FALSE(has(e.jobs[0].hosts, "idlc"));
    ASSERT_EQ(e.tools.size(), 1u);
    EXPECT_EQ(e.tools[0].name, "idlc");
    EXPECT_EQ(e.tools[0].param, "idlc");
    EXPECT_EQ(e.tools[0].dep.task, "idlc");
    EXPECT_TRUE(e.tools[0].dep.exec);
    // Where the value is written, for the errors of rule 31.
    EXPECT_EQ(e.tools[0].dep.file, "api/jolt.build");
    EXPECT_EQ(e.tools[0].dep.pos.line, 3);
}

TEST(DSL008, S54_AToolParamsTaskWithoutAConfigIsBuiltInTheUsingTasksConfiguration) {
    const auto e = ok(evaluate("task api {\n  use rule.idl.gen {\n    idls = [\"api.idl\"]\n    idlc = task idlc\n  }\n}\n"));
    ASSERT_EQ(e.tools.size(), 1u);
    // No @<config>, so not @exec: the using task's configuration (rule 27).
    EXPECT_FALSE(e.tools[0].dep.exec);
    EXPECT_FALSE(e.tools[0].dep.config);
    EXPECT_EQ(e.tools[0].dep.pos.line, 4);
}

TEST(DSL008, AToolParamsTaskInAnotherConfiguration) {
    const auto e = ok(evaluate("task api {\n  use rule.idl.gen {\n    idls = [\"api.idl\"]\n    idlc = task tools.idlc@linux-arm64\n  }\n}\n"));
    ASSERT_EQ(e.tools.size(), 1u);
    EXPECT_EQ(e.tools[0].dep.task, "tools.idlc");
    EXPECT_EQ(e.tools[0].dep.config, "linux-arm64");
}

TEST(DSL008, S55_AValueOfAnotherTypeForAToolParamIsAnError) {
    const auto er = err(evaluate("task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  idl.idlc = \"idlc\"\n}\n"));
    EXPECT_EQ(er.path, "api/jolt.build");
    EXPECT_EQ(er.pos.line, 3);
    EXPECT_NE(er.message.find("expected tool, found string"), std::string::npos) << er.String();
}

TEST(DSL008, S56_AToolValueWhereAnotherTypeIsExpectedIsAnError) {
    const auto er = err(evaluate("task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  use rule.idl.gen { idls = host.idlc }\n}\n"));
    EXPECT_EQ(er.path, "api/jolt.build");
    EXPECT_EQ(er.pos.line, 3);
    EXPECT_NE(er.message.find("expected list<path>, found tool"), std::string::npos) << er.String();
}

TEST(DSL008, ATaskValueWhereAnotherTypeIsExpectedIsAnError) {
    const auto er = err(evaluate("task api {\n  use rule.idl.gen { idls = task idlc@exec }\n}\n"));
    EXPECT_EQ(er.pos.line, 2);
    EXPECT_NE(er.message.find("expected list<path>, found tool"), std::string::npos) << er.String();
}

TEST(DSL008, S57_AToolParamNamingAnUndefinedHostProgramIsAnError) {
    const auto er = err(evaluate("task api {\n  use rule.idl.gen { idls = [\"api.idl\"] }\n  idl.idlc = host.idlcc\n}\n"));
    EXPECT_EQ(er.path, "api/jolt.build");
    EXPECT_EQ(er.pos.line, 3);
    EXPECT_NE(er.message.find("\"host.idlcc\""), std::string::npos) << er.String();
}

TEST(DSL008, AToolParamsDefaultNamingAnUndefinedHostProgramIsAnErrorAtTheDefault) {
    const auto er = err(evaluateWith("rule idl.gen {\n  param idlc: tool = host.nothere\n  job {\n    outputs = [\"x\"]\n    run = [\"${idlc}\"]\n  }\n}\n",
                                     "task api {\n  use rule.idl.gen\n}\n"));
    EXPECT_EQ(er.path, "build/rules/idl.rules");
    EXPECT_EQ(er.pos.line, 2);
    EXPECT_NE(er.message.find("\"host.nothere\""), std::string::npos) << er.String();
}

TEST(DSL008, AJobGetsOnlyTheToolParamsItsCommandRuns) {
    // other's host program isn't needed by the job, so its absence on a
    // machine can't fail it, and its identity isn't in the job's fingerprint.
    const auto e = ok(evaluate("task api {\n  use rule.idl.unused\n}\n"));
    ASSERT_EQ(e.jobs.size(), 1u);
    EXPECT_TRUE(has(e.jobs[0].hosts, "idlc"));
    EXPECT_FALSE(has(e.jobs[0].hosts, "other"));
}

TEST(DSL008, ANamedProgramOfAHostProgramIsAnError) {
    const auto er = err(evaluate("task api {\n  use rule.idl.named\n}\n"));
    EXPECT_NE(er.message.find("host program \"host.idlc\", which has no named programs"), std::string::npos) << er.String();
}

TEST(DSL008, ANamedProgramOfAToolParamsTask) {
    const auto e = ok(evaluate("task api {\n  use rule.idl.named { idlc = task kit@exec }\n}\n"));
    ASSERT_EQ(e.jobs.size(), 1u);
    EXPECT_EQ(args(e.jobs[0]), "\"${tool:idlc.compile}\"");
    EXPECT_TRUE(has(e.jobs[0].tools, "idlc"));
}

TEST(DSL008, AToolParamOfATaskIsAnError) {
    const auto er = err(evaluate("task api {\n  param idlc: tool = host.idlc\n  use rule.idl.gen { idls = [\"api.idl\"] }\n}\n"));
    EXPECT_EQ(er.pos.line, 2);
    EXPECT_NE(er.message.find("the param \"idlc\" has the type tool"), std::string::npos) << er.String();
}

TEST(DSL008, ToolAsAListsElementTypeIsAnError) {
    const auto er = err(evaluateWith("rule idl.gen {\n  param idlcs: list<tool> = []\n  job {\n    outputs = [\"x\"]\n    run = [\"a\"]\n  }\n}\n",
                                     "task api {\n  use rule.idl.gen\n}\n"));
    EXPECT_EQ(er.pos.line, 2);
    EXPECT_NE(er.message.find("tool is the type of a rule's params only"), std::string::npos) << er.String();
}

TEST(DSL008, ARuleWithAToolLineAndAParamOfTheSameNameIsAnError) {
    auto rf = CollectRules(parse("build/rules/idl.rules",
                                 "rule idl.gen {\n  param idlc: tool = host.idlc\n  tool idlc = task idlc@exec\n  job {\n    outputs = [\"x\"]\n"
                                 "    run = [\"${idlc}\"]\n  }\n}\n",
                                 FileKind::rules));
    ASSERT_TRUE(std::holds_alternative<Error>(rf));
    const Error& er = std::get<Error>(rf);
    EXPECT_EQ(er.pos.line, 3);
    EXPECT_NE(er.message.find("a tool line \"idlc\" and, at build/rules/idl.rules:2, a param \"idlc\""), std::string::npos) << er.String();
}

TEST(DSL008, ATaskValueIsParsedAndFormattedAsWritten) {
    auto f = parse("api/jolt.build", "task api {\n  idl.idlc = task tools.idlc@exec\n}\n", FileKind::build);
    EXPECT_EQ(FormatExpr(*f->stmts.at(0).body->stmts.at(0).value), "task tools.idlc@exec");
}

// ---- DSL-008 rule 18: an export block reads the result of its use line

TEST(DSL008, S59_ATasksExportBlockReadsTheResultOfTheUseLineThatAppliesIt) {
    const auto e = ok(evaluate("task t {\n  r = use rule.tree.gen\n  export headers { incpaths = [r.dir / \"include\"] }\n}\n"));
    auto a = e.exports.find("headers");
    ASSERT_NE(a, e.exports.end());
    EXPECT_EQ(a->second.at("incpaths").String(), "[out:api/tree.gen#0/tree/include]");
}

TEST(DSL008, S60_AFieldTheRuleProvidesAfterItsExportBlockCantBeReadThere) {
    const auto er = err(evaluate("task t {\n  r = use rule.tree.gen\n  export headers { incpaths = [r.docs] }\n}\n"));
    EXPECT_EQ(er.path, "api/jolt.build");
    EXPECT_EQ(er.pos.line, 3);
    EXPECT_NE(er.message.find("docs"), std::string::npos) << er.String();
    EXPECT_NE(er.message.find("\"dir\""), std::string::npos) << er.String();
}

// ---- DSL-008 rule 21: a value an unassigned use provides reaches the later
// rules of the family like any task-scope value, and one that isn't of the
// type of the param it would reach is an error naming the param, both types
// and the use line that provided it, not a silent conversion.

TEST(DSL008, AProvidedValueOfAnotherTypeThanTheParamIsAnError) {
    const std::string rules = R"(rule gen.files {
  job {
    outputs = ["tree/"]
    run     = ["gen", "${out}/tree"]
  }
  provides dir = outputs("tree/")[0]
}

rule gen.label {
  param dir: string = ""
  job {
    outputs = ["label"]
    run     = ["label", dir, "${out}/label"]
  }
}
)";
    const auto er = err(evaluateWith(rules, "task t {\n  use rule.gen.files\n  use rule.gen.label\n}\n"));
    EXPECT_EQ(er.path, "api/jolt.build");
    EXPECT_EQ(er.pos.line, 3);
    for (const std::string s : {"\"dir\" (gen.dir)", "is a string", "a path that rule.gen.files provides on api/jolt.build:2"}) {
        EXPECT_NE(er.message.find(s), std::string::npos) << s << "\n" << er.String();
    }
    // Assigned to a result, the use provides nothing into task scope.
    ok(evaluateWith(rules, "task t {\n  r = use rule.gen.files\n  use rule.gen.label\n}\n"));
}

// A task's named artifacts and its dependencies' artifacts (DSL-009), and
// the environment variables and toolchain a task exports (DSL-016), as one
// task instance's evaluation finds them.
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <set>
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
                             "NUMBER_OF_PROCESSORS", "LOCALAPPDATA"}) {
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

// ---- export blocks that read task-scope values and hold switches (DSL-009
// rules 11 to 14, DSL-013 rules 1 and 13)

namespace {

// rule.cc.library stands in for rule.cxx.library: a param defines that
// defaults to [] and a headers artifact with a typed field defines.
// rule.gen.defs provides into its own family's value gen.defines.
const char* ccRules = R"(rule cc.library {
  param defines: list<string> = []
  param incpaths: list<path> = []
  job {
    outputs = ["lib.a"]
    run     = ["ar"] + defines
  }
  export headers {
    incpaths: list<path>  = []
    defines: list<string> = []
  }
}

rule cc.extra {
  param defines: list<string> = ["EXTRA"]
}

rule gen.defs {
  param defines: list<string> = []
  provide defines += ["GEN"]
}

rule gen.lib {
  param defines: list<string> = []
  export headers {
    defines: list<string> = []
    switch config.os {
      case "windows" { defines += ["GEN_WIN32"] }
      default { defines += ["GEN_POSIX"] }
    }
  }
}
)";

Config osConfig(const std::string& os) {
    Config c;
    c.name = os;
    c.attrs["os"] = Value::String(os);
    c.attrs["arch"] = Value::String("amd64");
    c.attrs["toolchain"] = Value::String("gcc");
    return c;
}

// Evaluates the task of lib/jolt.build with ccRules in a configuration with
// the os given, recording the configuration's attributes it reads.
std::variant<TaskEvaluation, Error> evaluateCc(const std::string& build, const std::string& os = "linux", std::set<std::string>* reads = nullptr,
                                               const char* rules = ccRules) {
    auto rf = CollectRules(parse("rules/cc.rules", rules, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    const RuleFile file = std::get<RuleFile>(rf);
    auto ts = CollectTasks(parse("lib/jolt.build", build, FileKind::build));
    if (auto* e = std::get_if<Error>(&ts)) return *e;
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    const Config config = osConfig(os);
    EvalContext ctx(t.file);
    ctx.config_reads = reads;
    return EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : file.rules) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, ctx, Value::Map({}), "lib/");
}

}  // namespace

TEST(DSL009, S14_AnExportBlockReadsATaskScopeValue) {
    const auto e = ok(evaluateCc("task lib {\n  use rule.cc.library\n  cc.defines = [\"LIB_STATIC\"]\n  export headers { defines += cc.defines }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"LIB_STATIC\"]");
}

TEST(DSL009, S15_AnExportBlockReadsTheTasksWholeValueWhereverItsAssignmentsAre) {
    const auto e = ok(evaluateCc(R"(task lib {
  export headers { defines += cc.defines }
  use rule.cc.library
  cc.defines  = ["A"]
  cc.defines += ["B"]
}
)"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"A\", \"B\"]");
}

TEST(DSL009, S16_AnExportBlockReadsTheTasksOwnValueNotWhatARuleProvided) {
    const auto e = ok(evaluateCc(R"(task lib {
  use rule.gen.defs
  use rule.cc.library
  gen.defines = ["OWN"]
  export headers { defines += gen.defines }
}
)"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"OWN\"]");
}

TEST(DSL009, S17_AnExportBlockReadingATaskScopeAddressNothingDeclaresIsAnError) {
    auto e = err(evaluateCc("task lib {\n  use rule.cc.library\n  export headers { defines += cc.defins }\n}\n"));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("cc.defins"), std::string::npos) << e.message;
}

TEST(DSL009, S18_ABareReadOfAnAddressTheTaskDoesntSetAddsNothing) {
    auto e = ok(evaluateCc("task lib {\n  use rule.cc.library\n  export headers { defines += cc.defines }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[]");
    // With =, the field keeps the value it has.
    e = ok(evaluateCc("task lib {\n  use rule.cc.library\n  export headers { defines = [\"X\"] }\n  export headers { defines = cc.defines }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"X\"]");
}

TEST(DSL009, S19_AnAddressTheTaskDoesntSetReadsAsItsParamsDefaultInsideAnExpression) {
    const auto e = ok(evaluateCc("task lib {\n  use rule.cc.library\n  export headers { defines = cc.defines + [\"LIB\"] }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"LIB\"]");
}

// DSL-009 rule 15: an assignment in a file block doesn't set the address
// for an export block, so reading one only file blocks assign, and no rule
// declares, is the error of S17.
TEST(DSL009, S20_AnExportBlockReadingAnAddressThatOnlyFileBlocksAssignIsAnError) {
    auto e = err(evaluateCc("task lib {\n  use rule.cc.library\n  export headers { defines += tidy.checks }\n"
                            "  file \"src/a.cpp\" { tidy.checks = [\"x\"] }\n}\n"));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("tidy.checks"), std::string::npos) << e.message;
}

// DSL-009 rule 14: rules that give the address different defaults make
// reading it inside an expression an error naming it and the location.
TEST(DSL009, AnUnsetAddressWithDifferentDefaultsInsideAnExpressionIsAnError) {
    auto e = err(evaluateCc("task lib {\n  use rule.cc.library\n  use rule.cc.extra\n  export headers { defines = cc.defines + [\"LIB\"] }\n}\n"));
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("cc.defines"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("doesn't set"), std::string::npos) << e.message;
}

// DSL-009 rule 12, DSL-008 rule 14: a task-scope name only an export block
// reads counts as declared.
TEST(DSL009, ANameOnlyAnExportBlockReadsCountsAsDeclared) {
    const auto e = ok(evaluateCc("task lib {\n  use rule.cc.library\n  cc.public = [\"PUB\"]\n  export headers { defines += cc.public }\n}\n"));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"PUB\"]");
    auto bad = err(evaluateCc("task lib {\n  use rule.cc.library\n  cc.public = [\"PUB\"]\n}\n"));
    EXPECT_EQ(bad.pos.line, 3);
    EXPECT_NE(bad.message.find("cc.public"), std::string::npos) << bad.message;
}

// A comprehension's variable isn't a task-scope address.
TEST(DSL009, AComprehensionsVariableInAnExportBlockIsntAnAddress) {
    const auto e = ok(evaluateCc(
        "task lib {\n  use rule.cc.library\n  cc.incpaths = [\"a/b.h\"]\n  export headers { incpaths = [for p in cc.incpaths: p.dir] }\n}\n"));
    EXPECT_EQ(field(e, "headers", "incpaths"), "[path:lib/a]");
}

TEST(DSL013, S14_ASwitchInsideAnExportBlockChoosesAnExportedValue) {
    const std::string build = R"(task lib {
  use rule.cc.library
  export headers {
    incpaths = ["include"]
    switch config.os {
      case "windows" { defines += ["LIB_WIN32"] }
      default { defines += ["LIB_POSIX"] }
    }
  }
}
)";
    for (const auto& [os, defines] : std::vector<std::pair<std::string, std::string>>{{"windows", "[\"LIB_WIN32\"]"}, {"linux", "[\"LIB_POSIX\"]"}}) {
        std::set<std::string> reads;
        const auto e = ok(evaluateCc(build, os, &reads));
        EXPECT_EQ(field(e, "headers", "defines"), defines) << os;
        EXPECT_EQ(field(e, "headers", "incpaths"), "[path:lib/include]") << os;
        EXPECT_TRUE(reads.contains("os")) << os;
    }
}

// The same in a rule's export block (DSL-013 rule 1).
TEST(DSL013, ASwitchInsideARulesExportBlockChoosesAnExportedValue) {
    for (const auto& [os, defines] : std::vector<std::pair<std::string, std::string>>{{"windows", "[\"GEN_WIN32\"]"}, {"linux", "[\"GEN_POSIX\"]"}}) {
        std::set<std::string> reads;
        const auto e = ok(evaluateCc("task lib {\n  use rule.gen.lib\n}\n", os, &reads));
        EXPECT_EQ(field(e, "headers", "defines"), defines) << os;
        EXPECT_TRUE(reads.contains("os")) << os;
    }
}

TEST(DSL013, S15_ATypedFieldDeclaredInASwitchOfARulesExportBlockIsAnError) {
    const char* rules = R"(rule gen.lib {
  export headers {
    defines: list<string> = []
    switch config.os {
      case "linux" { defines += ["LINUX"] }
      case "windows" { defines: list<string> = ["WIN"] }
    }
  }
}
)";
    auto e = err(evaluateCc("task lib {\n  use rule.gen.lib\n}\n", "linux", nullptr, rules));
    EXPECT_EQ(e.path, "rules/cc.rules");
    EXPECT_EQ(e.pos.line, 6);
}

// ---- ENGINE-016: session artifacts

namespace {

// A rule with a session artifact, logs, besides its archive, and one that
// reads its dependencies' logs.
const char* sessionRulesText = R"(rule smoke {
  job {
    outputs = ["run.log", "lib.a"]
    run     = ["smoke"]
  }
  export logs session {
    files: list<path> = outputs(".log")
  }
  export archive { files = outputs(".a") }
}

rule reader {
  job {
    outputs = ["x"]
    run     = ["cat"] + deps.logs.files
  }
}
)";

std::variant<TaskEvaluation, Error> evaluateSession(const std::string& build, const std::map<std::string, std::string>* sessionDeps = nullptr) {
    auto rf = CollectRules(parse("rules/s.rules", sessionRulesText, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    const RuleFile file = std::get<RuleFile>(rf);
    auto ts = CollectTasks(parse("t/jolt.build", build, FileKind::build));
    if (auto* e = std::get_if<Error>(&ts)) return *e;
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    Config config;
    EvalContext ctx(t.file);
    ctx.session_deps = sessionDeps;
    return EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : file.rules) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, ctx, Value::Map({}), "t/");
}

}  // namespace

TEST(ENGINE016, Rule1_ASessionArtifactIsKeptApartFromTheTasksArtifacts) {
    const auto e = ok(evaluateSession("task t {\n  use rule.smoke\n  export logs session { files += [\"extra.log\"] }\n}\n"));
    EXPECT_FALSE(e.exports.contains("logs")) << "never an artifact under a fingerprint";
    EXPECT_TRUE(e.exports.contains("archive"));
    ASSERT_TRUE(e.session.contains("logs"));
    EXPECT_EQ(e.session.at("logs").at("files").String(), "[out:t/smoke#0/run.log, path:t/extra.log]");
}

TEST(ENGINE016, Rule1_ExportBlocksOfOneArtifactThatDisagreeAreAnErrorNamingBoth) {
    const auto e = err(evaluateSession("task t {\n  use rule.smoke\n  export logs { files += [\"extra.log\"] }\n}\n"));
    EXPECT_EQ(e.path, "t/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("\"logs\""), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("rules/s.rules line 6"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("a session artifact"), std::string::npos) << e.message;
}

TEST(ENGINE016, S08_ReadingADependencysSessionArtifactIsAnError) {
    const std::map<std::string, std::string> deps{{"logs", "lib"}};
    const auto e = err(evaluateSession("task t {\n  use rule.reader\n}\n", &deps));
    EXPECT_EQ(e.path, "rules/s.rules");
    EXPECT_EQ(e.pos.line, 15);
    EXPECT_NE(e.message.find("deps.logs"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("\"t\""), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("\"lib\""), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("a session artifact is read only by the client"), std::string::npos) << e.message;
    // A dependency's artifact that isn't a session artifact stays empty when absent.
    ok(evaluateSession("task t {\n  use rule.reader\n}\n"));
}

namespace {

// Evaluates the task of lib/jolt.build with ccRules and the direct
// dependency other, whose headers artifact has defines; reads records the
// export blocks' reads of it, and pending says that it isn't evaluated yet
// (ENGINE-019).
std::variant<TaskEvaluation, Error> evaluateWithDirect(const std::string& build, DirectReads& reads, bool pending) {
    auto rf = CollectRules(parse("rules/cc.rules", ccRules, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    const RuleFile file = std::get<RuleFile>(rf);
    auto ts = CollectTasks(parse("lib/jolt.build", build, FileKind::build));
    if (auto* e = std::get_if<Error>(&ts)) return *e;
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    const Config config = osConfig("linux");
    DirectDeps direct;
    direct.task = "lib";
    direct.entries.emplace("other", std::pair{std::string("lib/jolt.build"), Pos{2, 15}});
    if (pending) {
        direct.artifacts.emplace("other", Value::Map({}));
        reads.pending.insert("other");
    } else {
        direct.artifacts.emplace("other", Value::Map({{"headers", Value::Map({{"defines", Value::List({Value::String("OTHER")})}})}}));
    }
    EvalContext ctx(t.file);
    ctx.direct = &direct;
    ctx.direct_reads = &reads;
    return EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : file.rules) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, ctx, Value::Map({}), "lib/");
}

const char* readsOther = "task lib {\n  requires = [other]\n  use rule.cc.library\n  export headers { defines += other.headers.defines }\n}\n";

}  // namespace

// ENGINE-019 rule 11: an export block's read of a direct dependency's
// artifact is recorded with the artifact that reads it.
TEST(ENGINE019, AnExportBlocksReadOfADirectDependencyIsRecorded) {
    DirectReads reads;
    const auto e = ok(evaluateWithDirect(readsOther, reads, false));
    EXPECT_EQ(field(e, "headers", "defines"), "[\"OTHER\"]");
    ASSERT_EQ(reads.reads.size(), 1u);
    EXPECT_EQ(reads.reads[0].from, "headers");
    EXPECT_EQ(reads.reads[0].task, "other");
    EXPECT_EQ(reads.reads[0].artifact, "headers");
    EXPECT_EQ(reads.reads[0].file, "lib/jolt.build");
    EXPECT_EQ(reads.reads[0].pos.line, 4);
    EXPECT_TRUE(reads.artifact.empty()) << "no export block is evaluated any more";
}

// A direct dependency that requires the task back and isn't evaluated yet
// reads as an empty list, without the error of an artifact it doesn't
// have.
TEST(ENGINE019, AFieldOfADependencyThatIsntEvaluatedYetReadsAsAnEmptyList) {
    DirectReads reads;
    const auto e = ok(evaluateWithDirect(readsOther, reads, true));
    EXPECT_EQ(field(e, "headers", "defines"), "[]");
    ASSERT_EQ(reads.reads.size(), 1u);
    EXPECT_EQ(reads.reads[0].artifact, "headers");
}

// A read outside an export block isn't one of an artifact.
TEST(ENGINE019, AReadOutsideAnExportBlockIsntRecorded) {
    DirectReads reads;
    ok(evaluateWithDirect("task lib {\n  requires   = [other]\n  use rule.cc.library\n  cc.defines = other.headers.defines\n}\n", reads, false));
    EXPECT_TRUE(reads.reads.empty());
}

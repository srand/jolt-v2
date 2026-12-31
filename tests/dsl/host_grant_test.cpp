// Host programs a task grants to one rule's jobs with use host.<name> in
// that rule's use block (DSL-015): which jobs get them, and where the line
// may be written.
#include "dsl/classes.hpp"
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

const char* rulesText = R"(host sh

host python3

rule gen {
  use host.python3
  job {
    outputs = ["a"]
    run     = ["${host.python3}"]
  }
}

rule plain {
  job {
    outputs = ["c"]
    run     = ["c"]
  }
}

rule other {
  job {
    outputs = ["d"]
    run     = ["d"]
  }
}
)";

// Evaluates the task "t" of a jolt.build with the rules and host programs
// of rules/r.rules.
std::variant<TaskEvaluation, Error> evaluate(const std::string& build) {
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
        [&](const std::string& n) -> std::optional<HostDef> {
            for (const auto& h : file.hosts) {
                if (h.name == n) return h;
            }
            return std::nullopt;
        },
        EvalContext(t.file), Value::Map({}), "t/");
}

std::vector<std::string> hostsOf(const TaskEvaluation& e, const std::string& output) {
    for (const auto& j : e.jobs) {
        if (j.outputs.at(0) == output) return j.hosts;
    }
    ADD_FAILURE() << "no job with the output " << output;
    return {};
}

void expectMisplaced(const Error& e, const std::string& file, int line) {
    EXPECT_EQ(e.path, file);
    EXPECT_EQ(e.pos.line, line);
    EXPECT_NE(e.message.find("\"use host.sh\" isn't allowed here"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("a task grants a host program in the use block of a rule"), std::string::npos) << e.message;
}

}  // namespace

TEST(DSL015, S10_ATaskGrantsAHostProgramToOneRulesJobsInItsUseBlock) {
    auto r = evaluate("task t {\n  use rule.plain {\n    use host.sh\n  }\n  use rule.other\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_EQ(hostsOf(e, "c"), std::vector<std::string>{"sh"});
    // The task's other rules don't get it.
    EXPECT_TRUE(hostsOf(e, "d").empty());
}

TEST(DSL015, AGrantedHostProgramComesAfterTheRulesOwn) {
    auto r = evaluate("task t {\n  use rule.gen {\n    use host.sh\n    use host.python3\n    use host.sh\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(hostsOf(std::get<TaskEvaluation>(r), "a"), (std::vector<std::string>{"python3", "sh"}));
}

TEST(DSL015, AUseBlockOnOneLineGrantsIt) {
    auto r = evaluate("task t {\n  use rule.plain { use host.sh }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(hostsOf(std::get<TaskEvaluation>(r), "c"), std::vector<std::string>{"sh"});
}

TEST(DSL015, GrantingAnUndefinedHostProgramIsAnErrorNamingItAndTheUseLine) {
    auto r = evaluate("task t {\n  use rule.plain {\n    use host.sh\n    use host.perl\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.path, "t/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("there is no host program named \"host.perl\""), std::string::npos) << e.message;
}

TEST(DSL015, UseHostInATaskBodyOutsideAUseBlockIsAnError) {
    auto r = evaluate("task t {\n  use host.sh\n  use rule.plain\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    expectMisplaced(std::get<Error>(r), "t/jolt.build", 2);
}

TEST(DSL015, UseHostInAPresetIsAnError) {
    auto ps = CollectPresets(parse("t/jolt.build", "preset p {\n  use host.sh\n}\n", FileKind::build));
    ASSERT_TRUE(std::holds_alternative<Error>(ps));
    expectMisplaced(std::get<Error>(ps), "t/jolt.build", 2);
}

namespace {

const char* classText = R"(class lib {
  param sources: list<path> = []

  task ${name} {
  }
}
)";

std::variant<std::vector<TaskDef>, Error> expand(const std::string& classes, const std::string& build) {
    auto cs = CollectClasses(parse("rules/x.classes", classes, FileKind::classes));
    if (auto* e = std::get_if<Error>(&cs)) return *e;
    std::vector<ClassDef> defs = std::get<std::vector<ClassDef>>(cs);
    auto comps = std::get<std::vector<ComponentDef>>(CollectComponents(parse("net/jolt.build", build, FileKind::build)));
    return ExpandComponent(comps.at(0), [&](const std::string& n) -> std::optional<ClassDef> {
        for (const auto& d : defs) {
            if (d.name == n) return d;
        }
        return std::nullopt;
    });
}

void expectMisplacedIn(const std::variant<std::vector<TaskDef>, Error>& r, const std::string& file, int line) {
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    expectMisplaced(std::get<Error>(r), file, line);
}

}  // namespace

TEST(DSL015, UseHostInAComponentIsAnError) {
    expectMisplacedIn(expand(classText, "component net {\n  use host.sh\n  use class.lib\n}\n"), "net/jolt.build", 2);
}

TEST(DSL015, UseHostInAComponentsUseBlockOfAClassIsAnError) {
    expectMisplacedIn(expand(classText, "component net {\n  use class.lib {\n    use host.sh\n  }\n}\n"), "net/jolt.build", 3);
}

TEST(DSL015, UseHostInAClassIsAnError) {
    expectMisplacedIn(expand("class lib {\n  use host.sh\n\n  task ${name} {\n  }\n}\n", "component net {\n  use class.lib\n}\n"),
                      "rules/x.classes", 2);
}

TEST(DSL046, APathIsAbsoluteWithoutDotParts) {
#if !defined(_WIN32)
    for (const char* ok : {"/bin/sh", "/opt/a.b/..c/x", "/nix/store/x-1.0/bin/y"}) EXPECT_EQ(jolt::dsl::HostPathError("p", ok), std::nullopt) << ok;
#endif
    for (const char* bad : {"", "sh", "bin/sh", "./sh", "../sh", "/bin/../sh", "/bin/./sh", "/bin/.."}) EXPECT_TRUE(jolt::dsl::HostPathError("p", bad)) << bad;
    EXPECT_EQ(jolt::dsl::HostPathError("p", "sh"), "the path \"sh\" of host.p isn't an absolute path without . and .. parts, as \"/bin/sh\"");
}

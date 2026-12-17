// Capabilities a rule grants its jobs, use caps.<name> (SANDBOX-004): where
// they may be written, and which jobs get them.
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

const char* rulesText = R"(rule net {
  job {
    outputs = ["a"]
    run     = ["a"]
  }
  use caps.network
  job {
    outputs = ["b"]
    run     = ["b"]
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

// Evaluates the task "t" of a jolt.build with the rules of rules/r.rules.
std::variant<TaskEvaluation, Error> evaluate(const std::string& build, const std::string& rules = rulesText) {
    auto rf = CollectRules(parse("rules/r.rules", rules, FileKind::rules));
    if (auto* e = std::get_if<Error>(&rf)) return *e;
    std::vector<RuleDef> defs = std::get<RuleFile>(rf).rules;
    auto ts = CollectTasks(parse("t/jolt.build", build, FileKind::build));
    if (auto* e = std::get_if<Error>(&ts)) return *e;
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    Config config;
    return EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : defs) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), Value::Map({}), "t/");
}

std::vector<std::string> capsOf(const TaskEvaluation& e, const std::string& output) {
    for (const auto& j : e.jobs) {
        if (j.outputs.at(0) == output) return j.caps;
    }
    ADD_FAILURE() << "no job with the output " << output;
    return {};
}

const std::vector<std::string> network = {"network"};

}  // namespace

TEST(SANDBOX004, ARuleThatUsesCapsNetworkGrantsItToEveryJobItDeclares) {
    auto r = evaluate("task t {\n  use rule.net\n  use rule.plain\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    // Also the job declared before its use caps line.
    EXPECT_EQ(capsOf(e, "a"), network);
    EXPECT_EQ(capsOf(e, "b"), network);
    // Another rule of the same task doesn't get it.
    EXPECT_TRUE(capsOf(e, "c").empty());
}

TEST(SANDBOX004, AUseBlockGrantsItToThatRulesJobsOnly) {
    auto r = evaluate("task t {\n  use rule.plain {\n    use caps.network\n  }\n  use rule.other\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_EQ(capsOf(e, "c"), network);
    EXPECT_TRUE(capsOf(e, "d").empty());
}

TEST(SANDBOX004, AUseBlockOnOneLineGrantsIt) {
    auto r = evaluate("task t {\n  use rule.plain { use caps.network }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(capsOf(std::get<TaskEvaluation>(r), "c"), network);
}

TEST(SANDBOX004, ACapabilityGrantedTwiceIsListedOnce) {
    auto r = evaluate("task t {\n  use rule.net {\n    use caps.network\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(capsOf(std::get<TaskEvaluation>(r), "a"), network);
}

TEST(SANDBOX004, AnUnknownCapabilityInARuleIsAnErrorListingTheKnownOnes) {
    auto r = evaluate("task t {\n  use rule.gpu\n}\n", "rule gpu {\n  job {\n    outputs = [\"a\"]\n    run = [\"a\"]\n  }\n  use caps.gpu\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.path, "rules/r.rules");
    EXPECT_EQ(e.pos.line, 6);
    EXPECT_NE(e.message.find("caps.gpu"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("the capabilities there are: network"), std::string::npos) << e.message;
}

TEST(SANDBOX004, AnUnknownCapabilityInAUseBlockIsAnError) {
    auto r = evaluate("task t {\n  use rule.plain {\n    use caps.gpu\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.path, "t/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("the capabilities there are: network"), std::string::npos) << e.message;
}

TEST(SANDBOX004, CapsNetworkInATaskBodyIsAnError) {
    auto r = evaluate("task t {\n  use caps.network\n  use rule.plain\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.path, "t/jolt.build");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("a capability belongs in a rule or a use block"), std::string::npos) << e.message;
}

TEST(SANDBOX004, CapsNetworkInAPresetIsAnError) {
    auto ps = CollectPresets(parse("t/jolt.build", "preset p {\n  use caps.network\n}\n", FileKind::build));
    ASSERT_TRUE(std::holds_alternative<Error>(ps));
    const Error& e = std::get<Error>(ps);
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("a capability belongs in a rule or a use block"), std::string::npos) << e.message;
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

void expectMisplaced(const std::variant<std::vector<TaskDef>, Error>& r, const std::string& file, int line) {
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.path, file);
    EXPECT_EQ(e.pos.line, line);
    EXPECT_NE(e.message.find("a capability belongs in a rule or a use block"), std::string::npos) << e.message;
}

}  // namespace

TEST(SANDBOX004, CapsNetworkInAComponentIsAnError) {
    expectMisplaced(expand(classText, "component net {\n  use caps.network\n  use class.lib\n}\n"), "net/jolt.build", 2);
}

TEST(SANDBOX004, CapsNetworkInAComponentsUseBlockIsAnError) {
    expectMisplaced(expand(classText, "component net {\n  use class.lib {\n    use caps.network\n  }\n}\n"), "net/jolt.build", 3);
}

TEST(SANDBOX004, CapsNetworkInAClassIsAnError) {
    expectMisplaced(expand("class lib {\n  use caps.network\n\n  task ${name} {\n  }\n}\n", "component net {\n  use class.lib\n}\n"),
                    "rules/x.classes", 2);
}

// ---- caps.kvm (SANDBOX-005), caps.device.<name> (SANDBOX-006) and
// caps.secret.<name> (SANDBOX-007): granted like caps.network.

TEST(SANDBOX005, ARuleThatUsesCapsKvmGrantsIt) {
    auto r = evaluate("task t {\n  use rule.vm\n}\n", "rule vm {\n  use caps.kvm\n  job {\n    outputs = [\"a\"]\n    run = [\"a\"]\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(capsOf(std::get<TaskEvaluation>(r), "a"), std::vector<std::string>{"kvm"});
}

TEST(SANDBOX010, ARuleThatUsesCapsEmulationGrantsIt) {
    auto r = evaluate("task t {\n  use rule.arm\n}\n", "rule arm {\n  use caps.emulation\n  job {\n    outputs = [\"a\"]\n    run = [\"a\"]\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(capsOf(std::get<TaskEvaluation>(r), "a"), std::vector<std::string>{"emulation"});
}

TEST(SANDBOX010, AUseBlockGrantsCapsEmulation) {
    auto r = evaluate("task t {\n  use rule.plain { use caps.emulation }\n  use rule.other\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_EQ(capsOf(e, "c"), std::vector<std::string>{"emulation"});
    EXPECT_TRUE(capsOf(e, "d").empty());
}

TEST(SANDBOX009, AUseBlockGrantsCapsSandbox) {
    auto r = evaluate("task t {\n  use rule.plain { use caps.sandbox }\n  use rule.other\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_EQ(capsOf(e, "c"), std::vector<std::string>{"sandbox"});
    EXPECT_TRUE(capsOf(e, "d").empty());
}

TEST(SANDBOX006, AUseBlockGrantsANamedDevice) {
    auto r = evaluate("task t {\n  use rule.plain { use caps.device.board1 }\n  use rule.other\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_EQ(capsOf(e, "c"), std::vector<std::string>{"device.board1"});
    EXPECT_TRUE(capsOf(e, "d").empty());
}

TEST(SANDBOX007, ARuleThatUsesASecretGrantsItWithTheOthersSorted) {
    auto r = evaluate("task t {\n  use rule.sign { use caps.network }\n}\n",
                      "rule sign {\n  use caps.secret.signing_key\n  use caps.kvm\n  job {\n    outputs = [\"a\"]\n    run = [\"a\"]\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(capsOf(std::get<TaskEvaluation>(r), "a"), (std::vector<std::string>{"kvm", "network", "secret.signing_key"}));
}

TEST(SANDBOX007, ASecretsNameInUpperCaseIsAnError) {
    auto r = evaluate("task t {\n  use rule.plain {\n    use caps.secret.Signing_Key\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& e = std::get<Error>(r);
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("lower case"), std::string::npos) << e.message;
}

TEST(SANDBOX006, CapsDeviceWithoutANameIsAnErrorListingTheCapabilities) {
    for (const std::string cap : {"caps.device", "caps.secret", "caps.kvm.x", "caps.network.x"}) {
        auto r = evaluate("task t {\n  use rule.plain {\n    use " + cap + "\n  }\n}\n");
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << cap;
        const Error& e = std::get<Error>(r);
        EXPECT_NE(e.message.find("the capabilities there are: network, kvm, sandbox, emulation, device.<name> and secret.<name>"), std::string::npos) << e.message;
    }
}

TEST(SANDBOX007, CapsSecretInATaskBodyIsAnError) {
    auto r = evaluate("task t {\n  use caps.secret.signing_key\n  use rule.plain\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).message.find("a capability belongs in a rule or a use block"), std::string::npos);
}

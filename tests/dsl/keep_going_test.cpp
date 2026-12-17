// keep_going and after_failure on job blocks (ENGINE-018 rules 1, 7 and
// 10): their values, false by default, on job blocks (primitive jobs: the
// builtin rules, tests/acceptance/googletest_test.cpp); an
// after_failure job that reads no other job's outputs is an error; jolt
// fmt formats them as any job field.
#include "dsl/format.hpp"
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

// Evaluates the task "t" of a jolt.build with the rules of rules/r.rules.
std::variant<TaskEvaluation, Error> evaluate(const std::string& build, const std::string& rules) {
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

const DeclaredJob& jobWriting(const TaskEvaluation& e, const std::string& output) {
    for (const auto& j : e.jobs) {
        if (!j.outputs.empty() && j.outputs.at(0) == output) return j;
    }
    throw std::runtime_error("no job writes " + output);
}

const char* shards = R"(rule shard {
  param fail_fast: bool = false
  for each i in ["0", "1"] {
    job {
      keep_going = !fail_fast
      outputs    = ["shard${i}.xml"]
      run        = ["test", "${out}/shard${i}.xml"]
    }
  }
  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = ["merged.xml"]
    run           = ["merge", "${out}/merged.xml"] + outputs(".xml")
  }
  job {
    outputs = ["plain"]
    run     = ["plain"]
  }
}
)";

}  // namespace

TEST(ENGINE018, Rule1_JobBlocksSetKeepGoingAndAfterFailureFalseByDefault) {
    auto r = evaluate("task t {\n  use rule.shard\n}\n", shards);
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
    const auto& e = std::get<TaskEvaluation>(r);
    EXPECT_TRUE(jobWriting(e, "shard0.xml").keep_going);
    EXPECT_FALSE(jobWriting(e, "shard0.xml").after_failure);
    EXPECT_TRUE(jobWriting(e, "merged.xml").after_failure);
    EXPECT_FALSE(jobWriting(e, "merged.xml").keep_going);
    EXPECT_FALSE(jobWriting(e, "plain").keep_going);
    EXPECT_FALSE(jobWriting(e, "plain").after_failure);
    // An expression, from a param.
    auto ff = evaluate("task t {\n  use rule.shard { fail_fast = true }\n}\n", shards);
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(ff)) << std::get<Error>(ff).String();
    EXPECT_FALSE(jobWriting(std::get<TaskEvaluation>(ff), "shard1.xml").keep_going);
}

TEST(ENGINE018, Rule1_TheyAreBools) {
    auto r = evaluate("task t {\n  use rule.x\n}\n", R"(rule x {
  job {
    keep_going = "yes"
    outputs    = ["a"]
    run        = ["a"]
  }
}
)");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).String().find("rules/r.rules:3:"), std::string::npos) << std::get<Error>(r).String();
}

TEST(ENGINE018, S09_AnAfterFailureJobThatReadsNoJobsOutputsIsAnError) {
    auto r = evaluate("task t {\n  use rule.x\n}\n", R"(rule x {
  job {
    outputs = ["a"]
    run     = ["a"]
  }
  job {
    after_failure = true
    inputs        = ["data.txt"]
    outputs       = ["b"]
    run           = ["b"]
  }
}
)");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const std::string e = std::get<Error>(r).String();
    EXPECT_NE(e.find("rules/r.rules:6:"), std::string::npos) << e;
    EXPECT_NE(e.find("the job of rule.x that writes b has after_failure = true but reads no other job's outputs"), std::string::npos) << e;
}

TEST(ENGINE018, Rule7_AnAfterFailureJobMayReadAnotherJobsOutputThroughItsCommandOnly) {
    auto r = evaluate("task t {\n  use rule.x\n}\n", R"(rule x {
  job {
    outputs = ["a"]
    run     = ["a"]
  }
  job {
    after_failure = true
    outputs       = ["b"]
    run           = ["b", outputs("a")[0]]
  }
}
)");
    ASSERT_TRUE(std::holds_alternative<TaskEvaluation>(r)) << std::get<Error>(r).String();
}

TEST(ENGINE018, Rule10_FmtFormatsThemAsAnyJobField) {
    auto f = Format(SourceFile{"rules/r.rules", "rule x {\n  job {\n    outputs=[\"a\"]\n  keep_going=true\n    run = [\"a\"]\n  }\n}\n", FileKind::rules});
    ASSERT_TRUE(std::holds_alternative<std::string>(f));
    EXPECT_EQ(std::get<std::string>(f), "rule x {\n  job {\n    outputs    = [\"a\"]\n    keep_going = true\n    run        = [\"a\"]\n  }\n}\n");
}

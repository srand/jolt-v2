// The arguments of a task's jobs as the evaluation holds them (DSL-008):
// the jobs of a kind that begin with the same arguments, as a task's
// compiles do, share those as one list, and each holds only its own after
// them. What a job's arguments are, and their order, is the same.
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

const char* rulesText = R"(rule r {
  param sources: list<string> = []
  param flags: list<string> = []
  for each s in sources {
    job {
      outputs = ["${s}.o"]
      run     = ["cc"] + flags + ["-c", s, "-o", "${s}.o"]
    }
  }
}
)";

// Evaluates the task "t" of a jolt.build with the rule above.
TaskEvaluation evaluate(const std::string& build) {
    auto rf = CollectRules(parse("rules/r.rules", rulesText, FileKind::rules));
    EXPECT_FALSE(std::holds_alternative<Error>(rf));
    std::vector<RuleDef> defs = std::get<RuleFile>(rf).rules;
    auto ts = CollectTasks(parse("t/jolt.build", build, FileKind::build));
    EXPECT_FALSE(std::holds_alternative<Error>(ts));
    const TaskDef t = std::get<std::vector<TaskDef>>(ts).at(0);
    Config config;
    auto r = EvaluateTask(
        t, {}, config,
        [&](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : defs) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), Value::Map({}), "t/");
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<TaskEvaluation>(std::move(r));
}

// A task with these sources, whose jobs have count flags each.
std::string task(const std::vector<std::string>& sources, int count) {
    std::string text = "task t {\n  use rule.r\n  r.sources = [";
    for (const auto& s : sources) text += "\"" + s + "\", ";
    text += "]\n  r.flags = [";
    for (int k = 0; k < count; ++k) text += "\"-Ilib" + std::to_string(k) + "/include\", ";
    text += "]\n}\n";
    return text;
}

// The arguments as text, read by the list's runs: it isn't made for them.
std::vector<std::string> arguments(const DeclaredJob& j) {
    std::vector<std::string> out;
    ForEachRun(j.run, [&](std::span<const Value> run) {
        for (const auto& a : run) out.push_back(a.Plain());
    });
    return out;
}

std::vector<std::string> expected(const std::string& source, int count) {
    std::vector<std::string> out{"cc"};
    for (int k = 0; k < count; ++k) out.push_back("-Ilib" + std::to_string(k) + "/include");
    out.insert(out.end(), {"-c", source, "-o", source + ".o"});
    return out;
}

}  // namespace

// The first job holds its arguments as a vector; from the third on a job
// that begins as the second does holds the list they begin with, shared,
// and its own arguments after it, and isn't made.
TEST(DSL008, TheJobsOfATaskShareTheArgumentsTheyBeginWith) {
    const std::vector<std::string> sources{"a", "b", "c", "d", "e"};
    const TaskEvaluation e = evaluate(task(sources, 100));
    ASSERT_EQ(e.jobs.size(), sources.size());
    for (std::size_t k = 0; k < sources.size(); ++k) EXPECT_EQ(arguments(e.jobs[k]), expected(sources[k], 100)) << k;
    EXPECT_EQ(e.jobs[0].run.Pieces(), nullptr);
    const Value* lead = nullptr;
    for (std::size_t k = 1; k < sources.size(); ++k) {
        const auto* lazy = e.jobs[k].run.Pieces();
        ASSERT_NE(lazy, nullptr) << k;
        EXPECT_TRUE(lazy->InRuns()) << k;
        EXPECT_FALSE(lazy->Made()) << k;
        ASSERT_EQ(lazy->Pieces().size(), 2u) << k;
        // 102 arguments that every one of them has from the same place
        // (cc, the flags and -c), then its own three.
        EXPECT_EQ(lazy->Pieces()[0].own.size(), 102u) << k;
        EXPECT_EQ(lazy->Pieces()[1].own.size(), 3u) << k;
        if (!lead) lead = lazy->Pieces()[0].own.data();
        EXPECT_EQ(lazy->Pieces()[0].own.data(), lead) << k;
    }
    // Read as a vector, a job's arguments are the same.
    std::vector<std::string> made;
    for (const auto& a : e.jobs[2].run) made.push_back(a.Plain());
    EXPECT_EQ(made, expected("c", 100));
}

// Jobs with few arguments each hold their own.
TEST(DSL008, JobsWithFewArgumentsHoldTheirOwn) {
    const TaskEvaluation e = evaluate(task({"a", "b", "c"}, 10));
    ASSERT_EQ(e.jobs.size(), 3u);
    for (const auto& j : e.jobs) EXPECT_EQ(j.run.Pieces(), nullptr);
    EXPECT_EQ(arguments(e.jobs[2]), expected("c", 10));
}

// An evaluation's jobs are shared storage: a copy of the evaluation, as
// what keeps it gets, holds the same jobs, and the session's record of
// them and its declared jobs are those too. Changing one's jobs leaves the
// other's as they are.
TEST(DSL008, ACopyOfAnEvaluationSharesItsJobs) {
    const TaskEvaluation e = evaluate(task({"a", "b", "c"}, 10));
    ASSERT_EQ(e.jobs.size(), 3u);
    TaskEvaluation copy = e;
    EXPECT_EQ(copy.jobs.Share().get(), e.jobs.Share().get());
    EXPECT_EQ(&copy.jobs[1], &e.jobs[1]);
    copy.jobs.Mut()[1].caps.push_back("net");
    EXPECT_NE(copy.jobs.Share().get(), e.jobs.Share().get());
    EXPECT_TRUE(e.jobs[1].caps.empty());
    EXPECT_EQ(copy.jobs[1].caps, std::vector<std::string>{"net"});
    EXPECT_EQ(arguments(copy.jobs[2]), arguments(e.jobs[2]));
}

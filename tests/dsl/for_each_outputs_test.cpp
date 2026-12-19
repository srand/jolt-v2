// for each over outputs("<dir>/<pattern>") in a rule's body (DSL-031), as
// the recipe language evaluates it: the creating job, the jobs its body
// declares for given files, what outputs(<ext>) stands for meanwhile, and
// the errors of evaluation and of the creating job's files. The build's
// side is tests/acceptance/for_each_outputs_test.cpp.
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
// The lookups own what they find: the evaluation that declares a for
// each's jobs runs after this returns.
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
        [defs](const std::string& n) -> std::optional<RuleDef> {
            for (const auto& d : defs) {
                if (d.name == n) return d;
            }
            return std::nullopt;
        },
        [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file), Value::Map({}), "t/");
}

// The Background's rule: a listing job, one job per suite file, a merge
// job and the report artifact. Line 7 is the for each, line 8 its job.
const char* suites = R"(rule suites {
  job {
    outputs = ["suites/"]
    run     = ["list", "${out}/suites"]
  }
  let merged = "merged.xml"
  for each f in outputs("suites/*.txt") {
    job {
      inputs  = [f]
      outputs = ["${f.stem}.xml"]
      run     = ["run", f, "${out}/${f.stem}.xml"]
    }
  }
  job {
    after_failure = true
    inputs        = outputs(".xml")
    outputs       = [merged]
    run           = ["merge", "${out}/merged.xml"] + outputs(".xml")
  }
  export report {
    files: list<path> = outputs(".xml")
  }
}
)";

const char* task = "task t {\n  use rule.suites\n}\n";

const TaskEvaluation& ok(const std::variant<TaskEvaluation, Error>& r) {
    if (auto* e = std::get_if<Error>(&r)) ADD_FAILURE() << e->String();
    return std::get<TaskEvaluation>(r);
}

}  // namespace

// Rules 1 and 10: the listing job creates the for each's jobs; until then,
// outputs(".xml") stands for their reports with a path of the listing job.
TEST(DSL031, Rule1_TheJobThatWritesTheDirectoryIsTheCreatingJob) {
    auto r = evaluate(task, suites);
    const TaskEvaluation& e = ok(r);
    ASSERT_EQ(e.jobs.size(), 2u);
    const DeclaredJob& listing = e.jobs[0];
    EXPECT_TRUE(listing.creates_for_each);
    EXPECT_FALSE(e.jobs[1].creates_for_each);
    ASSERT_EQ(e.creating.size(), 1u);
    EXPECT_EQ(e.creating[0].creating, listing.id);
    EXPECT_EQ(e.creating[0].dir, "suites/");
    EXPECT_EQ(e.creating[0].pattern, "suites/*.txt");
    EXPECT_EQ(e.creating[0].pos.line, 7);
    ASSERT_TRUE(e.create);
    // The merge job reads what stands for the created reports.
    const DeclaredJob& merge = e.jobs[1];
    ASSERT_EQ(merge.inputs.size(), 1u);
    std::string ext;
    EXPECT_TRUE(IsCreatedOutputs(merge.inputs[0], &ext));
    EXPECT_EQ(ext, ".xml");
    EXPECT_EQ(merge.inputs[0].producer, listing.id);
    // The report holds the merge's and the created jobs' reports.
    const Value& files = e.exports.at("report").at("files");
    ASSERT_EQ(files.items.size(), 2u);
    EXPECT_EQ(files.items[0].text, "merged.xml");
    EXPECT_TRUE(IsCreatedOutputs(files.items[1]));
}

// Rules 3 to 5: the body, evaluated once per file, declares ordinary jobs
// whose ids don't change those of the declared jobs, and whose ${tmp} file
// names the rule, the job block, the file and the creating job.
TEST(DSL031, Rule3_TheBodyDeclaresAJobPerFile) {
    auto r = evaluate(task, suites);
    const TaskEvaluation& e = ok(r);
    auto made = e.create(0, {"suites/Lexer.txt", "suites/Parser.txt"});
    ASSERT_TRUE(std::holds_alternative<std::vector<DeclaredJob>>(made)) << std::get<Error>(made).String();
    const auto& jobs = std::get<std::vector<DeclaredJob>>(made);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].outputs, std::vector<std::string>{"Lexer.xml"});
    EXPECT_EQ(jobs[1].outputs, std::vector<std::string>{"Parser.xml"});
    ASSERT_EQ(jobs[0].inputs.size(), 1u);
    EXPECT_EQ(jobs[0].inputs[0].producer, e.jobs[0].id);
    EXPECT_EQ(jobs[0].inputs[0].text, "suites/Lexer.txt");
    EXPECT_NE(jobs[0].id, jobs[1].id);
    for (const auto& j : e.jobs) EXPECT_NE(j.id, jobs[0].id);
    EXPECT_EQ(jobs[0].pos.line, 8);
    ASSERT_EQ(jobs[0].files.size(), 1u);
    EXPECT_EQ(jobs[0].files[0].first, CreatedJobFile);
    std::vector<std::string> lines;
    for (const auto& l : jobs[0].files[0].second) lines.push_back(l.Plain());
    EXPECT_EQ(lines, (std::vector<std::string>{"rule suites", "job rules/r.rules:8:5", "file suites/Lexer.txt", "by " + e.jobs[0].id}));
    // Again, the same: the ids and fields don't depend on the evaluation.
    auto again = e.create(0, {"suites/Lexer.txt", "suites/Parser.txt"});
    ASSERT_TRUE(std::holds_alternative<std::vector<DeclaredJob>>(again));
    EXPECT_EQ(std::get<std::vector<DeclaredJob>>(again)[1].id, jobs[1].id);
    // No files, no jobs.
    auto none = e.create(0, {});
    ASSERT_TRUE(std::holds_alternative<std::vector<DeclaredJob>>(none));
    EXPECT_TRUE(std::get<std::vector<DeclaredJob>>(none).empty());
}

// Rule 2 (S05): a pattern anywhere but as a for each's list.
TEST(DSL031, S05_APatternOutsideAForEachIsAnError) {
    std::string rules = suites;
    rules.replace(rules.find("inputs        = outputs(\".xml\")"), 31, "inputs        = outputs(\"suites/*.txt\")");
    auto r = evaluate(task, rules);
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& err = std::get<Error>(r);
    EXPECT_EQ(err.path, "rules/r.rules");
    EXPECT_EQ(err.pos.line, 16);
    EXPECT_NE(err.message.find("for each"), std::string::npos) << err.message;
}

// Rule 3 (S06): what the body may not hold, wherever in it, reported when
// the task is evaluated.
TEST(DSL031, S06_AnExportOrAnotherForbiddenStatementInTheBodyIsAnError) {
    struct Case {
        std::string body;
        std::string what;
    };
    for (const Case& c : std::vector<Case>{{"    export more {\n      files = [f]\n    }\n", "an export block"},
                                           {"    provide xs += [f]\n", "provide xs"},
                                           {"    use host.sh\n", "a use line"},
                                           {"    switch f.stem {\n      default {\n        export more {\n          files = [f]\n        }\n      }\n    }\n", "an export block"},
                                           {"    for each g in outputs(\"suites/*.txt\") {\n    }\n", "the for each over outputs(\"suites/*.txt\")"}}) {
        std::string rules = suites;
        rules.insert(rules.find("  }\n  job {\n    after_failure"), c.body);
        auto r = evaluate(task, rules);
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << c.body;
        const Error& err = std::get<Error>(r);
        EXPECT_GE(err.pos.line, 13) << c.body << err.String();
        EXPECT_NE(err.message.find(c.what), std::string::npos) << err.message;
        EXPECT_NE(err.message.find("outputs(\"suites/*.txt\")"), std::string::npos) << err.message;
    }
}

// Rule 2 (S11): the pattern must start with an output directory of an
// earlier job of the rule.
TEST(DSL031, S11_APatternThatDoesntStartWithAnOutputDirectoryIsAnError) {
    for (const char* pattern : {"*.txt", "other/*.txt", "suites"}) {
        std::string rules = suites;
        rules.replace(rules.find("\"suites/*.txt\""), 14, std::string("\"") + pattern + "*\"");
        auto r = evaluate(task, rules);
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << pattern;
        const Error& err = std::get<Error>(r);
        EXPECT_EQ(err.pos.line, 7);
        EXPECT_NE(err.message.find("must start with an output directory"), std::string::npos) << err.message;
        EXPECT_NE(err.message.find(std::string("\"") + pattern + "*\""), std::string::npos) << err.message;
    }
}

// Rule 7: an error in the body names its location, the file and the
// creating job.
TEST(DSL031, Rule7_AnErrorInTheBodyNamesTheLocationTheFileAndTheCreatingJob) {
    std::string rules = suites;
    rules.replace(rules.find("inputs  = [f]"), 13, "inputs  = [f, 3]");
    auto r = evaluate(task, rules);
    const TaskEvaluation& e = ok(r);  // not evaluated yet
    auto made = e.create(0, {"suites/Lexer.txt"});
    ASSERT_TRUE(std::holds_alternative<Error>(made));
    const Error& err = std::get<Error>(made);
    EXPECT_EQ(err.path, "rules/r.rules");
    EXPECT_EQ(err.pos.line, 9);
    EXPECT_NE(err.message.find("\"suites/Lexer.txt\""), std::string::npos) << err.message;
    EXPECT_NE(err.message.find(e.jobs[0].id), std::string::npos) << err.message;
}

// Rule 8: the names below the directory, and the limit.
TEST(DSL031, Rule8_TheCreatingJobsFileNamesAndCount) {
    CreatingForEach f{"t/suites#0", "suites/", "suites/**/*.txt", "suites", "rules/r.rules", Pos{7, 3}};
    auto good = CreatedFiles(f, {"suites/b.txt", "suites/a/c+d_e-f.1.txt", "suites/x.cfg", "other/y.txt", "suites/"});
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(good)) << std::get<std::string>(good);
    EXPECT_EQ(std::get<std::vector<std::string>>(good), (std::vector<std::string>{"suites/a/c+d_e-f.1.txt", "suites/b.txt"}));
    for (const std::string& bad : std::vector<std::string>{"suites/Parser Tests.txt", "suites/a/../b.txt", "suites/./b.txt", "suites/ä.txt", "suites/" + std::string(256, 'a')}) {
        auto r = CreatedFiles(f, {"suites/b.txt", bad});
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << bad;
        EXPECT_NE(std::get<std::string>(r).find("\"" + bad + "\""), std::string::npos) << std::get<std::string>(r);
    }
    // A file the pattern doesn't match still has a name to check.
    EXPECT_TRUE(std::holds_alternative<std::string>(CreatedFiles(f, {"suites/bad name.cfg"})));
    std::vector<std::string> many;
    for (std::size_t k = 0; k <= MaxCreatedFiles; ++k) many.push_back("suites/" + std::to_string(k) + ".txt");
    auto over = CreatedFiles(f, many);
    ASSERT_TRUE(std::holds_alternative<std::string>(over));
    EXPECT_NE(std::get<std::string>(over).find("10001"), std::string::npos) << std::get<std::string>(over);
    EXPECT_NE(std::get<std::string>(over).find("10000"), std::string::npos) << std::get<std::string>(over);
    many.pop_back();
    EXPECT_TRUE(std::holds_alternative<std::vector<std::string>>(CreatedFiles(f, many)));
}

// Rule 1: * within one part, ** across parts.
TEST(DSL031, Rule1_StarMatchesWithinAPartAndDoubleStarAcross) {
    CreatingForEach one{"t/suites#0", "suites/", "suites/*.txt", "suites", "rules/r.rules", Pos{7, 3}};
    auto r = CreatedFiles(one, {"suites/a.txt", "suites/d/b.txt"});
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(r));
    EXPECT_EQ(std::get<std::vector<std::string>>(r), std::vector<std::string>{"suites/a.txt"});
}

// Rule 9: two jobs that declare the same output, declared or created,
// named by both locations and the output; the same job twice, or jobs with
// different outputs, are not.
TEST(DSL031, Rule9_TwoJobsThatDeclareTheSameOutput) {
    auto job = [](const std::string& file, int line, std::vector<std::string> outputs) {
        DeclaredJob j;
        j.file = file;
        j.pos = Pos{line, 3};
        j.outputs = std::move(outputs);
        return j;
    };
    // Two declared jobs.
    std::vector<DeclaredJob> declared{job("rules/r.rules", 2, {"suites/", "same.txt"}), job("rules/r.rules", 6, {"other.txt"}),
                                      job("rules/r.rules", 10, {"same.txt"})};
    auto e = SameOutput({}, declared);
    ASSERT_TRUE(e);
    EXPECT_EQ(*e, "the jobs at rules/r.rules:2:3 and rules/r.rules:10:3 both declare the output \"same.txt\"");
    declared.pop_back();
    EXPECT_FALSE(SameOutput({}, declared));
    // A job that names an output twice is one job.
    EXPECT_FALSE(SameOutput({}, {job("rules/r.rules", 2, {"a.txt", "a.txt"})}));
    // A created job against the declared ones, and against another created.
    e = SameOutput(declared, {job("rules/r.rules", 9, {"x.xml"}), job("rules/r.rules", 14, {"other.txt"})});
    ASSERT_TRUE(e);
    EXPECT_EQ(*e, "the jobs at rules/r.rules:6:3 and rules/r.rules:14:3 both declare the output \"other.txt\"");
    e = SameOutput(declared, {job("rules/r.rules", 9, {"x.xml"}), job("rules/r.rules", 9, {"x.xml"})});
    ASSERT_TRUE(e);
    EXPECT_EQ(*e, "the jobs at rules/r.rules:9:3 and rules/r.rules:9:3 both declare the output \"x.xml\"");
    EXPECT_FALSE(SameOutput(declared, {job("rules/r.rules", 9, {"Lexer.xml"}), job("rules/r.rules", 9, {"Parser.xml"})}));
}

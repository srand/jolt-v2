// End-to-end tests of an int param's range (DSL-043): param jobs: int in
// 1..64 allows the ints from 1 to 64, both included, and a value outside
// the range is an error where the value was given, naming the limit.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of DSL-043.feature.
const char* libBuild = R"(task lib {
  param jobs: int in 1..64 = 4
  param level: int in ..9 = 6
  param retries: int? in 1.. = none
}
)";

const char* genRules = R"(rule gen.run {
  param repeat: int in 1.. = 1

  job {
    outputs = ["x.txt"]
    run     = ["gen", "${repeat}"]
  }
}
)";

class RangeTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "range-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace",
              "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = "
              "\"amd64\"\n  toolchain = \"gcc\"\n}\n");
        write("lib/jolt.build", libBuild);
        write("rules/gen.rules", genRules);
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // lib/jolt.build with its line 2, the declaration of jobs, replaced.
    void line2(const std::string& line) {
        write("lib/jolt.build", "task lib {\n" + line + "\n  param level: int in ..9 = 6\n  param retries: int? in 1.. = none\n}\n");
    }

    // jolt build <requests> as far as evaluation: no job runs.
    SessionResult evaluate(std::vector<std::string> requests, std::vector<std::pair<std::string, std::string>> defaults = {}) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = false;
        for (auto& [option, value] : defaults) o.defaults.push_back({option, value});
        return RunSession(o);
    }
    // jolt <args> through the command line, from the workspace.
    std::pair<int, std::string> cli(std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return {code, out.String().str() + err.String().str()};
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
    static bool has(const SessionResult& r, const std::string& name) {
        return std::any_of(r.instances.begin(), r.instances.end(), [&](const InstanceInfo& i) { return i.name == name; });
    }
    // Expects a failure whose errors name each of what.
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0) << errors(r);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
};

}  // namespace

TEST_F(RangeTest, DSL043_S01_AValueWithinTheRangeIsAcceptedBothEndsIncluded) {
    for (const char* binding : {"jobs=1", "jobs=64", "level=0", "level=9", "retries=1", "retries=500"}) {
        auto r = evaluate({std::string("lib:") + binding});
        ASSERT_EQ(r.exit_code, 0) << binding << "\n" << errors(r);
        EXPECT_TRUE(has(r, std::string("lib:") + binding + "@linux-amd64-gcc")) << binding << "\n" << ::testing::PrintToString(names(r));
    }
}

TEST_F(RangeTest, DSL043_S02_AValueOutsideTheRangeGivenInARequestIsAnErrorNamingTheLimit) {
    struct Case {
        const char* binding;
        const char* message;
    };
    for (const Case& c : {Case{"jobs=0", "the parameter \"jobs\" of \"lib\" can't be 0; it is from 1 to 64"},
                          Case{"jobs=65", "the parameter \"jobs\" of \"lib\" can't be 65; it is from 1 to 64"},
                          Case{"level=10", "the parameter \"level\" of \"lib\" can't be 10; it is at most 9"},
                          Case{"retries=0", "the parameter \"retries\" of \"lib\" can't be 0; it is at least 1"}}) {
        auto r = evaluate({std::string("lib:") + c.binding});
        failsNaming(r, {c.message});
        EXPECT_TRUE(r.instances.empty()) << c.binding;
    }
}

TEST_F(RangeTest, DSL043_S03_AValueOutsideTheRangeGivenInARequiresEntryIsAnErrorAtThatValue) {
    write("app/jolt.build", "# The application.\ntask app {\n  # its library\n  requires = [lib { jobs = 65 }]\n}\n");
    auto r = evaluate({"app"});
    // Line 4, at the column of 65; not at the declaration of jobs.
    failsNaming(r, {"app/jolt.build:4:28:", "the parameter \"jobs\" of \"lib\" can't be 65; it is from 1 to 64"});
    EXPECT_EQ(errors(r).find("lib/jolt.build:2:"), std::string::npos) << errors(r);
}

TEST_F(RangeTest, DSL043_S04_ADefaultOutsideTheRangeIsAnErrorAtTheDefault) {
    line2("  param jobs: int in 1..64 = 128");
    auto r = evaluate({"lib"});
    // Line 2, at the column of 128.
    failsNaming(r, {"lib/jolt.build:2:30:", "the parameter \"jobs\" of \"lib\" can't be 128; it is from 1 to 64"});
}

TEST_F(RangeTest, DSL043_S05_ADashDValueOutsideTheRangeEndsTheCommandBeforeAnyTaskInstanceIsInstantiated) {
    auto r = evaluate({"lib"}, {{"-d lib:jobs=0", "lib:jobs=0"}});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_TRUE(r.instances.empty()) << ::testing::PrintToString(names(r));
    EXPECT_NE(errors(r).find("-d lib:jobs=0: the parameter \"jobs\" of \"lib\" can't be 0; it is from 1 to 64"), std::string::npos) << errors(r);
    // A value within the range is the default of that build.
    auto ok = evaluate({"lib"}, {{"-d lib:jobs=64", "lib:jobs=64"}});
    ASSERT_EQ(ok.exit_code, 0) << errors(ok);
    EXPECT_TRUE(has(ok, "lib:jobs=64@linux-amd64-gcc")) << ::testing::PrintToString(names(ok));
}

TEST_F(RangeTest, DSL043_S06_NoneIsntCheckedAgainstTheRangeOfAnOptionalParam) {
    auto r = evaluate({"lib:retries=none"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // none is its default: the same task instance as lib.
    EXPECT_EQ(names(r), std::vector<std::string>{"lib@linux-amd64-gcc"});
    // And where none isn't the default.
    write("lib/jolt.build", "task lib {\n  param retries: int? in 1.. = 3\n}\n");
    auto bound = evaluate({"lib:retries=none"});
    ASSERT_EQ(bound.exit_code, 0) << errors(bound);
    EXPECT_TRUE(has(bound, "lib:retries=none@linux-amd64-gcc")) << ::testing::PrintToString(names(bound));
}

TEST_F(RangeTest, DSL043_S07_ARuleParamsValueOutsideTheRangeSetInTaskScopeIsAnErrorAtThatAssignment) {
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n  gen.repeat = 0\n}\n");
    auto r = evaluate({"gen"});
    failsNaming(r, {"gen/jolt.build:3:", "the task \"gen\": gen.repeat can't be 0; it is at least 1"});
    EXPECT_EQ(errors(r).find("rules/gen.rules:"), std::string::npos) << errors(r);
    // A value within the range, and the default, are accepted.
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n  gen.repeat = 1\n}\n");
    auto ok = evaluate({"gen"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok);
}

TEST_F(RangeTest, DSL043_S08_ARuleParamsValueOutsideTheRangeSetInTheUseBlockIsAnErrorAtThatAssignment) {
    write("gen/jolt.build", "task gen {\n  # generates\n  use rule.gen.run { repeat = 0 }\n}\n");
    auto r = evaluate({"gen"});
    // Line 3, at the column of 0.
    failsNaming(r, {"gen/jolt.build:3:31:", "the task \"gen\": repeat (gen.repeat) can't be 0; it is at least 1"});
}

// A value a preset gives is checked at the preset's assignment, and a
// default outside the range at the default in the rule (rule 6).
TEST_F(RangeTest, DSL043_ARuleParamsValueFromAPresetOrItsDefaultIsCheckedWhereItIsWritten) {
    write("gen/jolt.build", "preset quiet {\n  gen.repeat = 0\n}\n\ntask gen {\n  use rule.gen.run\n  use preset.quiet\n}\n");
    auto r = evaluate({"gen"});
    failsNaming(r, {"gen/jolt.build:2:", "gen.repeat can't be 0; it is at least 1"});
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n}\n");
    write("rules/gen.rules", "rule gen.run {\n  param repeat: int in 1..3 = 7\n\n  job {\n    outputs = [\"x.txt\"]\n    run     = [\"gen\", \"${repeat}\"]\n  }\n}\n");
    auto d = evaluate({"gen"});
    failsNaming(d, {"rules/gen.rules:2:", "gen.repeat can't be 7; it is from 1 to 3"});
}

// A per_file param's value that a file block gives is checked at the file
// block's assignment (rule 6).
TEST_F(RangeTest, DSL043_APerFileParamsValueFromAFileBlockIsCheckedAtThatAssignment) {
    write("rules/gen.rules",
          "rule gen.run {\n  param sources: list<path>\n  param level: int in ..9 = 6 per_file\n\n  for each s in sources {\n    job {\n      inputs  = [s]\n      outputs = "
          "[\"${s.stem}.txt\"]\n      run     = [\"gen\", \"${level}\"]\n    }\n  }\n}\n");
    write("gen/a.in", "a\n");
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n  gen.sources = [\"a.in\"]\n  file \"a.in\" {\n    gen.level = 12\n  }\n}\n");
    auto r = evaluate({"gen"});
    failsNaming(r, {"gen/jolt.build:5:", "gen.level can't be 12; it is at most 9"});
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n  gen.sources = [\"a.in\"]\n  file \"a.in\" {\n    gen.level = 9\n  }\n}\n");
    auto ok = evaluate({"gen"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok);
}

TEST_F(RangeTest, DSL043_S09_ARangeThatCantBeOneIsAnErrorOfTheDeclaration) {
    struct Case {
        const char* declaration;
        std::vector<std::string> detail;
    };
    for (const Case& c : {Case{"int in 9..0 = 4", {"9", "0", "9..0"}},
                          Case{"string in 1..9 = \"4\"", {"is a string", "a range", "is for an int param"}},
                          Case{"size in 1..9 = 4 MiB", {"is a size", "a range", "is for an int param"}},
                          Case{"list<int> in 1..9 = [4]", {"is a list<int>", "a range", "is for an int param"}}}) {
        line2(std::string("  param jobs: ") + c.declaration);
        auto r = evaluate({"lib"});
        failsNaming(r, {"lib/jolt.build:2:", "\"jobs\""});
        for (const auto& d : c.detail) EXPECT_NE(errors(r).find(d), std::string::npos) << c.declaration << ": " << d << "\n" << errors(r);
    }
    // Whatever value the param gets: one within the bounds as written too.
    line2("  param jobs: int in 9..0 = 4");
    failsNaming(evaluate({"lib:jobs=5"}), {"lib/jolt.build:2:", "9..0"});
}

// The same errors for a rule's param, at the rule's declaration.
TEST_F(RangeTest, DSL043_ARuleParamsRangeThatCantBeOneIsAnErrorOfTheDeclaration) {
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n}\n");
    write("rules/gen.rules", "rule gen.run {\n  param repeat: int in 9..0 = 4\n}\n");
    failsNaming(evaluate({"gen"}), {"rules/gen.rules:2:", "\"repeat\"", "9..0"});
    write("rules/gen.rules", "rule gen.run {\n  param repeat: string in 1..9 = \"4\"\n}\n");
    failsNaming(evaluate({"gen"}), {"rules/gen.rules:2:", "\"repeat\"", "is a string", "is for an int param"});
}

TEST_F(RangeTest, DSL043_S10_AMalformedRangeOrARangeOutsideAParamsDeclarationIsASyntaxError) {
    for (const char* line : {"  param jobs: int in .. = 4", "  param jobs: int in 1..cpus", "  let small = level in 1..9"}) {
        line2(line);
        auto [code, out] = cli({"build", "lib"});
        EXPECT_NE(code, 0) << line << "\n" << out;
        EXPECT_NE(out.find("lib/jolt.build:2:"), std::string::npos) << line << "\n" << out;
        EXPECT_NE(out.find("range"), std::string::npos) << line << "\n" << out;
    }
}

TEST_F(RangeTest, DSL043_S11_ARangeWithEqualBoundsAllowsThatOneValue) {
    line2("  param jobs: int in 4..4 = 4");
    failsNaming(evaluate({"lib:jobs=5"}), {"the parameter \"jobs\" of \"lib\" can't be 5; it is from 4 to 4"});
    auto ok = evaluate({"lib:jobs=4"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok);
}

TEST_F(RangeTest, DSL043_S12_ADerivedTaskDeclaresAnInheritedParamAgainWithAnotherRange) {
    write("lib/jolt.build", std::string(libBuild) + "\ntask biglib : lib {\n  param jobs: int in 1..256 = 4\n}\n");
    auto r = evaluate({"biglib:jobs=128", "lib:jobs=128"});
    failsNaming(r, {"the parameter \"jobs\" of \"lib\" can't be 128; it is from 1 to 64"});
    EXPECT_EQ(errors(r).find("biglib"), std::string::npos) << errors(r);
    auto ok = evaluate({"biglib:jobs=128"});
    ASSERT_EQ(ok.exit_code, 0) << errors(ok);
    EXPECT_TRUE(has(ok, "biglib:jobs=128@linux-amd64-gcc")) << ::testing::PrintToString(names(ok));
    // The new declaration's range replaces the inherited one, and so does a
    // list or no limit at all (rule 8).
    failsNaming(evaluate({"biglib:jobs=257"}), {"the parameter \"jobs\" of \"biglib\" can't be 257; it is from 1 to 256"});
    write("lib/jolt.build", std::string(libBuild) + "\ntask biglib : lib {\n  param jobs: int = 4\n}\n\ntask twolib : lib {\n  param jobs: int in [2, 128] = 2\n}\n");
    auto none = evaluate({"biglib:jobs=1000", "twolib:jobs=128"});
    EXPECT_EQ(none.exit_code, 0) << errors(none);
    failsNaming(evaluate({"twolib:jobs=4"}), {"\"jobs\"", "its allowed values are \"2\", \"128\""});
}

TEST_F(RangeTest, DSL043_S13_ASwitchCaseValueOutsideTheSubjectsRangeIsAnError) {
    write("lib/jolt.build",
          "task lib {\n  param jobs: int in 1..64 = 4\n  param level: int in ..9 = 6\n  param retries: int? in 1.. = none\n  switch level {\n    case 12 {\n    }\n  }\n}\n");
    auto r = evaluate({"lib"});
    failsNaming(r, {"lib/jolt.build:6:", "the case 12 can never apply: level is at most 9"});
    // Cases within the range, which don't have to cover it.
    write("lib/jolt.build",
          "task lib {\n  param jobs: int in 1..64 = 4\n  param level: int in ..9 = 6\n  param retries: int? in 1.. = none\n  switch level {\n    case 0, 9 {\n    }\n  }\n}\n");
    auto ok = evaluate({"lib"});
    EXPECT_EQ(ok.exit_code, 0) << errors(ok);
}

// A switch in a rule on its own param with a range (rule 9).
TEST_F(RangeTest, DSL043_ASwitchInARuleOnItsParamWithARangeChecksItsCases) {
    write("gen/jolt.build", "task gen {\n  use rule.gen.run\n}\n");
    write("rules/gen.rules",
          "rule gen.run {\n  param repeat: int in 1.. = 1\n\n  switch repeat {\n    case 0 {\n      job {\n        outputs = [\"x.txt\"]\n        run     = [\"gen\"]\n      "
          "}\n    }\n  }\n}\n");
    failsNaming(evaluate({"gen"}), {"rules/gen.rules:5:", "the case 0 can never apply: repeat is at least 1"});
}

TEST_F(RangeTest, DSL043_S14_JoltInspectShowsTheRangeOfATasksParam) {
    auto [code, out] = cli({"inspect", "lib"});
    ASSERT_EQ(code, 0) << out;
    EXPECT_NE(out.find("jobs: int in 1..64 = 4"), std::string::npos) << out;
    EXPECT_NE(out.find("level: int in ..9 = 6"), std::string::npos) << out;
    EXPECT_NE(out.find("retries: int? in 1.. = none"), std::string::npos) << out;
}

TEST_F(RangeTest, DSL043_S16_JoltFmtWritesARangeWithoutWhiteSpaceAroundTheDots) {
    line2("  param jobs: int in 1 .. 64 = 4");
    auto [code, out] = cli({"fmt", "lib/jolt.build"});
    ASSERT_EQ(code, 0) << out;
    EXPECT_EQ(ReadFile(Join(ws, "lib/jolt.build")), libBuild);
    // And what it wrote evaluates as before.
    failsNaming(evaluate({"lib:jobs=65"}), {"it is from 1 to 64"});
}

TEST_F(RangeTest, DSL043_S17_JoltInspectShowsTheRangeOfARulesParam) {
    auto [code, out] = cli({"inspect", "rule.gen.run"});
    ASSERT_EQ(code, 0) << out;
    EXPECT_NE(out.find("gen.repeat: int in 1.. = 1"), std::string::npos) << out;
    // With --json: its bounds, and no allowed (rule 10).
    auto [jcode, json] = cli({"inspect", "--json", "rule.gen.run"});
    ASSERT_EQ(jcode, 0) << json;
    EXPECT_NE(json.find("{\"name\":\"gen.repeat\",\"type\":\"int\",\"min\":1,\"default\":1,"), std::string::npos) << json;
    EXPECT_EQ(json.find("\"allowed\""), std::string::npos) << json;
}

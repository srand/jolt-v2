// The syntax of a build request that names one job by its output
// (ENGINE-010, DSL-004): <task>[:<param>=<value>[,<param>=<value>...]][@<config>][:<output>], through
// the session's API, evaluating without running jobs.
#include "engine/session.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class RequestTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = filepath::Join(os::TempDir(),
                            "jolt-request-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name(),
                            "ws")
                 .str();
        os::RemoveAll(filepath::Dir(ws));
        os::MkdirAll(ws, 0777);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc14"
}
)");
        write("rules/r.rules", R"(toolchain gcc14 : gcc { version = "14" }

rule objs {
  job {
    outputs = ["src/a.o"]
    run     = ["cc"]
  }
  job {
    outputs = ["src/b.o", "src/b.d"]
    run     = ["cc"]
  }
}
)");
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  use rule.objs\n}\n");
    }
    void TearDown() override { os::RemoveAll(filepath::Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        std::string p = filepath::Join(ws, rel).str();
        os::MkdirAll(filepath::Dir(p), 0777);
        os::WriteFile(p, text, 0666);
    }

    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.logs = false;
        o.cache_dir = filepath::Join(filepath::Dir(ws), "cache").str();
        return RunSession(o);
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
};

}  // namespace

TEST_F(RequestTest, ENGINE010_AnOutputFollowsTheTaskItsParametersAndItsConfiguration) {
    auto r = run({"lib:debug=true@linux-arm64-gcc:src/a.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib:debug=true@linux-arm64-gcc"});
}

TEST_F(RequestTest, ENGINE010_AnOutputMayFollowTheTaskDirectly) {
    auto r = run({"lib:src/b.o"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib@linux-amd64-gcc"});
}

TEST_F(RequestTest, ENGINE010_AnyDeclaredOutputOfAJobNamesIt) {
    auto r = run({"lib:src/b.d"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
}

TEST_F(RequestTest, ENGINE010_ALastPartWithAnEqualsSignIsABindingNotAnOutput) {
    auto r = run({"lib:debug=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), std::vector<std::string>{"lib:debug=true@linux-amd64-gcc"});
    auto u = run({"lib:src=a.o"});
    EXPECT_EQ(u.exit_code, 1);
    EXPECT_NE(errors(u).find("has no parameter \"src\""), std::string::npos) << errors(u);
}

TEST_F(RequestTest, ENGINE010_AnOutputNoJobDeclaresIsAnErrorNamingItAndTheInstance) {
    auto r = run({"lib@linux-amd64-gcc:src/c.o"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no job of the task instance \"lib@linux-amd64-gcc\" declares the output \"src/c.o\""),
              std::string::npos)
        << errors(r);
}

// A task instance with creating jobs, cxx.scan jobs here: an output no job
// it declares has may be one of the jobs they create when they run, so it
// is no error before any job runs (rule 2); whether one has it is known
// only once they have (rules 6 and 8).
TEST_F(RequestTest, ENGINE010_AnOutputOfATaskInstanceWithCreatingJobsIsNoErrorBeforeTheyRun) {
    write("mods/jolt.build", "task mods {\n  use rule.cxx.library\n  cxx.modules = true\n  cxx.sources = [\"a.cppm\"]\n}\n");
    write("mods/a.cppm", "export module a;\n");
    auto r = run({"mods:a.cppm.o"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    auto n = run({"mods:nosuch.o"});
    EXPECT_EQ(n.exit_code, 0) << errors(n);
}

TEST_F(RequestTest, ENGINE010_AnEmptyOutputAfterTheColonIsAnError) {
    auto r = run({"lib:"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("a job's output is missing after \":\""), std::string::npos) << errors(r);
}

// ---- An <output> that is a glob pattern (ENGINE-014)

TEST_F(RequestTest, ENGINE014_S04_APatternThatMatchesNothingIsAnErrorNamingItAndTheInstance) {
    auto r = run({"lib:src/net/*"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no output of a job of the task instance \"lib@linux-amd64-gcc\" matches the pattern \"src/net/*\""),
              std::string::npos)
        << errors(r);
}

TEST_F(RequestTest, ENGINE014_APatternThatMatchesSomeOutputIsNoError) {
    for (const std::string out : {"src/*", "src/?.o", "**/*.d", "src/**", "*/b.?"}) {
        auto r = run({"lib:" + out});
        EXPECT_EQ(r.exit_code, 0) << out << ": " << errors(r);
    }
    auto q = run({"lib:src/?.c"});
    EXPECT_EQ(q.exit_code, 1) << errors(q);
}

// With creating jobs, whether a created job matches is known only once they
// have run (rules 3 and 5).
TEST_F(RequestTest, ENGINE014_APatternOfATaskInstanceWithCreatingJobsIsNoErrorBeforeTheyRun) {
    write("mods/jolt.build", "task mods {\n  use rule.cxx.library\n  cxx.modules = true\n  cxx.sources = [\"a.cppm\"]\n}\n");
    write("mods/a.cppm", "export module a;\n");
    auto n = run({"mods:net/*"});
    EXPECT_EQ(n.exit_code, 0) << errors(n);
}

TEST(ENGINE014Pattern, AnOutputWithAStarOrAQuestionMarkIsAPattern) {
    EXPECT_TRUE(IsOutputPattern("src/dsl/*"));
    EXPECT_TRUE(IsOutputPattern("src/?.o"));
    EXPECT_TRUE(IsOutputPattern("src/**/x.o"));
    EXPECT_FALSE(IsOutputPattern("src/dsl/parse.cpp.o"));
    EXPECT_FALSE(IsOutputPattern("src/[ab].o"));  // '[' is no wildcard (rule 2)
}

TEST(ENGINE014Pattern, S01_StarMatchesTheOutputsOfOneDirectory) {
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/*", "src/dsl/parse.cpp.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/*", "src/dsl/eval.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/*", "src/dsl/sub/lex.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/*", "src/cli/main.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/*", "src/dsl"));
}

TEST(ENGINE014Pattern, S02_StarDoesntMatchSlash) {
    EXPECT_TRUE(MatchesOutputPattern("src/*/*.o", "src/dsl/parse.cpp.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/*/*.o", "src/cli/main.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/*/*.o", "src/dsl/sub/lex.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/*.o", "src/dsl/parse.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("*", "a/b"));
    EXPECT_TRUE(MatchesOutputPattern("*", "a.o"));
}

TEST(ENGINE014Pattern, S03_QuestionMarkMatchesOneCharacterButSlash) {
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/????.cpp.o", "src/dsl/eval.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/????.cpp.o", "src/dsl/parse.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/????.cpp.o", "src/dsl/sub/lex.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src?dsl/eval.cpp.o", "src/dsl/eval.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("a?", "a"));
}

TEST(ENGINE014Pattern, S08_DoubleStarMatchesAnyNumberOfDirectories) {
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/**/*.o", "src/dsl/parse.cpp.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/**/*.o", "src/dsl/sub/lex.cpp.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/dsl/**/*.o", "src/dsl/a/b/c.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/dsl/**/*.o", "src/cli/main.cpp.o"));
    EXPECT_TRUE(MatchesOutputPattern("**/*.o", "a.o"));
    EXPECT_TRUE(MatchesOutputPattern("**/*.o", "x/y/a.o"));
    // As the last part, any output below, as the recipes' glob (DSL-003).
    EXPECT_TRUE(MatchesOutputPattern("src/**", "src/dsl/sub/lex.cpp.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/**", "lib/a.o"));
    // Only a whole part '**' crosses directories: elsewhere it is two '*'.
    EXPECT_FALSE(MatchesOutputPattern("src/a**.o", "src/a/b.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/a**.o", "src/abc.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/**.o", "src/dsl/a.o"));
    EXPECT_TRUE(MatchesOutputPattern("src/**.o", "src/a.o"));
}

TEST(ENGINE014Pattern, AnyOtherCharacterMatchesItselfAndTheWholeOutputMatches) {
    EXPECT_TRUE(MatchesOutputPattern("src/[ab]*.o", "src/[ab]x.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/[ab]*.o", "src/a.o"));
    EXPECT_FALSE(MatchesOutputPattern("src/*.o", "src/a.o.d"));
    EXPECT_FALSE(MatchesOutputPattern("dsl/*", "src/dsl/a.o"));
    EXPECT_TRUE(MatchesOutputPattern("src\\*.o", "src\\a.o"));  // '\\' is no separator nor escape
}

// ---- The syntax itself (DSL-004 rule 8), without a workspace.

namespace {

Request parsed(const std::string& s) {
    auto r = ParseRequest(s);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << s << ": " << *e;
        return {};
    }
    return std::get<Request>(r);
}

std::string failure(const std::string& s) {
    auto r = ParseRequest(s);
    if (auto* e = std::get_if<std::string>(&r)) return *e;
    ADD_FAILURE() << s << " parsed";
    return {};
}

using KV = std::vector<std::pair<std::string, std::string>>;

KV bindings(const Request& r) {
    KV out;
    for (const auto& b : r.bindings) out.emplace_back(b.name, std::get<std::string>(b.value));
    return out;
}

}  // namespace

TEST(DSL004Request, ParamsConfigAndOutputInOneRequest) {
    Request r = parsed("lib:debug=true,opt=2@linux-amd64-gcc:src/a.o");
    EXPECT_EQ(r.task, "lib");
    EXPECT_EQ(bindings(r), (KV{{"debug", "true"}, {"opt", "2"}}));
    EXPECT_EQ(r.config, "linux-amd64-gcc");
    EXPECT_EQ(r.output, "src/a.o");
}

TEST(DSL004Request, ATaskAloneAndATaskWithAConfiguration) {
    Request r = parsed("jolt.lib");
    EXPECT_EQ(r.task, "jolt.lib");
    EXPECT_TRUE(r.bindings.empty());
    EXPECT_FALSE(r.config);
    EXPECT_FALSE(r.output);
    Request c = parsed("jolt.lib@linux-armv7:src/cli/main.cpp.o");
    EXPECT_EQ(c.config, "linux-armv7");
    EXPECT_EQ(c.output, "src/cli/main.cpp.o");
}

TEST(DSL004Request, S11_QuotedValuesHoldCommasColonsAndAtSigns) {
    EXPECT_EQ(bindings(parsed("unittests:filter='A*:B*'")), (KV{{"filter", "A*:B*"}}));
    EXPECT_EQ(bindings(parsed("lib:backend=epoll,pattern='A*:B*,C@D'")), (KV{{"backend", "epoll"}, {"pattern", "A*:B*,C@D"}}));
    EXPECT_EQ(bindings(parsed("lib:pattern=\"it's:x\",b=1")), (KV{{"pattern", "it's:x"}, {"b", "1"}}));
    Request r = parsed("lib:a='x@y'@cfg:out");
    EXPECT_EQ(bindings(r), (KV{{"a", "x@y"}}));
    EXPECT_EQ(r.config, "cfg");
    EXPECT_EQ(r.output, "out");
}

TEST(DSL004Request, AnUnquotedValueEndsAtACommaAnAtSignOrAColon) {
    Request r = parsed("lib:a=1,b=@cfg");
    EXPECT_EQ(bindings(r), (KV{{"a", "1"}, {"b", ""}}));
    EXPECT_EQ(r.config, "cfg");
    Request o = parsed("lib:a=1:src/a.o");
    EXPECT_EQ(bindings(o), (KV{{"a", "1"}}));
    EXPECT_EQ(o.output, "src/a.o");
}

TEST(DSL004Request, S12_OneColonPerParameterIsAnErrorWithAHint) {
    EXPECT_EQ(failure("lib:a=1:b=2"), "\"lib:a=1:b=2\": params are separated by ',': lib:a=1,b=2");
    EXPECT_EQ(failure("lib:a=1:b='x:y'@cfg:out"), "\"lib:a=1:b='x:y'@cfg:out\": params are separated by ',': lib:a=1,b='x:y'@cfg:out");
    EXPECT_EQ(failure("lib:a=1,b=2:c=3"), "\"lib:a=1,b=2:c=3\": params are separated by ',': lib:a=1,b=2,c=3");
}

TEST(DSL004Request, MalformedRequestsAreErrorsNamingThem) {
    EXPECT_NE(failure(":a=1").find("the task's name is missing"), std::string::npos);
    EXPECT_NE(failure("lib:=1").find("a parameter's name is missing"), std::string::npos);
    EXPECT_NE(failure("lib:a=1,").find("separated by \",\""), std::string::npos);
    EXPECT_NE(failure("lib:a=1,b").find("separated by \",\""), std::string::npos);
    EXPECT_NE(failure("lib:a='x").find("has no closing '"), std::string::npos);
    EXPECT_NE(failure("lib:a='x'y").find("is followed by \"y\""), std::string::npos);
    EXPECT_NE(failure("lib@").find("a configuration's name is missing"), std::string::npos);
    EXPECT_NE(failure("lib@cfg:").find("a job's output is missing"), std::string::npos);
}

TEST(ENGINE002Request, AnInstanceNameReadsBackAsTheSameRequest) {
    // A value that holds ",", ":" or "@" or starts with a quote is quoted in
    // an instance's name.
    using jolt::dsl::Value;
    jolt::dsl::BoundParams params{
        {"a", Value::String("x:y,z@w")}, {"b", Value::String("it's:")}, {"c", Value::String("plain")}, {"d", Value::String("'q")}};
    std::string name = jolt::dsl::InstanceName("lib", params, "cfg");
    EXPECT_EQ(name, "lib:a='x:y,z@w',b=\"it's:\",c=plain,d=\"'q\"@cfg");
    EXPECT_EQ(bindings(parsed(name)), (KV{{"a", "x:y,z@w"}, {"b", "it's:"}, {"c", "plain"}, {"d", "'q"}}));
    EXPECT_EQ(parsed(name).config, "cfg");
}

// End-to-end tests of instantiating task instances on real workspaces
// (DSL-004, DSL-005, DSL-007, ENGINE-002), through the build session.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/chan.hpp>
#include <gopp/os.hpp>
#include <gopp/sync.hpp>
#include <gopp/time.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <format>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// DSL-005's Background: the toolchain gcc14 is defined in the rules
// directory (DSL-023).
const char* workspace = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc14"
}
config windows-arm64-msvc {
  os        = "windows"
  arch      = "arm64"
  toolchain = "msvc"
}
config cortex-m4-gcc {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  board     = "stm32f4"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

class SessionTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = Join(TempDir(), "jolt-session-" + std::to_string(gopp::os::Getpid()) + "-" +
                             ::testing::UnitTest::GetInstance()->current_test_info()->name(), "ws");
        RemoveAll(Dir(ws));
        MkdirAll(ws);
        write("jolt.workspace", workspace);
        write("rules/toolchains.rules", "toolchain gcc14 : gcc { version = \"14\" }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }

    std::vector<std::pair<std::string, std::string>> defaults;  // jolt build -d (DSL-004)
    SessionResult run(std::vector<std::string> requests, std::function<void(const std::string&)> before_parse = {}) {
        SessionOptions o;
        o.defaults = defaults;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.cache_dir = Join(Dir(ws), "cache");
        o.before_parse = std::move(before_parse);
        return RunSession(o);
    }

    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::size_t jobsOf(const SessionResult& r, const std::string& kind, const std::string& name) {
        return std::count_if(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == kind && j.name == name; });
    }

    void appAndLib() {
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n}\n");
        write("app/jolt.build", "task app {\n  requires = [lib]\n}\n");
    }
};

using V = std::vector<std::string>;

}  // namespace

// ---- ENGINE-002

TEST_F(SessionTest, ENGINE002_S01_RequestedTaskAndDependenciesBecomeInstances) {
    appAndLib();
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "lib@linux-amd64-gcc"}));
}

TEST_F(SessionTest, ENGINE002_S02_BareBuildBuildsTheTaskNamedDefault) {
    appAndLib();
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "default@linux-amd64-gcc", "lib@linux-amd64-gcc"}));
}

TEST_F(SessionTest, ENGINE002_S03_BareBuildWithoutDefaultTaskFailsAfterParsing) {
    appAndLib();
    auto r = run({});
    EXPECT_EQ(jobsOf(r, "parse", "app/jolt.build"), 1u);
    EXPECT_EQ(jobsOf(r, "parse", "lib/jolt.build"), 1u);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_EQ(errors(r), "no task given, and the workspace has no task named default\n");
}

TEST_F(SessionTest, ENGINE002_S04_InstantiationStartsBeforeEveryRecipeIsParsed) {
    appAndLib();
    write("huge/jolt.build", "task huge {\n}\n");
    std::atomic<bool> huge_parsed{false};
    auto r = run({"lib"}, [&](const std::string& rel) {
        if (rel == "huge/jolt.build") {
            gopp::time::Sleep(gopp::time::Millisecond * 300);
            huge_parsed = true;
        }
    });
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(huge_parsed);
    const JobInfo* inst = nullptr;
    const JobInfo* huge = nullptr;
    for (const auto& j : r.jobs) {
        if (j.kind == "instantiate" && j.name == "lib@linux-amd64-gcc") inst = &j;
        if (j.kind == "parse" && j.name == "huge/jolt.build") huge = &j;
    }
    ASSERT_TRUE(inst && huge);
    EXPECT_LT(inst->started, huge->finished);
}

TEST_F(SessionTest, ENGINE002_S05_DuplicateFoundAfterInstantiationStartedStillFails) {
    appAndLib();
    write("huge/jolt.build", "task huge {\n}\n\ntask lib {\n}\n");
    auto r = run({"lib"}, [&](const std::string& rel) {
        if (rel == "huge/jolt.build") gopp::time::Sleep(gopp::time::Millisecond * 200);
    });
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("huge/jolt.build line 4"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("lib/jolt.build line 1"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, ENGINE002_S06_UnknownTaskIsAnError) {
    appAndLib();
    auto r = run({"ap"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no task named \"ap\""), std::string::npos) << errors(r);
}

TEST_F(SessionTest, ENGINE002_S07_UnknownParameterListsTheDeclaredOnes) {
    appAndLib();
    auto r = run({"lib:debgu=true"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"lib\" has no parameter \"debgu\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("its parameters are: debug"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, ENGINE002_S08_EvaluationErrorInUnreachedTaskDoesNotFail) {
    appAndLib();
    write("tool/jolt.build", "task tool {\n  param x: bool = 1\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(errors(r).find("tool/jolt.build"), std::string::npos);
}

TEST_F(SessionTest, ENGINE002_S09_ParseErrorInAnyRecipeFailsTheBuild) {
    appAndLib();
    write("tool/jolt.build", "task tool {\n  x = (\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("tool/jolt.build:2:"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, ENGINE002_S10_TaskInstanceReachedTwiceIsInstantiatedOnce) {
    appAndLib();
    write("test/jolt.build", "task test {\n  requires = [app, lib]\n}\n");
    auto r = run({"test", "app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "instantiate", "lib@linux-amd64-gcc"), 1u);
    EXPECT_EQ(jobsOf(r, "instantiate", "app@linux-amd64-gcc"), 1u);
}

TEST_F(SessionTest, ENGINE002_S11_DependencyCycleIsAnErrorNamingTheCycle) {
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  requires = [app]\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"app@linux-amd64-gcc\" -> \"lib@linux-amd64-gcc\" -> \"app@linux-amd64-gcc\""),
              std::string::npos)
        << errors(r);
}

TEST_F(SessionTest, ENGINE002_S13_ChainLongerThan1000InstancesIsAnError) {
    write("gen/jolt.build", "task gen {\n  param n: string = \"\"\n  requires = [gen { n = \"${n}x\" }]\n}\n");
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("from \"gen\" is longer than 1000 task instances"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, ENGINE002_S14_APrintedTaskInstanceShowsTheParametersBoundToValuesOtherThanTheirDefault) {
    write("app/jolt.build", "task app {\n  requires = [lib { debug = true }]\n}\n");
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  requires = [app]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"app@linux-amd64-gcc\" -> \"lib:debug=true@linux-amd64-gcc\" -> \"app@linux-amd64-gcc\""), std::string::npos)
        << errors(r);
}

TEST_F(SessionTest, ENGINE002_S15_APrintedValueThatHoldsAColonIsQuotedAsInARequest) {
    write("app/jolt.build", "task app {\n  requires = [lib { tag = \"a:b\" }]\n}\n");
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param tag: string = \"\"\n  requires = [app]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"app@linux-amd64-gcc\" -> \"lib:tag='a:b'@linux-amd64-gcc\" -> \"app@linux-amd64-gcc\""), std::string::npos)
        << errors(r);
}

// A value with a space or a quote is quoted too, in double quotes when it
// holds a single quote (ENGINE-002 rule 14).
TEST_F(SessionTest, ENGINE002_APrintedValueWithASpaceOrAQuoteIsQuoted) {
    write("lib/jolt.build", "task lib {\n  param tag: string = \"\"\n}\n");
    auto r = run({"lib:tag='a b'", "lib:tag=\"it's\""});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:tag=\"it's\"@linux-amd64-gcc", "lib:tag='a b'@linux-amd64-gcc"}));
}

TEST_F(SessionTest, ENGINE002_SameRequestTwiceIsOneInstance) {
    appAndLib();
    auto r = run({"lib", "lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(jobsOf(r, "instantiate", "lib@linux-amd64-gcc"), 1u);
}

// ---- ENGINE-003

// ENGINE-003-S19, rule 14's exception (DSL-001 rule 7): the parse of
// b/jolt.build is running when the parse of a/jolt.build fails; it
// finishes as failed, both syntax errors are reported, and the build exits
// with 1. Deterministic: a's parse starts only once b's runs, and b's goes
// on only once the build's status counts a failed job.
TEST_F(SessionTest, ENGINE003_S19_AFailureLetsRunningParseJobsFinishAndReportTheirErrors) {
    write("a/jolt.build", "task a {\n  x = [\n}\n");
    write("b/jolt.build", "task b {\n  y = (\n}\n");
    std::atomic<bool> bRunning{false}, failed{false}, aWaited{false}, bWaited{false};
    auto until = [](const std::atomic<bool>& f) {
        for (int k = 0; k < 10000 && !f.load(); ++k) gopp::time::Sleep(gopp::time::Millisecond);
        return f.load();
    };
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"a"};
    o.run_jobs = false;
    o.cache_dir = Join(Dir(ws), "cache");
    o.status = [&](const BuildStatus& s) {
        if (s.failed > 0) failed = true;
    };
    o.before_parse = [&](const std::string& rel) {
        if (rel == "a/jolt.build") aWaited = until(bRunning);
        if (rel == "b/jolt.build") {
            bRunning = true;
            bWaited = until(failed);
        }
    };
    auto r = RunSession(o);
    EXPECT_TRUE(aWaited);
    EXPECT_TRUE(bWaited) << "a's parse never failed while b's ran";
    EXPECT_EQ(r.exit_code, 1);
    for (const char* f : {"a/jolt.build", "b/jolt.build"}) {
        auto j = std::find_if(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& i) { return i.kind == "parse" && i.name == f; });
        ASSERT_NE(j, r.jobs.end()) << f;
        EXPECT_EQ(j->state, State::failed) << f;
        EXPECT_NE(errors(r).find(std::string(f) + ":"), std::string::npos) << f << "\n" << errors(r);
    }
}

namespace {

bool until(const std::atomic<bool>& f) {
    for (int k = 0; k < 10000 && !f.load(); ++k) gopp::time::Sleep(gopp::time::Millisecond);
    return f.load();
}

const JobInfo* jobOf(const SessionResult& r, const std::string& kind, const std::string& name) {
    auto j = std::find_if(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& i) { return i.kind == kind && i.name == name; });
    return j == r.jobs.end() ? nullptr : &*j;
}

}  // namespace

// ENGINE-003-S07 and S19, rule 14: a discover job running when the parse of
// a/jolt.build fails finishes, but the jobs it creates are added as
// cancelled (rule 8): the parse of c/jolt.build, which holds a syntax
// error, never runs and its error isn't reported, and c/d isn't walked;
// the build ends without waiting for them. Deterministic: a's parse starts
// only once c's listing has begun, and c's listing goes on only once the
// build counts a failed job.
TEST_F(SessionTest, ENGINE003_S07_AParseThatARunningDiscoverFindsAfterAFailureIsAddedAsCancelled) {
    write("a/jolt.build", "task a {\n  x = [\n}\n");
    write("c/jolt.build", "task c {\n  y = (\n}\n");
    write("c/d/jolt.build", "task d {\n}\n");
    std::atomic<bool> cListing{false}, failed{false}, aWaited{false}, cWaited{false};
    std::atomic<int> parsedC{0};
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"a"};
    o.run_jobs = false;
    o.cache_dir = Join(Dir(ws), "cache");
    o.status = [&](const BuildStatus& s) {
        if (s.failed > 0) failed = true;
    };
    o.before_discover = [&](const std::string& rel) {
        if (rel != "c") return;
        cListing = true;
        cWaited = until(failed);
    };
    o.before_parse = [&](const std::string& rel) {
        if (rel == "a/jolt.build") aWaited = until(cListing);
        if (rel.starts_with("c/")) ++parsedC;
    };
    auto r = RunSession(o);
    EXPECT_TRUE(aWaited);
    EXPECT_TRUE(cWaited) << "a's parse never failed while c was being listed";
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_EQ(parsedC.load(), 0);
    const JobInfo* a = jobOf(r, "parse", "a/jolt.build");
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a->state, State::failed);
    const JobInfo* c = jobOf(r, "discover", "c");
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->state, State::succeeded) << "the discover running at the failure finishes";
    for (auto [kind, name] : {std::pair{"parse", "c/jolt.build"}, std::pair{"discover", "c/d"}}) {
        const JobInfo* j = jobOf(r, kind, name);
        ASSERT_NE(j, nullptr) << name;
        EXPECT_EQ(j->state, State::cancelled) << name;
        EXPECT_EQ(j->started, 0u) << name << " never runs";
    }
    EXPECT_NE(errors(r).find("a/jolt.build:"), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("c/jolt.build"), std::string::npos) << errors(r);
    EXPECT_EQ(r.report.failed_jobs, 1u);
}

// ENGINE-003-S07 and S19, rule 14: the parse of b/jolt.build, running when
// the parse of a/jolt.build fails, finishes, but the component job it
// creates is added as cancelled and never expands (rule 8).
TEST_F(SessionTest, ENGINE003_S19_AComponentThatARunningParseCreatesAfterAFailureIsAddedAsCancelled) {
    write("rules/gen.classes", "class gen {\n  task ${name} {\n    requires = [missing]\n  }\n}\n");
    write("a/jolt.build", "task a {\n  x = [\n}\n");
    write("b/jolt.build", "component bc {\n  use class.gen\n}\n");
    std::atomic<bool> bRunning{false}, failed{false}, aWaited{false}, bWaited{false};
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"a"};
    o.run_jobs = false;
    o.cache_dir = Join(Dir(ws), "cache");
    o.status = [&](const BuildStatus& s) {
        if (s.failed > 0) failed = true;
    };
    o.before_parse = [&](const std::string& rel) {
        if (rel == "a/jolt.build") aWaited = until(bRunning);
        if (rel == "b/jolt.build") {
            bRunning = true;
            bWaited = until(failed);
        }
    };
    auto r = RunSession(o);
    EXPECT_TRUE(aWaited);
    EXPECT_TRUE(bWaited) << "a's parse never failed while b's ran";
    EXPECT_EQ(r.exit_code, 1);
    const JobInfo* b = jobOf(r, "parse", "b/jolt.build");
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(b->state, State::succeeded);
    const JobInfo* bc = jobOf(r, "component", "bc");
    ASSERT_NE(bc, nullptr);
    EXPECT_EQ(bc->state, State::cancelled);
    EXPECT_EQ(bc->started, 0u) << "it never runs";
    EXPECT_EQ(r.report.failed_jobs, 1u) << errors(r);
}

// ENGINE-003 rule 14 and ENGINE-006 rule 27: the first interrupt cancels
// discover and parse jobs as it does the rest: the parse of c/jolt.build,
// which a running discover finds after the interrupt, is added as
// cancelled, and the interrupt's line counts no running job, as no command
// runs. Deterministic: the interrupt is sent while c is being listed, and
// the listing goes on once its line is printed.
TEST_F(SessionTest, ENGINE006_S32_AnInterruptWhileDiscoveringCancelsTheRecipesFoundAfterItAndCountsNoRunningJob) {
    write("c/jolt.build", "task c {\n  y = (\n}\n");
    std::atomic<bool> interrupted{false}, cWaited{false};
    std::atomic<int> parsedC{0};
    gopp::sync::Mutex mu;
    std::string printed;
    auto c = gopp::make_chan<int>(16);
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"c"};
    o.run_jobs = false;
    o.cache_dir = Join(Dir(ws), "cache");
    o.interrupts = c;
    o.print = [&](const std::string& s) {
        std::lock_guard g(mu);
        printed += s;
        if (printed.find("interrupted") != std::string::npos) interrupted = true;
    };
    o.before_discover = [&](const std::string& rel) {
        if (rel != "c") return;
        c.trySend(1);
        cWaited = until(interrupted);
    };
    o.before_parse = [&](const std::string& rel) {
        if (rel.starts_with("c/")) ++parsedC;
    };
    auto r = RunSession(o);
    EXPECT_TRUE(cWaited) << printed;
    EXPECT_EQ(r.exit_code, 130) << errors(r);
    EXPECT_EQ(parsedC.load(), 0);
    EXPECT_NE(printed.find("interrupted\n"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("waiting for"), std::string::npos) << printed;
    const JobInfo* p = jobOf(r, "parse", "c/jolt.build");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->state, State::cancelled);
    EXPECT_EQ(p->started, 0u);
    EXPECT_EQ(errors(r).find("c/jolt.build"), std::string::npos) << errors(r);
}

// ENGINE-003 rule 12 with rule 14: the job whose error fails the build is
// reported with it, even when a job waiting for its task instance fails
// first because of it and that failure stops the build. Deterministic: lib's
// instantiate job goes on returning only once the build counts a failed
// job, so that app's job, which waits for lib, has failed by then unless
// lib's has.
TEST_F(SessionTest, ENGINE003_TheJobWhoseErrorFailsTheBuildIsReportedWithItBeforeTheJobsWaitingForIt) {
    write("lib/jolt.build", "task lib {\n  use rule.no_such_rule\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib]\n}\n");
    std::atomic<bool> failed{false}, waited{false};
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"app"};
    o.run_jobs = false;
    o.cache_dir = Join(Dir(ws), "cache");
    o.status = [&](const BuildStatus& s) {
        if (s.failed > 0) failed = true;
    };
    o.after_instance_failed = [&](const std::string& name) {
        if (name != "lib@linux-amd64-gcc") return;
        for (int k = 0; k < 10000 && !failed.load(); ++k) gopp::time::Sleep(gopp::time::Millisecond);
        waited = failed.load();
    };
    auto r = RunSession(o);
    EXPECT_TRUE(waited) << "the build never counted a failed job";
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("rule.no_such_rule"), std::string::npos) << errors(r);
}

// ---- DSL-004

class DSL004Test : public SessionTest {
protected:
    void SetUp() override {
        SessionTest::SetUp();
        write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param backend: string in [\"epoll\", \"iocp\"]\n}\n");
    }
};

TEST_F(DSL004Test, S01_ParametersAreBoundFromTheCommandLine) {
    auto r = run({"lib:backend=epoll,debug=true"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:debug=true,backend=epoll@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S02_UnboundParameterWithoutDefaultIsAnError) {
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("parameter \"backend\" of the task \"lib\""), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S03_ValueOutsideTheAllowedValuesIsAnError) {
    auto r = run({"lib:backend=kqueue"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"backend\" can't be \"kqueue\"; its allowed values are \"epoll\", \"iocp\""), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S25_AValueOutsideTheAllowedValuesInARequiresEntryIsAnErrorAtThatValue) {
    write("app/jolt.build", "# The application.\ntask app {\n  # its library\n  requires = [lib { backend = \"kqueue\" }]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    // Line 4, at the column of "kqueue"; not at backend's declaration.
    EXPECT_NE(errors(r).find("app/jolt.build:4:31:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"backend\" can't be \"kqueue\"; its allowed values are \"epoll\", \"iocp\""), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("lib/jolt.build:3:"), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S04_DuplicateTaskNamesAreAnError) {
    write("other/jolt.build", "# the same name\ntask lib {\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build line 1"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("other/jolt.build line 2"), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S05_SameTaskInstanceReachedTwiceIsBuiltOnce) {
    write("app/jolt.build", "task app {\n  requires = [lib { backend = \"epoll\" }]\n}\n");
    write("tool/jolt.build", "task tool {\n  requires = [lib { backend = \"epoll\" }]\n}\n");
    auto r = run({"app", "tool"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    auto n = names(r);
    EXPECT_EQ(std::count_if(n.begin(), n.end(), [](const std::string& s) { return s.starts_with("lib:"); }), 1);
}

TEST_F(DSL004Test, S07_ATaskNameMayHoldLettersDigitsAndUnderscores) {
    write("gen/jolt.build", "task gopp.protoc_gen_gopp {\n}\n");
    auto r = run({"gopp.protoc_gen_gopp"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"gopp.protoc_gen_gopp@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S08_AHyphenInATaskNameIsAnError) {
    write("net/jolt.build", "task net-utils {\n}\n");
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:1:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the task name \"net-utils\" breaks the naming rule in its part \"net-utils\""), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S09_APartOfANameThatStartsWithADigitIsAnError) {
    write("gfx/jolt.build", "task gfx.2d {\n}\n");
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("gfx/jolt.build:1:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the task name \"gfx.2d\" breaks the naming rule in its part \"2d\""), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, S10_ATaskNameAClassGeneratesMustFollowTheRule) {
    write("jolt.workspace", std::string(workspace).replace(std::string(workspace).find("\"rules\""), 7, "\"classes\""));
    write("classes/toolchains.rules", "toolchain gcc14 : gcc { version = \"14\" }\n");
    write("classes/lib.classes", "class library {\n  # 2\n  # 3\n  task ${name}.test {\n  }\n}\n");
    write("net/jolt.build", "component net-utils {\n  use class.library\n}\n");
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:1:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"net-utils.test\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("classes/lib.classes line 4"), std::string::npos) << errors(r);
}

// The naming rule holds for preset, rule, class and component names too
// (DSL-004 rule 3).
TEST_F(DSL004Test, PresetRuleClassAndComponentNamesFollowTheRule) {
    struct Case {
        std::string file, text, what, name;
    };
    for (const auto& c : std::vector<Case>{
             {"p/jolt.build", "preset warn-all {\n}\n", "preset", "warn-all"},
             {"rules/x.rules", "rule my-lib {\n}\n", "rule", "my-lib"},
             {"rules/x.classes", "class 3d {\n}\n", "class", "3d"},
             {"c/jolt.build", "component c.1 {\n}\n", "component", "c.1"},
         }) {
        SCOPED_TRACE(c.file);
        RemoveAll(Join(ws, "p"));
        RemoveAll(Join(ws, "c"));
        Remove(Join(ws, "rules/x.rules"));
        Remove(Join(ws, "rules/x.classes"));
        write(c.file, c.text);
        auto r = run({"lib:backend=epoll"});
        EXPECT_EQ(r.exit_code, 1);
        EXPECT_NE(errors(r).find(c.file + ":1:"), std::string::npos) << errors(r);
        EXPECT_NE(errors(r).find(std::format("the {} name \"{}\"", c.what, c.name)), std::string::npos) << errors(r);
    }
}

TEST_F(DSL004Test, WrongTypeFromTheCommandLineIsAnError) {
    auto r = run({"lib:debug=yes,backend=epoll"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("is a bool, and \"yes\" isn't one"), std::string::npos) << errors(r);
}

TEST_F(DSL004Test, MalformedRequestExitsWith2) {
    // (lib:debug names the job with the output "debug", ENGINE-010.)
    auto r = run({"lib:=true"});
    EXPECT_EQ(r.exit_code, 2);
}

TEST_F(DSL004Test, S11_AQuotedValueHoldsCommasColonsAndAtSigns) {
    write("lib/jolt.build",
          "task lib {\n  param debug: bool = false\n  param backend: string in [\"epoll\", \"iocp\"]\n  param pattern: string = \"*\"\n}\n");
    auto r = run({"lib:backend=epoll,pattern='A*:B*,C@D'"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    // The instance's name quotes the value, so that it reads back as the
    // same request (ENGINE-002).
    EXPECT_EQ(names(r), (V{"lib:backend=epoll,pattern='A*:B*,C@D'@linux-amd64-gcc"}));
    auto d = run({"lib:pattern=\"A*:B*,C@D\",backend=epoll"});
    EXPECT_EQ(d.exit_code, 0) << errors(d);
    EXPECT_EQ(names(d), names(r));
}

TEST_F(DSL004Test, S12_OneColonPerParameterIsAnErrorWithAHint) {
    auto r = run({"lib:backend=epoll:debug=true"});
    EXPECT_EQ(r.exit_code, 2);
    EXPECT_NE(errors(r).find("params are separated by ',': lib:backend=epoll,debug=true"), std::string::npos) << errors(r);
}

// ---- jolt build -d (DSL-004 S13 to S22)

TEST_F(DSL004Test, S13_DChangesTheDefaultForEveryInstanceThatDoesntBindTheParameter) {
    write("app/jolt.build", "task app {\n  requires = [lib { backend = \"epoll\" }]\n}\n");
    write("test/jolt.build", "task test {\n  requires = [lib { backend = \"epoll\", debug = false }]\n}\n");
    defaults = {{"-d lib:debug=true", "lib:debug=true"}};
    auto r = run({"app", "test"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "lib:backend=epoll@linux-amd64-gcc", "lib:debug=true,backend=epoll@linux-amd64-gcc",
                          "test@linux-amd64-gcc"}));
    for (const auto& i : r.instances) {
        if (i.task == "app") {
            EXPECT_EQ(i.deps, V{"lib:debug=true,backend=epoll@linux-amd64-gcc"});
        }
        if (i.task == "test") {
            EXPECT_EQ(i.deps, V{"lib:backend=epoll@linux-amd64-gcc"});
        }
    }
}

TEST_F(DSL004Test, S14_ABindingInTheRequestWinsOverD) {
    defaults = {{"-d lib:debug=true", "lib:debug=true"}};
    auto r = run({"lib:backend=epoll,debug=false"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:backend=epoll@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S16_DGivesAParameterWithoutADefaultItsValue) {
    defaults = {{"-d lib:backend=iocp", "lib:backend=iocp"}};
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:backend=iocp@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S18_AnInvalidDEndsTheCommandBeforeAnyTaskInstanceIsInstantiated) {
    struct Case {
        std::vector<std::pair<std::string, std::string>> defaults;
        std::vector<std::string> want;
    };
    for (const auto& c : std::vector<Case>{
             {{{"-d lbi:debug=true", "lbi:debug=true"}}, {"-d lbi:debug=true", "\"lbi\""}},
             {{{"-d lib:debgu=true", "lib:debgu=true"}}, {"-d lib:debgu=true", "\"debug\"", "\"backend\""}},
             {{{"-d lib:debug=maybe", "lib:debug=maybe"}}, {"-d lib:debug=maybe", "bool"}},
             {{{"-d lib:backend=kqueue", "lib:backend=kqueue"}}, {"-d lib:backend=kqueue", "\"epoll\"", "\"iocp\""}},
             {{{"-d lib:debug=true", "lib:debug=true"}, {"-d lib:debug=false", "lib:debug=false"}}, {"-d lib:debug=true", "-d lib:debug=false"}},
         }) {
        SCOPED_TRACE(c.want[0]);
        defaults = c.defaults;
        auto r = run({"lib:backend=epoll"});
        EXPECT_EQ(r.exit_code, 2) << errors(r);
        EXPECT_TRUE(r.instances.empty());
        EXPECT_EQ(std::count_if(r.jobs.begin(), r.jobs.end(), [](const JobInfo& j) { return j.kind == "instantiate"; }), 0);
        for (const auto& w : c.want) EXPECT_NE(errors(r).find(w), std::string::npos) << w << "\n" << errors(r);
    }
}

// The same option given twice with the same value is as if given once.
TEST_F(DSL004Test, TheSameDGivenTwiceWithTheSameValueIsAsIfGivenOnce) {
    defaults = {{"-d lib:debug=true", "lib:debug=true"}, {"--default lib:debug=true", "lib:debug=true"}};
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:debug=true,backend=epoll@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S19_AQuotedDValueHoldsColonsCommasAndAtSigns) {
    write("lib/jolt.build",
          "task lib {\n  param debug: bool = false\n  param backend: string in [\"epoll\", \"iocp\"]\n  param pattern: string = \"*\"\n}\n");
    defaults = {{"-d lib:pattern='A*:B*,C@D'", "lib:pattern='A*:B*,C@D'"}};
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:backend=epoll,pattern='A*:B*,C@D'@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S20_JoltInspectShowsAValueFromDAsComingFromD) {
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = Join(Dir(ws), "cache");
    o.defaults = {{"-d lib:debug=true", "lib:debug=true"}};
    auto r = InspectTask(o, "lib:backend=epoll", InspectLevel::instance);
    ASSERT_EQ(r.exit_code, 0) << [&] {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }();
    ASSERT_TRUE(r.inspection);
    bool found = false;
    for (const auto& p : r.inspection->params) {
        if (p.name != "debug") continue;
        found = true;
        ASSERT_TRUE(p.value);
        EXPECT_EQ(*p.value, jolt::dsl::Value::Bool(true));
        EXPECT_EQ(p.from_option, "-d lib:debug=true");
        EXPECT_FALSE(p.is_default);
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(r.inspection->instance, "lib:debug=true,backend=epoll@linux-amd64-gcc");
}

TEST_F(DSL004Test, S21_OneDBindsSeveralParametersOfATask) {
    defaults = {{"-d lib:debug=true,backend=iocp", "lib:debug=true,backend=iocp"}};
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:debug=true,backend=iocp@linux-amd64-gcc"}));
}

TEST_F(DSL004Test, S22_ADArgumentThatIsntAListOfBindingsIsAUsageError) {
    for (const std::string arg : {"lib:debug=true@linux-amd64-gcc", "lib:debug=true:src/a.o", "lib"}) {
        SCOPED_TRACE(arg);
        defaults = {{"-d " + arg, arg}};
        auto r = run({"lib:backend=epoll"});
        EXPECT_EQ(r.exit_code, 2) << errors(r);
        EXPECT_NE(errors(r).find("-d " + arg + ": -d takes <task>:<param>=<value>[,<param>=<value>...]"), std::string::npos) << errors(r);
    }
}

TEST_F(DSL004Test, S12_ASingleParameterIsTheSameInBothForms) {
    auto r = run({"lib:backend=epoll"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib:backend=epoll@linux-amd64-gcc"}));
}

// ---- DSL-005

TEST_F(SessionTest, DSL005_S01_SeveralConfigurationsInOneBuild) {
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app@linux-amd64-gcc", "app@windows-arm64-msvc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "app@windows-arm64-msvc"}));
}

TEST_F(SessionTest, DSL005_S02_DefaultConfigurationIsUsedWithoutAt) {
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc"}));
}

TEST_F(SessionTest, DSL005_S04_ReadingAnUndefinedAttributeIsAnError) {
    write("app/jolt.build", "task app {\n  # 2\n  # 3\n  # 4\n  # 5\n  param b: string = config.board\n}\n");
    auto r = run({"app@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("app/jolt.build:6:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"linux-amd64-gcc\" has no attribute \"board\""), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_ArbitraryAttributesCanBeRead) {
    write("fw/jolt.build", "task fw {\n  param b: string = \"BOARD_${config.board}\"\n}\n");
    auto r = run({"fw@cortex-m4-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"fw@cortex-m4-gcc"}));
}

TEST_F(SessionTest, DSL005_S05_BareMetalConfigurationNeedsAnExecutionPlatform) {
    write("jolt.workspace", "workspace {\n}\nconfig bare {\n  os        = \"none\"\n  arch      = \"armv7em\"\n  toolchain = \"gcc\"\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"bare\" has os = \"none\", so an exec block is required"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_S06_UnknownConfigurationIsAnError) {
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app@solaris-sparc"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"solaris-sparc\""), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_S08_AConfigurationNameThatStartsWithADigitIsAnError) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\nconfig 64bit-gcc {\n  os        = \"linux\"\n"
                            "  arch      = \"amd64\"\n  toolchain = \"gcc14\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                            "  toolchain = \"gcc14\"\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("jolt.workspace:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"64bit-gcc\""), std::string::npos) << errors(r);
    EXPECT_TRUE(r.instances.empty());
    EXPECT_EQ(jobsOf(r, "parse", "lib/jolt.build"), 0u);
}

TEST_F(SessionTest, DSL005_S09_AConfigurationNameEndingInExecIsAnError) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\nconfig arm.exec {\n  os        = \"linux\"\n"
                            "  arch      = \"arm64\"\n  toolchain = \"gcc14\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                            "  toolchain = \"gcc14\"\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("jolt.workspace:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"arm.exec\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("exec, which is reserved"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.instances.empty());
    EXPECT_EQ(jobsOf(r, "parse", "lib/jolt.build"), 0u);
}

// Configuration names may hold -, and parts joined by "." (DSL-005 rule 1).
TEST_F(SessionTest, DSL005_ConfigurationNamesMayHoldHyphensAndDots) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64.gcc_14\n  rules          = \"rules\"\n}\nconfig linux-amd64.gcc_14 {\n"
                            "  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc14\"\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib@linux-amd64.gcc_14]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64.gcc_14", "lib@linux-amd64.gcc_14"}));
}

TEST_F(SessionTest, DSL005_UnknownValuesOfFixedAttributesAreErrors) {
    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"tcc\"\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("toolchain = \"tcc\""), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_MissingRequiredAttributeIsAnError) {
    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os   = \"linux\"\n  arch = \"amd64\"\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"c\" has no toolchain"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_S07_AToolchainListWithTwoCxxKindsIsAnError) {
    write("jolt.workspace", "workspace {\n}\nconfig linux-amd64 {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"clang\"]\n}\n");
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the configuration \"linux-amd64\" names two C/C++ toolchains"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_AToolchainListHasOneToolchainOfEachLanguage) {
    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"gcc\", \"go\"]\n}\n");
    write("app/jolt.build", "task app {\n  param t: string = config.toolchain\n}\n");
    auto r = run({"app@c"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    // config.toolchain is the C/C++ toolchain's kind (DSL-013).
    EXPECT_EQ(names(r), (V{"app@c"}));

    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"go\", \"go\"]\n}\n");
    r = run({"app@c"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("names two go toolchains"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL005_AnEmptyToolchainListIsAnError) {
    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = []\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the configuration \"c\" has an empty toolchain list"), std::string::npos) << errors(r);
}

// ---- DSL-023

TEST_F(SessionTest, DSL023_S05_AToolchainWithAnUnknownBaseIsAnError) {
    write("rules/toolchains.rules", "toolchain gcc14 : gcc { version = \"14\" }\n\n# 3\ntoolchain x : gccc { version = \"13\" }\n");
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("rules/toolchains.rules:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"gccc\""), std::string::npos) << e;
    EXPECT_NE(e.find("the toolchains are \"clang\", \"gcc\", \"gcc14\", \"go\", \"msvc\", \"perl\", \"python\", \"rust\", \"x\" or \"zig\""), std::string::npos) << e;
}

TEST_F(SessionTest, DSL023_S06_ToolchainVersionInAConfigurationIsAnErrorNamingTheReplacement) {
    write("jolt.workspace", "workspace {\n}\nconfig linux-amd64 {\n  os                = \"linux\"\n  arch              = \"amd64\"\n"
                            "  toolchain         = \"gcc\"\n  toolchain.version = \"13\"\n}\n");
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("jolt.workspace:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("toolchain.version"), std::string::npos) << e;
    EXPECT_NE(e.find("define a toolchain with version instead"), std::string::npos) << e;
}

TEST_F(SessionTest, DSL023_ToolchainTaskInAConfigurationIsAnErrorNamingTheReplacement) {
    write("jolt.workspace", "workspace {\n}\nconfig c {\n  os             = \"linux\"\n  arch           = \"amd64\"\n"
                            "  toolchain      = \"gcc\"\n  toolchain.task = \"sdk\"\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("jolt.workspace:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("define a toolchain with task instead"), std::string::npos) << e;
}

TEST_F(SessionTest, DSL023_AnUnknownToolchainListsTheToolchainsThereAre) {
    write("jolt.workspace", "workspace {\n  rules = \"rules\"\n}\nconfig c {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc13\"\n}\n");
    auto r = run({});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("no toolchain named \"gcc13\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"gcc14\""), std::string::npos) << e;
}

TEST_F(SessionTest, DSL023_AnIncludedWorkspacesToolchainsAreItsOwn) {
    // lib's configuration names its own toolchain; the root's can't (DSL-022).
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n  include        = [\"lib\"]\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc14\"\n}\n");
    write("lib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\nconfig l {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"libgcc\"\n}\n");
    write("lib/rules/toolchains.rules", "toolchain libgcc : gcc { version = \"15\" }\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib@linux-amd64-gcc"}));

    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n  include        = [\"lib\"]\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"libgcc\"\n}\n");
    r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no toolchain named \"libgcc\""), std::string::npos) << errors(r);
}

// ---- DSL-007

TEST_F(SessionTest, DSL007_S01_DependencyInheritsTheConfiguration) {
    appAndLib();
    auto r = run({"app@windows-arm64-msvc"});
    EXPECT_EQ(names(r), (V{"app@windows-arm64-msvc", "lib@windows-arm64-msvc"}));
}

TEST_F(SessionTest, DSL007_S02_DependencyCanSwitchConfiguration) {
    write("image/jolt.build", "task image {\n  requires = [firmware@cortex-m4-gcc, companion]\n}\n");
    write("firmware/jolt.build", "task firmware {\n}\n");
    write("companion/jolt.build", "task companion {\n}\n");
    auto r = run({"image@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"companion@linux-amd64-gcc", "firmware@cortex-m4-gcc", "image@linux-amd64-gcc"}));
}

TEST_F(SessionTest, DSL007_S03_DependencyCanBindParameters) {
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n}\n");
    write("app/jolt.build", "task app {\n  requires = [lib { debug = true }]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "lib:debug=true@linux-amd64-gcc"}));
}

TEST_F(SessionTest, DSL007_ExecDependencyIsBuiltForTheExecutionPlatform) {
    write("fw/jolt.build", "task fw {\n  requires = [codegen@exec]\n}\n");
    write("codegen/jolt.build", "task codegen {\n  param os: string = config.os\n}\n");
    auto r = run({"fw@cortex-m4-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"codegen@cortex-m4-gcc.exec", "fw@cortex-m4-gcc"}));
}

TEST_F(SessionTest, DSL007_DependencyInAnotherConfigurationTakesParameters) {
    write("image/jolt.build", "task image {\n  requires = [firmware@cortex-m4-gcc { debug = true }, private lib@windows-arm64-msvc]\n}\n");
    write("firmware/jolt.build", "task firmware {\n  param debug: bool = false\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"image"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"firmware:debug=true@cortex-m4-gcc", "image@linux-amd64-gcc", "lib@windows-arm64-msvc"}));
}

TEST_F(SessionTest, DSL007_ExecIsReservedAndCantNameAConfiguration) {
    write("jolt.workspace", std::string(workspace) + "config exec {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("app/jolt.build", "task app {\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("jolt.workspace:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("exec is reserved"), std::string::npos) << errors(r);
}

// The older form [config = <name>] is no longer valid syntax: brackets
// right after a name are an index (DSL-003, DSL-007).
TEST_F(SessionTest, DSL007_BracketConfigurationIsNotValidSyntax) {
    write("image/jolt.build", "task image {\n  requires = [firmware [config = cortex-m4-gcc]]\n}\n");
    write("firmware/jolt.build", "task firmware {\n}\n");
    auto r = run({"image"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("image/jolt.build:2:"), std::string::npos) << errors(r);
}

// A workspace with the configuration py-env, which tasks pin (DSL-007).
const std::string pyEnvWorkspace =
    std::string(workspace) + "config py-env {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";

TEST_F(SessionTest, DSL007_S06_ATaskThatPinsItsConfigurationIsBuiltInIt) {
    write("jolt.workspace", pyEnvWorkspace);
    write("test/jolt.build", "task test {\n  use config.py-env\n  requires = [lib]\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"test"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib@py-env", "test@py-env"}));
    // So it is when requested with @ and its own configuration.
    r = run({"test@py-env"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"lib@py-env", "test@py-env"}));
}

TEST_F(SessionTest, DSL007_S06_APinnedTaskRequiredFromAnotherConfigurationIsBuiltInIt) {
    write("jolt.workspace", pyEnvWorkspace);
    write("test/jolt.build", "task test {\n  use config.py-env\n}\n");
    write("app/jolt.build", "task app {\n  requires = [test]\n}\n");
    auto r = run({"app@windows-arm64-msvc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@windows-arm64-msvc", "test@py-env"}));
    // Also when the entry names its own configuration.
    write("app/jolt.build", "task app {\n  requires = [test@py-env]\n}\n");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "test@py-env"}));
}

TEST_F(SessionTest, DSL007_S07_RequestingAPinnedTaskInAnotherConfigurationIsAnError) {
    write("jolt.workspace", pyEnvWorkspace);
    write("test/jolt.build", "task test {\n  use config.py-env\n}\n");
    auto r = run({"test@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"test\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc\""), std::string::npos) << e;
}

TEST_F(SessionTest, DSL007_RequiringAPinnedTaskInAnotherConfigurationIsAnError) {
    write("jolt.workspace", pyEnvWorkspace);
    write("test/jolt.build", "task test {\n  use config.py-env\n}\n");
    write("app/jolt.build", "task app {\n  # 2\n  requires = [test@windows-arm64-msvc]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"test\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"windows-arm64-msvc\""), std::string::npos) << e;
}

TEST_F(SessionTest, DSL007_MoreThanOneUseConfigIsAnError) {
    write("jolt.workspace", pyEnvWorkspace);
    write("test/jolt.build", "task test {\n  use config.py-env\n  use config.linux-amd64-gcc\n}\n");
    auto r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("test/jolt.build:3:"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL007_UseConfigInAComponentClassOrPresetIsAnError) {
    write("jolt.workspace", pyEnvWorkspace);
    // A preset.
    write("test/jolt.build", "preset pinned {\n  use config.py-env\n}\n\ntask test {\n  use preset.pinned\n}\n");
    auto r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("test/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("use config.py-env"), std::string::npos) << errors(r);
    // A component.
    write("rules/c.classes", "class c {\n  task ${name} {\n  }\n}\n");
    write("test/jolt.build", "component test {\n  use class.c\n  use config.py-env\n}\n");
    r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("test/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("use config.py-env"), std::string::npos) << errors(r);
    // A class's task block.
    write("rules/c.classes", "class c {\n  task ${name} {\n    use config.py-env\n  }\n}\n");
    write("test/jolt.build", "component test {\n  use class.c\n}\n");
    r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("rules/c.classes:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("use config.py-env"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL007_UseConfigOfExecIsAnError) {
    write("test/jolt.build", "task test {\n  use config.exec\n}\n");
    auto r = run({"test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("test/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("exec is reserved"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL007_S05_RequiringAnUnknownTaskIsAnError) {
    write("app/jolt.build", "task app {\n  # 2\n  requires = [nosuchlib]\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("app/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"nosuchlib\""), std::string::npos) << errors(r);
}

// ---- DSL-003: errors evaluating a task's body and its rules

TEST_F(SessionTest, DSL003_S11_ForEachInATasksBodyIsAnError) {
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["a.c"]
  for each f in ["a.c"] {
    cxx.defines += ["X"]
  }
}
)");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("comprehension"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL003_S14_OutInATasksBodyIsAnError) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.c\"]\n  cxx.defines = [\"OUT=${out}\"]\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("unknown name \"out\""), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL003_S15_APlaceholderWhereEvaluationNeedsTheTextIsAnError) {
    write("rules/gen.rules", R"(rule gen {
  # 2
  # 3
  # 4
  job {
    outputs = ["${out}/a.h"]
    run     = ["gen"]
  }
}
)");
    write("app/jolt.build", "task app {\n  use rule.gen\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("rules/gen.rules:6:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("relative to ${out}, without placeholders"), std::string::npos) << errors(r);
}

TEST_F(SessionTest, DSL003_S19_ListingAVariableTheSandboxSetsInEnvIsAnError) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  env         = [\"PATH\"]\n  cxx.sources = [\"a.c\"]\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"PATH\""), std::string::npos) << errors(r);
    // So is every other variable the sandbox sets (SANDBOX-001 rule 9).
    for (const char* v : {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "PYTHONDONTWRITEBYTECODE", "USER", "LOGNAME", "SystemRoot",
                          "NUMBER_OF_PROCESSORS"}) {
        write("lib/jolt.build", std::format("task lib {{\n  use rule.cxx.library\n  env         = [\"CC\", \"{}\"]\n  cxx.sources = [\"a.c\"]\n}}\n", v));
        r = run({"lib"});
        EXPECT_EQ(r.exit_code, 1) << v;
        EXPECT_NE(errors(r).find(std::format("\"{}\"", v)), std::string::npos) << errors(r);
    }
}

// ---- DSL-005: host and the execution platform

TEST_F(SessionTest, DSL005_S10_AConfigurationNamedHostIsAnError) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\nconfig host {\n  os        = \"linux\"\n"
                            "  arch      = \"amd64\"\n  toolchain = \"gcc14\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n"
                            "  toolchain = \"gcc14\"\n}\n");
    write("lib/jolt.build", "task lib {\n}\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("jolt.workspace:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("host is the builtin configuration"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.instances.empty());
    EXPECT_EQ(jobsOf(r, "parse", "lib/jolt.build"), 0u);
}

TEST_F(SessionTest, DSL005_S11_TheExecutionPlatformOfAnotherPlatformHasNoneOfTheConfigurationsOwnAttributes) {
    write("rules/gen.rules", "rule gen {\n  tool codegen = task codegen@exec\n  job {\n    outputs = [\"a.h\"]\n    run     = [\"${codegen}\"]\n  }\n}\n");
    write("fw/jolt.build", "task fw {\n  use rule.gen\n}\n");
    write("codegen/jolt.build", "task codegen {\n  # 2\n  param b: string = config.board\n}\n");
    auto r = run({"fw@cortex-m4-gcc"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("codegen/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"board\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"cortex-m4-gcc.exec\""), std::string::npos) << e;
    // Its os and arch are the exec block's.
    write("codegen/jolt.build", "task codegen {\n  param p: string = \"${config.os}-${config.arch}\"\n}\n");
    // A binding equal to the default isn't printed (ENGINE-002 rule 14), so
    // binding p to linux-amd64 shows that the default is linux-amd64.
    write("fw/jolt.build", "task fw {\n  requires = [codegen@exec { p = \"linux-amd64\" }]\n}\n");
    r = run({"fw@cortex-m4-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"codegen@cortex-m4-gcc.exec", "fw@cortex-m4-gcc"}));
    write("fw/jolt.build", "task fw {\n  requires = [codegen@exec { p = \"linux-arm64\" }]\n}\n");
    r = run({"fw@cortex-m4-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"codegen:p=linux-arm64@cortex-m4-gcc.exec", "fw@cortex-m4-gcc"}));
}

// ---- DSL-007: the configuration of a task instance

TEST_F(SessionTest, DSL007_S08_AConfigurationPassesDownThroughEveryLevelOfRequires) {
    write("image/jolt.build", "task image {\n  requires = [firmware@cortex-m4-gcc]\n}\n");
    write("firmware/jolt.build", "task firmware {\n  requires = [hal]\n}\n");
    write("hal/jolt.build", "task hal {\n}\n");
    auto r = run({"image@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"firmware@cortex-m4-gcc", "hal@cortex-m4-gcc", "image@linux-amd64-gcc"}));
}

TEST_F(SessionTest, DSL007_S09_ExecOnAConfigurationsOwnPlatformIsThatConfiguration) {
    write("app/jolt.build", "task app {\n  requires = [codegen@exec, lib]\n}\n");
    write("lib/jolt.build", "task lib {\n  requires = [codegen]\n}\n");
    write("codegen/jolt.build", "task codegen {\n}\n");
    auto r = run({"app@linux-amd64-gcc"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(names(r), (V{"app@linux-amd64-gcc", "codegen@linux-amd64-gcc", "lib@linux-amd64-gcc"}));
}

TEST_F(SessionTest, DSL007_S10_ABuildRequestCantUseExec) {
    write("codegen/jolt.build", "task codegen {\n}\n");
    auto r = run({"codegen@exec"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("exec names the execution platform"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.instances.empty());
}

TEST_F(SessionTest, DSL007_S11_ABuildRequestCantNameAnExecutionPlatform) {
    write("codegen/jolt.build", "task codegen {\n}\n");
    auto r = run({"codegen@cortex-m4-gcc.exec"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("exec names the execution platform"), std::string::npos) << errors(r);
    EXPECT_TRUE(r.instances.empty());
}

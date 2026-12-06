// End-to-end tests of rule.go.executable and rule.go.test (GO-001, GO-002),
// with the go on PATH (IDENT-001 rule 15, SANDBOX-001 rule 3). They skip
// with a message on a machine without go.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <regex>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

class GoTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::string version;  // the go on PATH's, as 1.26.8
    std::string minor;    // as 1.26

    void SetUp() override {
        auto v = jolt::ident::Output({"go", "env", "GOVERSION"});
        if (!v || !v->starts_with("go")) GTEST_SKIP() << "no go on PATH: the Go rules aren't tested (GO-001)";
        version = v->substr(2, v->find_first_of(" \n") - 2);
        minor = version.substr(0, version.find('.', version.find('.') + 1));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "go-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        workspace("[\"gcc\", \"go1\"]", "toolchain go1 : go { version = \"" + minor + "\" }\n");
        write("svc/jolt.build", "task svc {\n  use rule.go.executable\n}\n");
        write("svc/go.mod", "module example.com/svc\n\ngo 1.21\n");
        write("svc/go.sum", "");
        write("svc/main.go", "package main\n\nimport \"fmt\"\n\nvar version = \"dev\"\n\nfunc main() { fmt.Println(\"hello\", version) }\n");
    }
    void TearDown() override {
        if (base.empty()) return;
        // go makes its module cache read-only.
        MakeTreeWritable(base);
        RemoveAll(base);
    }

    void workspace(const std::string& toolchain, const std::string& definitions) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n");
        write("rules/toolchains.rules", definitions);
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    int verbosity = 0;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.verbosity = verbosity;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The jobs that ran, by name.
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
    static bool ranOne(const SessionResult& r, const std::string& part) {
        auto names = ran(r);
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return n.find(part) != std::string::npos; });
    }
    // The run arguments of a job of an instance, as text.
    static std::string command(const SessionResult& r, const std::string& kind) {
        std::string out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind != kind) continue;
                for (const auto& a : j.run) out += plain(a) + "\n";
            }
        }
        return out;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64", rel); }
    std::string runProgram(const std::string& p) { return jolt::ident::Output({p}).value_or("(failed)"); }

    // The module of GO-002: the packages parse and store, with tests.
    void testModule(bool failing = false) {
        write("svc/jolt.build", "task svc.test {\n  param run: string = \"\"\n  param parallel: bool = false\n  use rule.go.test {\n    run      = run\n    parallel = parallel\n  }\n}\n");
        write("svc/parse/parse.go", "package parse\n\nimport \"strings\"\n\nfunc Escape(s string) string { return strings.ReplaceAll(s, \"<\", \"&lt;\") }\n");
        write("svc/parse/parse_test.go", std::string("package parse\n\nimport \"testing\"\n\nfunc TestEscape(t *testing.T) {\n  if Escape(\"a<b\") != \"") +
                                             (failing ? "wrong" : "a&lt;b") + "\" {\n    t.Fatal(\"bad escape\")\n  }\n}\n\nfunc TestOther(t *testing.T) {}\n");
        write("svc/store/store.go", "package store\n\nfunc Put(k string) string { return k }\n");
        write("svc/store/store_test.go", "package store\n\nimport \"testing\"\n\nfunc TestPut(t *testing.T) {\n  if Put(\"a\") != \"a\" {\n    t.Fatal(\"bad\")\n  }\n}\n");
        Remove(Join(ws, "svc/main.go"));
    }
};

}  // namespace

TEST_F(GoTest, GO001_S01_AGoProgramIsBuiltAndPublishedAsTheTasksProgram) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "go.build");
    for (const char* s : {"--goos=linux", "--goarch=amd64", "-trimpath", "--cgo=0", "-buildvcs=false"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_TRUE(ranOne(r, "go.build svc")) << printed;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "hello dev\n");
}

// SANDBOX-001 S15: the go.build job reads the standard library below the
// go toolchain's GOROOT, outside the workspace, without breaking a
// sandbox rule; S01 builds fmt from it.
TEST_F(GoTest, SANDBOX001_S15_AGoJobCanReadItsToolchainsGoroot) {
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed.find("sandbox"), std::string::npos) << printed;
}

// ENGINE-006 rule 23, IDENT-003: the go toolchain's discovery is reported
// as toolchain.discover <configuration> go, at the default level when go
// env ran; the next build keeps it, and says so at the verbose level.
TEST_F(GoTest, ENGINE006_TheGoToolchainsDiscoveryIsReportedAsAJob) {
    auto first = run({"svc"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_NE(printed.find("succeeded toolchain.discover linux-amd64 go ("), std::string::npos) << printed;
    verbosity = 1;
    auto again = run({"svc"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_TRUE(std::regex_search(printed, std::regex("(^|\n)succeeded toolchain\\.discover linux-amd64 go: kept \\([0-9.]+ s\\)\n"))) << printed;
    verbosity = 0;
    auto quiet = run({"svc"});
    ASSERT_EQ(quiet.exit_code, 0) << errors(quiet) << printed;
    EXPECT_EQ(printed.find("toolchain.discover"), std::string::npos) << printed;
}

TEST_F(GoTest, GO001_S02_EditingAGoSourceBuildsTheProgramAgain) {
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    write("svc/main.go", "package main\n\nimport \"fmt\"\n\nfunc main() { fmt.Println(\"edited\") }\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "go.build svc")) << printed;
    EXPECT_FALSE(ranOne(r, "go.modules")) << printed;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "edited\n");
}

TEST_F(GoTest, GO001_S03_AConfigurationWithoutAGoToolchainCantBuildGo) {
    workspace("\"gcc\"", "");
    auto r = run({"svc"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"\"svc\"", "rule.go.executable", "\"linux-amd64\"", "names no go toolchain"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GoTest, GO001_S04_AGoToolchainOfAnotherVersionIsNotUsed) {
    workspace("[\"gcc\", \"go119\"]", "toolchain go119 : go { version = \"1.19\" }\n");
    auto r = run({"svc"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    for (const std::string& s : {std::string("\"go119\""), std::string("1.19"), version}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GoTest, GO001_S05_CgoLinksACLibraryOfADependency) {
    write("crc/jolt.build", "task crc {\n  use rule.cxx.library\n  cxx.sources = [\"crc.c\"]\n  cxx.headers = [\"include/crc.h\"]\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("crc/include/crc.h", "int crc_of(int x);\n");
    write("crc/crc.c", "#include \"crc.h\"\nint crc_of(int x) { return x * 7; }\n");
    write("svc/jolt.build", "task svc {\n  requires = [crc]\n  use rule.go.executable\n  go.cgo = true\n}\n");
    write("svc/main.go", "package main\n\n/*\n#include \"crc.h\"\n*/\nimport \"C\"\nimport \"fmt\"\n\nfunc main() { fmt.Println(int(C.crc_of(6))) }\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "go.build");
    for (const char* s : {"--cgo=1", "--cc=${toolchain.cc}", "--cflag=-I", "libcrc.a"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "42\n");
}

TEST_F(GoTest, GO001_S06_BuildTagsAndLdflagsReachGoBuild) {
    write("svc/jolt.build", "task svc {\n  use rule.go.executable {\n    tags    = [\"netgo\"]\n    ldflags = [\"-X\", \"main.version=1.0\"]\n  }\n}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "go.build");
    EXPECT_NE(cmd.find("--tags=netgo"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("-ldflags\n-X main.version=1.0\n"), std::string::npos) << cmd;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "hello 1.0\n");
}

TEST_F(GoTest, GO001_S07_TheProgramIsNamedAfterThePackagesDirectory) {
    write("svc/cmd/server/main.go", "package main\n\nfunc main() { println(\"server\") }\n");
    Remove(Join(ws, "svc/main.go"));
    write("svc/jolt.build", "task svc {\n  use rule.go.executable { package = \"./cmd/server\" }\n}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("svc/bin/server"))) << printed;
}

TEST_F(GoTest, GO001_S08_EditingAFileNoPackageReadsDoesntBuildAgain) {
    write("svc/README.md", "svc\n");
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    write("svc/README.md", "svc, edited\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranOne(r, "go.build")) << printed;
}

TEST_F(GoTest, GO001_S09_AnEmbeddedFileCountsByItsContent) {
    write("svc/static/index.html", "<p>one</p>\n");
    write("svc/main.go", "package main\n\nimport (\n  _ \"embed\"\n  \"fmt\"\n)\n\n//go:embed static/index.html\nvar index string\n\nfunc main() { fmt.Print(index) }\n");
    ASSERT_EQ(run({"svc"}).exit_code, 0) << printed;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "<p>one</p>\n");
    write("svc/static/index.html", "<p>two</p>\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "go.build")) << printed;
    EXPECT_EQ(runProgram(out("svc/bin/svc")), "<p>two</p>\n");
}

TEST_F(GoTest, GO002_S01_WithParallelOnAListingJobCreatesOneTestJobPerPackage) {
    testModule();
    auto r = run({"svc.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "go.list ./...")) << printed;
    EXPECT_TRUE(ranOne(r, "go.test example.com/svc/parse")) << printed;
    EXPECT_TRUE(ranOne(r, "go.test example.com/svc/store")) << printed;
    std::string xml = readFile(out("svc.test+parallel=true/report/svc.test.xml"));
    for (const char* s : {"TestEscape", "TestOther", "TestPut", "example.com/svc/parse", "example.com/svc/store"}) EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
}

TEST_F(GoTest, GO002_S02_AFailedTestFailsTheBuildAndIsNamed) {
    testModule(true);
    auto r = run({"svc.test:parallel=true"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"svc.test", "example.com/svc/parse", "TestEscape"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    // Its line is followed by go test's output.
    auto at = printed.find("failed svc.test");
    ASSERT_NE(at, std::string::npos) << printed;
    EXPECT_NE(printed.find("bad escape", at), std::string::npos) << printed;
}

TEST_F(GoTest, GO002_S03_APassingPackageIsFoundInTheCache) {
    testModule();
    ASSERT_EQ(run({"svc.test:parallel=true"}).exit_code, 0) << printed;
    write("svc/store/store.go", "package store\n\nfunc Put(k string) string { return k + \"\" }\n");
    auto r = run({"svc.test:parallel=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranOne(r, "go.test example.com/svc/parse")) << printed;
    EXPECT_TRUE(ranOne(r, "go.test example.com/svc/store")) << printed;
}

TEST_F(GoTest, GO002_S04_AParamForwardedFromTheCommandLineSelectsTests) {
    testModule();
    auto r = run({"svc.test:run=TestEscape"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(command(r, "go.test").find("-run\nTestEscape\n"), std::string::npos) << command(r, "go.test");
    std::string xml = readFile(out("svc.test+run=TestEscape/report/svc.test.xml"));
    EXPECT_NE(xml.find("TestEscape"), std::string::npos) << xml;
    EXPECT_EQ(xml.find("TestOther"), std::string::npos) << xml;
}

TEST_F(GoTest, GO002_S05_ACountBelowOneIsAnEvaluationError) {
    testModule();
    write("svc/jolt.build", "task svc.test {\n  use rule.go.test { count = 0 }\n}\n");
    auto r = run({"svc.test"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"go.count", " 0", "at least 1"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GoTest, GO002_ATimeoutThatIsntAPositiveGoDurationIsAnEvaluationError) {
    testModule();
    write("svc/jolt.build", "task svc.test {\n  use rule.go.test { timeout = \"-5s\" }\n}\n");
    auto r = run({"svc.test"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"go.timeout", "-5s", "positive Go duration"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GoTest, GO002_RaceWithoutCgoIsAnEvaluationError) {
    testModule();
    write("svc/jolt.build", "task svc.test {\n  use rule.go.test { race = true }\n}\n");
    auto r = run({"svc.test"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    for (const char* s : {"go.race", "go.cgo"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(GoTest, GO002_S06_WithoutParallelOneJobTestsEveryPackage) {
    testModule();
    auto r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "go.test ./...")) << printed;
    EXPECT_FALSE(ranOne(r, "go.list")) << printed;
    std::string xml = readFile(out("svc.test/report/svc.test.xml"));
    for (const char* s : {"TestEscape", "TestPut"}) EXPECT_NE(xml.find(s), std::string::npos) << s << "\n" << xml;
}

TEST_F(GoTest, GO002_S07_WithoutParallelAFileNoPackageReadsDoesntRunTheTestsAgain) {
    testModule();
    write("svc/docs/notes.md", "notes\n");
    ASSERT_EQ(run({"svc.test"}).exit_code, 0) << printed;
    write("svc/docs/notes.md", "notes, edited\n");
    auto r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ranOne(r, "go.test")) << printed;
}

TEST_F(GoTest, GO003_S01_TheGoBuildJobReadsTheModuleCacheWithTheNetworkOff) {
    // A module of go.sum, served by no proxy: the build reads the cache the
    // go.modules job wrote. Here the module needs none, so nothing is fetched.
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string cmd = command(r, "go.build");
    EXPECT_NE(cmd.find("--modcache="), std::string::npos) << cmd;
    EXPECT_TRUE(IsDir(out("svc/modules/modcache"))) << printed;
}

// ---- DSL-008: results of the Go rules (GO-002 rule 4, GO-003 rule 4) and
// params that take workspace paths only (rule 36)

// DSL-008-S51, go.executable: rule.go.executable provides cache, the
// directory of the module cache; a later use line reads out.cache through a
// path param, after the go.modules job.
TEST_F(GoTest, DSL008_S51_GoExecutableCacheFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("rules/read.rules", std::string("host jolttest\n\n") + readRules);
    write("svc/jolt.build", "task svc {\n  out = use rule.go.executable\n  use rule.test.read { input = out.cache }\n}\n");
    auto r = run({"svc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "svc@linux-amd64";
    auto modules = DeclaredJobs(r, inst, "go.modules"), read = DeclaredJobs(r, inst, "job");
    ASSERT_EQ(modules.size(), 1u);
    ASSERT_EQ(read.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*read[0], *modules[0]));
    EXPECT_TRUE(RanBefore(r, inst + " go.modules", inst + " job")) << printed;
    EXPECT_EQ(readFile(out("svc/seen/seen")), "seen\n");
}

// DSL-008-S51, go.test: rule.go.test provides report, the merged JUnit
// report, and cache; a later use line reads out.report, after the
// go.report job.
TEST_F(GoTest, DSL008_S51_GoTestReportFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("rules/read.rules", std::string("host jolttest\n\n") + readRules);
    testModule();
    write("svc/jolt.build", "task svc.test {\n  out = use rule.go.test\n  use rule.test.copy { file = out.report }\n  use rule.test.read { input = out.cache }\n}\n");
    auto r = run({"svc.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string inst = "svc.test@linux-amd64";
    auto report = DeclaredJobs(r, inst, "go.report"), modules = DeclaredJobs(r, inst, "go.modules"), jobs = DeclaredJobs(r, inst, "job");
    ASSERT_EQ(report.size(), 1u);
    ASSERT_EQ(modules.size(), 1u);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_TRUE(ReadsOutputOf(*jobs[0], *report[0]));
    EXPECT_TRUE(ReadsOutputOf(*jobs[1], *modules[0]));
    EXPECT_TRUE(RanBeforeAll(r, inst + " go.report", inst + " job copy")) << printed;
    const std::string xml = readFile(out("svc.test/report/svc.test.xml"));
    ASSERT_NE(xml.find("TestEscape"), std::string::npos) << printed;
    EXPECT_EQ(readFile(out("svc.test/copied/copy")), xml);
}

// DSL-008-S61: module names the root of a Go module and takes workspace
// paths only: a directory that a job of the task produces is an evaluation
// error naming the rule, the param and the line.
TEST_F(GoTest, DSL008_S61_APathAJobProducesIsAnErrorForModule) {
    for (const std::string rule : {"go.executable", "go.test"}) {
        SCOPED_TRACE(rule);
        write("svc/jolt.build", "task svc {\n  src = use rule.http.get\n  use rule." + rule + " { module = src.dir }\n  http.url    = \"https://files.example/svc.tar.gz\"\n" +
                                    "  http.sha256 = \"" + std::string(64, 'a') + "\"\n}\n");
        auto r = run({"svc"});
        EXPECT_NE(r.exit_code, 0);
        std::string e = errors(r);
        for (const std::string& s : {"rule." + rule, std::string("\"module\" (go.module)"), std::string("svc/jolt.build:3:"),
                                     std::string("workspace paths only")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        EXPECT_TRUE(ran(r).empty()) << printed;
    }
}

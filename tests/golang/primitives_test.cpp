// Unit tests of the primitives of rule.go.executable and rule.go.test
// (GO-001, GO-002): their commands, checks, listings and depfiles.
#include "golang/primitives.hpp"

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::golang;
using jolt::dsl::Value;

namespace {

jolt::cxx::Context context(std::vector<std::string> files = {"svc/go.mod", "svc/go.sum", "svc/main.go", "svc/README.md"}) {
    jolt::cxx::Context c;
    c.target_os = "linux";
    c.target_arch = "amd64";
    c.task_name = "svc";
    c.config_name = "linux-amd64";
    c.files_below = [files](const std::string&) { return files; };
    return c;
}

jolt::cxx::FieldValues buildFields() {
    jolt::cxx::FieldValues f;
    f["module"] = Value::Path("svc");
    f["modules"] = Value::Generated("svc@linux-amd64/go.executable#0", "modcache/");
    f["package"] = Value::String(".");
    return f;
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

std::string args(const jolt::cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) s += plain(a) + "\n";
    return s;
}

}  // namespace

TEST(GO001, TheBuildJobRunsGoBuildForTheConfigurationsPlatform) {
    auto c = jolt::golang::Translate("go.build", buildFields(), context());
    ASSERT_EQ(c.index(), 0u) << std::get<1>(c);
    auto cmd = std::get<jolt::cxx::Command>(c);
    std::string a = args(cmd);
    for (const char* s : {"build\n", "--goos=linux\n", "--goarch=amd64\n", "--cgo=0\n", "-trimpath\n", "-buildvcs=false\n", "--pkg=.\n"}) {
        EXPECT_NE(a.find(s), std::string::npos) << s << "\n" << a;
    }
    EXPECT_EQ(cmd.outputs, std::vector<std::string>{"svc"});
    auto macos = context();
    macos.target_os = "macos";
    EXPECT_NE(args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", buildFields(), macos))).find("--goos=darwin"), std::string::npos);
    auto none = context();
    none.target_os = "none";
    EXPECT_EQ(jolt::golang::Translate("go.build", buildFields(), none).index(), 1u);
}

TEST(GO001, GoModAndGoSumAreInputsAndEveryOtherFileACandidate) {
    auto cmd = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", buildFields(), context()));
    std::vector<std::string> inputs, candidates;
    for (const auto& v : cmd.inputs) inputs.push_back(v.text);
    for (const auto& v : cmd.candidates) candidates.push_back(v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"svc/go.mod", "svc/go.sum", "modcache/"}));
    EXPECT_EQ(candidates, (std::vector<std::string>{"svc/main.go", "svc/README.md"}));
    EXPECT_EQ(cmd.depfile, "go.d");
    // A module without go.mod is an error.
    EXPECT_EQ(jolt::golang::Translate("go.build", buildFields(), context({"svc/main.go"})).index(), 1u);
}

TEST(GO001, S07_TheProgramIsNamedAfterThePackagesDirectory) {
    auto f = buildFields();
    f["package"] = Value::String("./cmd/server");
    EXPECT_EQ(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context())).outputs, std::vector<std::string>{"server"});
    f["name"] = Value::String("api");
    EXPECT_EQ(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context())).outputs, std::vector<std::string>{"api"});
}

TEST(GO001, S06_TagsAndLdflagsAreGoBuildsFlags) {
    auto f = buildFields();
    f["tags"] = Value::List({Value::String("netgo"), Value::String("osusergo")});
    f["ldflags"] = Value::List({Value::String("-X"), Value::String("main.version=1.0"), Value::String("-s w")});
    std::string a = args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context())));
    EXPECT_NE(a.find("--tags=netgo,osusergo\n"), std::string::npos) << a;
    EXPECT_NE(a.find("-ldflags\n-X main.version=1.0 '-s w'\n"), std::string::npos) << a;
}

TEST(GO001, CgoPassesTheDependenciesHeadersAndLibraries) {
    auto f = buildFields();
    f["cgo"] = Value::Bool(true);
    f["incpaths"] = Value::List({Value::Generated("crc@x/cxx.library#1", "include")});
    f["defines"] = Value::List({Value::String("CRC=1")});
    f["archives"] = Value::List({Value::Generated("crc@x/cxx.library#1", "libcrc.a")});
    f["libs"] = Value::List({Value::String("z")});
    auto cmd = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context()));
    std::string a = args(cmd);
    for (const char* s : {"--cgo=1\n", "--cc=${toolchain.cc}\n", "--cxx=${toolchain.cxx}\n", "--cflag=-DCRC=1\n", "--ldflag=-lz\n"}) EXPECT_NE(a.find(s), std::string::npos) << s << "\n" << a;
    EXPECT_TRUE(std::any_of(cmd.inputs.begin(), cmd.inputs.end(), [](const Value& v) { return v.text == "libcrc.a"; }));
}

TEST(GO001, GeneratedSourcesReachGoThroughOverlay) {
    auto f = buildFields();
    f["sources"] = Value::List({Value::Generated("svc@x/pb#0", "api/api.pb.go")});
    std::string a = args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context())));
    EXPECT_NE(a.find("--overlay=api/api.pb.go="), std::string::npos) << a;
    // A workspace file as a generated source is an error naming both.
    auto ws = context({"svc/go.mod", "svc/api/api.pb.go"});
    auto e = jolt::golang::Translate("go.build", f, ws);
    ASSERT_EQ(e.index(), 1u);
    EXPECT_NE(std::get<1>(e).find("svc/api/api.pb.go"), std::string::npos);
}

TEST(GO002, TheTestAndListJobsRunGoTestsFlags) {
    auto f = buildFields();
    f.erase("package");
    f["packages"] = Value::String("./...");
    f["run"] = Value::String("TestEscape");
    f["count"] = Value::Int(2);
    f["short"] = Value::Bool(true);
    f["timeout"] = Value::String("1m");
    auto t = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.test", f, context()));
    std::string a = args(t);
    for (const char* s : {"test\n", "--pkg=./...\n", "-run\nTestEscape\n", "-count=2\n", "-short\n", "-timeout=1m\n", "-trimpath\n"}) EXPECT_NE(a.find(s), std::string::npos) << s << "\n" << a;
    // vet absent or true: go test vets as by default; false: -vet=off (GO-002 rule 3).
    EXPECT_EQ(a.find("-vet"), std::string::npos) << a;
    f["vet"] = Value::Bool(true);
    EXPECT_EQ(args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.test", f, context()))).find("-vet"), std::string::npos);
    f["vet"] = Value::Bool(false);
    EXPECT_NE(args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.test", f, context()))).find("-vet=off\n"), std::string::npos);
    f.erase("vet");
    EXPECT_EQ(t.outputs, std::vector<std::string>{"go.test/all.report"});
    EXPECT_EQ(t.depfile, "go.d");
    auto l = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.list", f, context()));
    EXPECT_EQ(l.outputs, std::vector<std::string>{"go.list"});
    jolt::cxx::FieldValues r;
    r["reports"] = Value::List({Value::Generated("j", "go.list")});
    EXPECT_EQ(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.report", r, context())).outputs, std::vector<std::string>{"svc.xml"});
}

TEST(GO002, S05_CountTimeoutAndRaceAreChecked) {
    auto names = [](const std::string& n) { return "go." + n; };
    jolt::cxx::FieldValues f;
    f["count"] = Value::Int(0);
    auto e = Check("go.test", f, names);
    ASSERT_TRUE(e);
    EXPECT_NE(e->message.find("go.count is 0"), std::string::npos) << e->message;
    EXPECT_NE(e->message.find("at least 1"), std::string::npos) << e->message;
    f["count"] = Value::Int(1);
    f["timeout"] = Value::String("0s");
    e = Check("go.list", f, names);
    ASSERT_TRUE(e);
    EXPECT_EQ(e->field, "timeout");
    f["timeout"] = Value::String("10m");
    // race no longer needs cgo = true: it turns cgo on (GO-002 rule 3).
    f["race"] = Value::Bool(true);
    EXPECT_FALSE(Check("go.test", f, names));
    f["cgo"] = Value::Bool(true);
    EXPECT_FALSE(Check("go.test", f, names));
}

// GO-001 rule 7: the platforms of Go's race detector, by Jolt's os and
// arch names.
TEST(GO001, RaceSupportedPlatforms) {
    for (auto [os, arch] : {std::pair{"linux", "amd64"}, {"linux", "arm64"}, {"macos", "amd64"}, {"macos", "arm64"}, {"windows", "amd64"}}) {
        EXPECT_TRUE(jolt::golang::RaceSupported(os, arch)) << os << "/" << arch;
    }
    for (auto [os, arch] : {std::pair{"windows", "arm64"}, {"none", "armv7em"}, {"linux", "armv7em"}, {"none", "amd64"}}) {
        EXPECT_FALSE(jolt::golang::RaceSupported(os, arch)) << os << "/" << arch;
    }
}

TEST(GO002, PositiveGoDurationsAreTimeParseDurations) {
    for (const char* s : {"10m", "1h30m", "1.5s", "300ms", "2us", ".5s", "+1s"}) EXPECT_TRUE(PositiveGoDuration(s)) << s;
    for (const char* s : {"", "0", "0s", "-1s", "10", "1x", "m", "1.s.", "1d"}) EXPECT_FALSE(PositiveGoDuration(s)) << s;
}

TEST(GO002, TheListJobCreatesOneTestJobPerPackageWithItsFiles) {
    auto f = buildFields();
    f.erase("package");
    f["packages"] = Value::String("./...");
    auto cmd = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.list", f, context()));
    jolt::dsl::DeclaredJob list;
    list.id = "svc.test@x/go.test#1";
    list.kind = "go.list";
    list.inputs = cmd.inputs;
    list.run = cmd.run;
    list.outputs = cmd.outputs;
    list.fields = f;
    auto created = CreatedJobs(list, "package example.com/svc/parse\nfile svc/parse/parse.go\nfile svc/parse/parse_test.go\npackage example.com/svc/store\nfile svc/store/store.go\n");
    ASSERT_EQ(created.index(), 0u) << std::get<1>(created);
    const auto& jobs = std::get<0>(created);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].label, "example.com/svc/parse");
    EXPECT_EQ(jobs[0].job.kind, "go.test");
    EXPECT_EQ(jobs[0].job.id, "svc.test@x/go.test#1.0");
    std::vector<std::string> inputs;
    for (const auto& v : jobs[0].job.inputs) inputs.push_back(v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{"svc/go.mod", "svc/go.sum", "modcache/", "svc/parse/parse.go", "svc/parse/parse_test.go"}));
    EXPECT_TRUE(jobs[0].job.candidates.empty());
    EXPECT_EQ(jobs[0].job.outputs, std::vector<std::string>{"go.test/example.com/svc/parse.report"});
    std::string a;
    for (const auto& v : jobs[0].job.run) a += plain(v) + "\n";
    EXPECT_NE(a.find("\ntest\n"), std::string::npos) << a;
    EXPECT_NE(a.find("--pkg=example.com/svc/parse\n"), std::string::npos) << a;
    EXPECT_NE(a.find("--report="), std::string::npos) << a;
    EXPECT_EQ(a.find("--listing="), std::string::npos) << a;
    EXPECT_EQ(a.find("--depfile="), std::string::npos) << a;
    EXPECT_EQ(CreatedJobs(list, "bogus\n").index(), 1u);
}

TEST(GO002, S02_AFailureNamesThePackagesAndTheirFailedTests) {
    jolt::dsl::DeclaredJob j;
    j.kind = "go.test";
    std::string report = R"(<?xml version="1.0"?>
<testsuites tests="3" failures="2">
  <testsuite name="example.com/svc/parse" tests="2" failures="1">
    <testcase name="TestEscape" classname="example.com/svc/parse" time="0.000">
      <failure message="Failed" type="">bad</failure>
    </testcase>
    <testcase name="TestOther" classname="example.com/svc/parse" time="0.000"/>
  </testsuite>
  <testsuite name="example.com/svc/store" tests="1" failures="1">
    <testcase name="example.com/svc/store" classname="example.com/svc/store" time="0.000">
      <failure message="Failed" type="">build failed</failure>
    </testcase>
  </testsuite>
</testsuites>
)";
    std::string e = Failure(j, 1, report);
    EXPECT_NE(e.find("example.com/svc/parse: TestEscape"), std::string::npos) << e;
    EXPECT_NE(e.find("example.com/svc/store failed"), std::string::npos) << e;
    EXPECT_EQ(e.find("TestOther"), std::string::npos) << e;
    EXPECT_NE(Failure(j, 2, std::nullopt).find("no report"), std::string::npos);
}

TEST(GO001, GoListsPackagesGiveTheDepfilesFiles) {
    std::string json = R"({
	"ImportPath": "example.com/svc",
	"Dir": "/ws/svc",
	"GoFiles": ["main.go"],
	"EmbedFiles": ["static/index.html"],
	"IgnoredGoFiles": ["main_windows.go"],
	"TestGoFiles": ["main_test.go"]
}
{
	"ImportPath": "fmt",
	"Dir": "/goroot/src/fmt",
	"GoFiles": ["print.go"]
}
)";
    auto p = ParseGoList(json, false);
    ASSERT_EQ(p.index(), 0u) << std::get<1>(p);
    const auto& pkgs = std::get<0>(p);
    ASSERT_EQ(pkgs.size(), 2u);
    EXPECT_EQ(pkgs[0].files, (std::vector<std::string>{"/ws/svc/main.go", "/ws/svc/static/index.html", "/ws/svc/main_windows.go"}));
    EXPECT_TRUE(pkgs[0].has_tests);
    EXPECT_EQ(std::get<0>(ParseGoList(json, true))[0].files.size(), 4u);
    EXPECT_EQ(ParseGoList("not json", false).index(), 1u);
    EXPECT_EQ(Depfile("go.d", {"/ws/a b.go", "/ws/c.go"}), "go.d: \\\n  /ws/a\\ b.go \\\n  /ws/c.go\n");
}

// GO-001 rule 7 and GO-002 rule 3: race gives -race and turns cgo on,
// with the C/C++ toolchain's drivers, whatever cgo is.
TEST(GO001, S10_RaceBuildsWithTheRaceDetectorAndCgo) {
    auto f = buildFields();
    f["race"] = Value::Bool(true);
    std::string a = args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context())));
    for (const char* s : {"--cgo=1\n", "--cc=${toolchain.cc}\n", "--cxx=${toolchain.cxx}\n", "-race\n"}) EXPECT_NE(a.find(s), std::string::npos) << s << "\n" << a;
    std::string plainBuild = args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", buildFields(), context())));
    EXPECT_EQ(plainBuild.find("-race\n"), std::string::npos) << plainBuild;
    jolt::dsl::DeclaredJob job;
    job.kind = "go.build";
    job.fields = f;
    EXPECT_TRUE(jolt::golang::UsesCgo(job));
    job.fields["race"] = Value::Bool(false);
    EXPECT_FALSE(jolt::golang::UsesCgo(job));
    // go.test too.
    auto t = buildFields();
    t["race"] = Value::Bool(true);
    std::string ta = args(std::get<jolt::cxx::Command>(jolt::golang::Translate("go.test", t, context())));
    for (const char* s : {"--cgo=1\n", "--cc=${toolchain.cc}\n", "-race\n"}) EXPECT_NE(ta.find(s), std::string::npos) << s << "\n" << ta;
}

// ---- GO-001 rule 9: the go.stdcache and go.depcache jobs

namespace {

// A go.build job as the rule declares it, from its command.
jolt::dsl::DeclaredJob buildJob(jolt::cxx::FieldValues f = buildFields()) {
    auto cmd = std::get<jolt::cxx::Command>(jolt::golang::Translate("go.build", f, context()));
    jolt::dsl::DeclaredJob j;
    j.id = "svc@linux-amd64/go.executable#1";
    j.kind = "go.build";
    j.rule = "go.executable";
    j.fields = f;
    for (auto& a : cmd.run) j.run.push_back(a);
    for (auto& i : cmd.inputs) j.inputs.push_back(i);
    j.outputs = cmd.outputs;
    return j;
}

std::string args(const jolt::dsl::DeclaredJob& j) {
    std::string s;
    for (const auto& a : j.run) s += plain(a) + "\n";
    return s;
}

}  // namespace

TEST(GO001, CacheKeysHoldTheSettingsAndNothingOfTheModule) {
    auto a = buildJob();
    auto key = CacheKey(a);
    ASSERT_TRUE(key);
    // Another module, package and ldflags: the same key.
    auto f = buildFields();
    f["module"] = Value::Path("svc");
    f["package"] = Value::String("./cmd/other");
    f["ldflags"] = Value::List({Value::String("-s")});
    EXPECT_EQ(CacheKey(buildJob(f)), key);
    // Tags, cgo and race change it.
    auto tagged = buildFields();
    tagged["tags"] = Value::List({Value::String("netgo")});
    EXPECT_NE(CacheKey(buildJob(tagged)), key);
    EXPECT_EQ(CacheLabel(buildJob(tagged)), " tags=netgo");
    auto race = buildFields();
    race["race"] = Value::Bool(true);
    EXPECT_NE(CacheKey(buildJob(race)), key);
    EXPECT_EQ(CacheLabel(buildJob(race)), " race");
    EXPECT_EQ(CacheLabel(a), "");
    jolt::dsl::DeclaredJob report;
    report.kind = "go.report";
    EXPECT_FALSE(CacheKey(report));
}

TEST(GO001, TheStdcacheJobBuildsStdWithTheJobsSettings) {
    auto f = buildFields();
    f["tags"] = Value::List({Value::String("netgo")});
    auto s = StdCacheJob("std", buildJob(f));
    EXPECT_EQ(s.kind, "go.stdcache");
    EXPECT_TRUE(RunsGo(s.kind));
    EXPECT_TRUE(IsPrimitive(s.kind));
    std::string a = args(s);
    for (const char* x : {"${go.helper}\nstdcache\n", "--go=${go}\n", "--goos=linux\n", "--goarch=amd64\n", "--cgo=0\n", "--tags=netgo\n", "--vet\n--out=${out}/gocache\n--\n-trimpath\n"}) {
        EXPECT_NE(a.find(x), std::string::npos) << x << "\n" << a;
    }
    // Nothing of the module: no inputs, no module, no package, no ldflags.
    EXPECT_TRUE(s.inputs.empty());
    for (const char* x : {"--module=", "--modcache=", "--pkg=", "-buildvcs", "-o\n"}) EXPECT_EQ(a.find(x), std::string::npos) << x << "\n" << a;
    EXPECT_EQ(s.outputs, std::vector<std::string>{"gocache/"});
}

TEST(GO001, TheDepcacheJobStartsFromTheStdcacheAndReadsTheModuleCache) {
    auto d = DepCacheJob("dep", buildJob(), "std");
    ASSERT_TRUE(d);
    EXPECT_EQ(d->kind, "go.depcache");
    std::vector<std::string> inputs;
    for (const auto& v : d->inputs) inputs.push_back(v.producer + ":" + v.text);
    EXPECT_EQ(inputs, (std::vector<std::string>{":svc/go.mod", ":svc/go.sum", "svc@linux-amd64/go.executable#0:modcache/", "std:gocache/"}));
    std::string a = args(*d);
    for (const char* x : {"depcache\n", "--module=svc\n", "--modcache=modcache/\n", "--cache=gocache/\n--vet\n--out=${out}/gocache\n"}) {
        EXPECT_NE(a.find(x), std::string::npos) << x << "\n" << a;
    }
    EXPECT_EQ(a.find("--pkg="), std::string::npos) << a;
    // None without go.sum.
    auto noSum = buildJob();
    noSum.inputs = {};
    noSum.inputs.push_back(Value::Path("svc/go.mod"));
    EXPECT_FALSE(DepCacheJob("dep", noSum, "std"));
}

TEST(GO001, OnlyAGoSumWithAModuleZipHasDependencyModules) {
    EXPECT_FALSE(HasDependencyModules(""));
    EXPECT_FALSE(HasDependencyModules("example.com/a v1.0.0/go.mod h1:rcTgdhGf2dvXrNywJG0jkV+0342RC7PiKN0YX33Ej6Y=\n"));
    EXPECT_TRUE(HasDependencyModules("example.com/a v1.0.0 h1:Cyzl74wJDK4aATZ9tluRCV2ZXyC/qhACOz5SB42oGQc=\n"
                                     "example.com/a v1.0.0/go.mod h1:rcTgdhGf2dvXrNywJG0jkV+0342RC7PiKN0YX33Ej6Y=\n"));
}

TEST(GO001, TheGoJobReadsBothCachesBeforeItsGoFlags) {
    auto j = buildJob();
    WithCaches(j, "std", "dep");
    std::string a = args(j);
    const auto caches = a.find("--cache=gocache/\n--cache=gocache/\n--\n");
    EXPECT_NE(caches, std::string::npos) << a;
    std::vector<std::string> producers;
    for (const auto& v : j.inputs) {
        if (v.text == "gocache/") producers.push_back(v.producer);
    }
    EXPECT_EQ(producers, (std::vector<std::string>{"std", "dep"}));
    // Without a go.depcache job, the go.stdcache job's alone.
    auto k = buildJob();
    WithCaches(k, "std", "");
    EXPECT_NE(args(k).find("--cache=gocache/\n--\n"), std::string::npos) << args(k);
    EXPECT_EQ(args(k).find("--cache=gocache/\n--cache="), std::string::npos);
}

TEST(GO001, TheStdcacheJobAsksForTheMachinesCpusAndBuildsWithThoseItGets) {
    auto s = StdCacheJob("std", buildJob(), 16);
    EXPECT_EQ(s.resources.cpus, 16);
    EXPECT_NE(args(s).find("-trimpath\n-p\n${cpus}\n"), std::string::npos) << args(s);
    EXPECT_EQ(StdCacheJob("std", buildJob(), 0).resources.cpus, 1);
    // The depcache keeps one CPU.
    EXPECT_EQ(DepCacheJob("dep", buildJob(), "std")->resources.cpus, 1);
}

// The go.stdcache and go.depcache jobs also run go test's vet of the
// packages another module can import, through a generated package that
// imports them (GO-001 rule 9).
TEST(GO001, TheCacheJobsVetThePackagesAnotherModuleCanImport) {
    EXPECT_EQ(ParseListedNames("fmt fmt\nnet/http http\r\n\nbroken\nexample.com/a/cmd/a main\n"),
              (std::vector<ListedName>{{"fmt", "fmt"}, {"net/http", "http"}, {"example.com/a/cmd/a", "main"}}));
    for (const char* p : {"fmt", "net/http", "unsafe", "example.com/a", "example.com/a/internals", "example.com/vendored"}) {
        EXPECT_TRUE(Importable(p, "x")) << p;
    }
    for (const char* p : {"internal/abi", "crypto/internal/fips140", "vendor/golang.org/x/net/dns/dnsmessage", "example.com/a/internal",
                          "example.com/a/internal/b", "example.com/a/vendor/b", ""}) {
        EXPECT_FALSE(Importable(p, "x")) << p;
    }
    // A command can't be imported.
    EXPECT_FALSE(Importable("example.com/a/cmd/a", "main"));
    EXPECT_EQ(VetImports("joltvet", {"fmt", "example.com/a"}),
              "// Generated by Jolt: go test's vet of the packages it imports (GO-001 rule 9).\n\npackage joltvet\n\nimport (\n"
              "\t_ \"fmt\"\n\t_ \"example.com/a\"\n)\n");
    EXPECT_EQ(VetImports("joltvet", {}), "// Generated by Jolt: go test's vet of the packages it imports (GO-001 rule 9).\n\npackage joltvet\n");
}

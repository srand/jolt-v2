// End-to-end tests of optional values (DSL-033): a param or a let of an
// optional type T? may hold the literal none, which declares no job where
// a rule tests it, clears what a preset gave, and is a value of its own in
// task instances, fingerprints and jolt inspect.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

// The Background of DSL-033.feature: rule gen copies its header, if it has
// one, to x.txt (with the test program, host jolttest, for cp).
const char* genRules = R"(host jolttest

rule gen {
  param header: path? = none
  use host.jolttest
  for each h in header != none ? [header] : [] {
    job {
      inputs  = [h]
      outputs = ["x.txt"]
      run     = ["${host.jolttest}", "__jolt-test", "copy", h, "${out}/x.txt"]
    }
  }
  export doc {
    files = outputs(".txt")
  }
}
)";

class OptionalTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "optional-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace());
        write("rules/gen.rules", genRules);
        write("t/h.txt", "the header\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    static std::string workspace(const std::string& extra = "") {
        return "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n" +
               extra;
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    std::string printed;  // by the last session
    SessionResult session(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.print = [this](const std::string& s) { printed += s; };
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    InspectResult inspect(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        return InspectTask(o, request, InspectLevel::debug);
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
    static std::string errors(const InspectResult& r) { return ::testing::PrintToString(r.errors); }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
    // Expects a failure whose errors name each of what.
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0) << errors(r);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
};

#define NEED_SANDBOX()                                                              \
    do {                                                                            \
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;          \
        jolt::testing::HelperOnPath();                                              \
    } while (0)

}  // namespace

TEST_F(OptionalTest, DSL033_S01_AnOptionalParamAtItsDefaultNoneDeclaresNoJob) {
    write("t/jolt.build", "task t {\n  use rule.gen\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(i) << ::testing::PrintToString(names(r));
    EXPECT_TRUE(i->jobs.empty());
}

TEST_F(OptionalTest, DSL033_S02_AnOptionalParamWithAValueIsUsedAsThatValue) {
    NEED_SANDBOX();
    write("t/jolt.build", "task t {\n  use rule.gen\n  gen.header = \"h.txt\"\n}\n");
    auto r = session({"t"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(i);
    ASSERT_EQ(i->jobs.size(), 1u);
    EXPECT_EQ(i->jobs[0].inputs.Vector(), (std::vector<Value>{Value::Path("t/h.txt")}));
    EXPECT_NE(printed.find("succeeded t@linux-amd64-gcc job x.txt"), std::string::npos) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/doc/x.txt")), "the header\n");
}

TEST_F(OptionalTest, DSL033_S03_AssigningNoneClearsAValueAPresetGave) {
    write("t/jolt.build", "preset with_header {\n  gen.header = \"h.txt\"\n}\n\ntask t {\n  use preset.with_header\n  use rule.gen\n  gen.header = none\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(i);
    EXPECT_TRUE(i->jobs.empty());
    // Without the assignment, the preset's value declares the job.
    write("t/jolt.build", "preset with_header {\n  gen.header = \"h.txt\"\n}\n\ntask t {\n  use preset.with_header\n  use rule.gen\n}\n");
    auto with = evaluate({"t"});
    ASSERT_EQ(with.exit_code, 0) << errors(with);
    ASSERT_TRUE(instance(with, "t@linux-amd64-gcc"));
    EXPECT_EQ(instance(with, "t@linux-amd64-gcc")->jobs.size(), 1u);
}

TEST_F(OptionalTest, DSL033_S04_NoneForATypeThatIsntOptionalIsATypeError) {
    write("t/jolt.build", "task t {\n  use rule.cxx.library\n  cxx.sources = []\n  cxx.name    = none\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"t/jolt.build:4:", "expected string, found none"});
}

TEST_F(OptionalTest, DSL033_S05_UsingAValueThatIsNoneInAStringIsAnError) {
    write("rules/echo.rules", "rule echo {\n  param header: path? = none\n  job {\n    outputs = [\"e.txt\"]\n    run     = [\"echo\", \"${header}\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.echo\n}\n");
    auto r = evaluate({"t"});
    // At the expression inside ${...}: line 5, column 27.
    failsNaming(r, {"rules/echo.rules:5:27:", "the value of ${header} is none"});
}

TEST_F(OptionalTest, DSL033_S06_CoalesceGivesAFallbackForNone) {
    write("rules/echo.rules", "rule echo {\n  param text: string\n  job {\n    outputs = [\"e.txt\"]\n    run     = [\"echo\", text]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  param suffix: string? = none\n  use rule.echo\n  let name: string = suffix ?? \"default\"\n  echo.text = name\n}\n");
    auto r = inspect("t");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    bool found = false;
    for (const auto& rp : r.inspection->rule_params) {
        for (const auto& p : rp.params) {
            if (p.name.ends_with("text")) {
                found = true;
                EXPECT_EQ(p.value, Value::String("default"));
            }
        }
    }
    EXPECT_TRUE(found);
}

TEST_F(OptionalTest, DSL033_S07_AnOptionalTypeInsideAListIsAnError) {
    write("rules/files.rules", "rule files {\n  param files: list<path?> = []\n}\n");
    write("t/jolt.build", "task t {\n  use rule.files\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"rules/files.rules:2:16:", "list<path?>"});
}

TEST_F(OptionalTest, DSL033_S08_NoneIsAReservedWord) {
    write("rules/res.rules", "rule res {\n  let none = 1\n}\n");
    write("t/jolt.build", "task t {\n  use rule.res\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"rules/res.rules:2:", "\"none\" is a reserved word"});
}

TEST_F(OptionalTest, DSL033_NoneIsReservedForParamsLoopVariablesAndDefinitions) {
    struct Case {
        std::string file, text, want;
    };
    for (const auto& c : std::vector<Case>{
             {"t/jolt.build", "task t {\n  param none: int = 1\n}\n", "t/jolt.build:2:"},
             {"rules/r.rules", "rule r {\n  param none: int = 1\n}\n", "rules/r.rules:2:"},
             {"t/jolt.build", "task t {\n  param a.none: int = 1\n}\n", "t/jolt.build:2:"},
             {"rules/r.rules", "rule r {\n  for each none in [1] {\n  }\n}\n", "rules/r.rules:2:"},
             {"t/jolt.build", "task t {\n  x = [for none in []: 1]\n}\n", "t/jolt.build:2:"},
             {"t/jolt.build", "task t.none {\n}\n", "t/jolt.build:1:"},
             {"t/jolt.build", "preset none {\n}\n\ntask t {\n}\n", "t/jolt.build:1:"},
             {"rules/r.rules", "rule a.none {\n}\n", "rules/r.rules:1:"},
         }) {
        SCOPED_TRACE(c.text);
        Remove(Join(ws, "rules/r.rules"));
        write("t/jolt.build", "task t {\n  use rule.gen\n}\n");
        if (c.file == "rules/r.rules") {
            write(c.file, c.text);
            write("t/jolt.build", "task t {\n  use rule.r\n}\n");
        } else {
            write(c.file, c.text);
        }
        auto r = evaluate({"t"});
        failsNaming(r, {c.want, "none"});
        EXPECT_NE(errors(r).find("reserved"), std::string::npos) << errors(r);
    }
    // A configuration too, in jolt.workspace.
    Remove(Join(ws, "rules/r.rules"));
    write("t/jolt.build", "task t {\n  use rule.gen\n}\n");
    write("jolt.workspace", workspace("\nconfig none {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n"));
    auto r = evaluate({"t"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("reserved"), std::string::npos) << errors(r);
}

TEST_F(OptionalTest, DSL033_S09_ABareMetalConfigurationMayWriteOsNone) {
    const std::string cfg = "\nconfig mcu {\n  os        = none\n  arch      = \"armv7em\"\n  toolchain = \"gcc\"\n  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n  }\n}\n"
                            "\nconfig mcu2 {\n  os        = \"none\"\n  arch      = \"armv7em\"\n  toolchain = \"gcc\"\n  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n  }\n}\n";
    write("jolt.workspace", workspace(cfg));
    write("t/jolt.build", "task fw {\n  use rule.gen\n  gen.header = config.os == \"none\" ? \"h.txt\" : none\n}\n");
    auto a = inspect("fw@mcu");
    auto b = inspect("fw@mcu2");
    ASSERT_EQ(a.exit_code, 0) << errors(a);
    ASSERT_EQ(b.exit_code, 0) << errors(b);
    ASSERT_TRUE(a.inspection && b.inspection);
    ASSERT_EQ(a.inspection->jobs.size(), 1u);
    ASSERT_EQ(b.inspection->jobs.size(), 1u);
    for (const auto* in : {&*a.inspection, &*b.inspection}) {
        ASSERT_TRUE(in->jobs[0].influences);
        EXPECT_EQ(in->jobs[0].influences->target_os, "none");
        auto os = std::find_if(in->config_reads.begin(), in->config_reads.end(), [](const auto& kv) { return kv.first == "os"; });
        ASSERT_NE(os, in->config_reads.end());
        EXPECT_EQ(os->second, Value::String("none"));
    }
    ASSERT_TRUE(a.inspection->jobs[0].fingerprint);
    EXPECT_EQ(a.inspection->jobs[0].fingerprint, b.inspection->jobs[0].fingerprint);
}

TEST_F(OptionalTest, DSL033_S10_NoneOnTheCommandLineBindsNoneToAnOptionalParam) {
    write("t/jolt.build", "task app {\n  param pch: path? = \"h.txt\"\n  use rule.gen\n  gen.header = pch\n}\n");
    auto r = evaluate({"app:pch=none"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "app:pch=none@linux-amd64-gcc");
    ASSERT_TRUE(i) << ::testing::PrintToString(names(r));
    EXPECT_TRUE(i->jobs.empty());
    // At its default, the job that uses it.
    auto d = evaluate({"app"});
    ASSERT_EQ(d.exit_code, 0) << errors(d);
    ASSERT_TRUE(instance(d, "app@linux-amd64-gcc"));
    EXPECT_EQ(instance(d, "app@linux-amd64-gcc")->jobs.size(), 1u);
    // -d binds it the same way.
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    o.requests = {"app"};
    o.run_jobs = false;
    o.defaults = {{"-d app:pch=none", "app:pch=none"}};
    auto viaD = RunSession(o);
    ASSERT_EQ(viaD.exit_code, 0) << errors(viaD);
    ASSERT_TRUE(instance(viaD, "app:pch=none@linux-amd64-gcc")) << ::testing::PrintToString(names(viaD));
}

// An unquoted none for a param whose type isn't optional is a usage error,
// except for a string param, which it is the string none for; a quoted
// none is always the string (DSL-033 rule 7).
TEST_F(OptionalTest, DSL033_UnquotedNoneNeedsAnOptionalTypeOrIsTheStringNone) {
    write("t/jolt.build", "task t {\n  param n: int = 1\n  param s: string = \"x\"\n  param o: string? = \"y\"\n}\n");
    auto bad = evaluate({"t:n=none"});
    EXPECT_EQ(bad.exit_code, 2) << errors(bad);
    EXPECT_NE(errors(bad).find("the parameter \"n\" of \"t\" is a int, and none needs an optional type"), std::string::npos) << errors(bad);
    auto s = evaluate({"t:s=none"});
    ASSERT_EQ(s.exit_code, 0) << errors(s);
    EXPECT_TRUE(instance(s, "t:s='none'@linux-amd64-gcc")) << ::testing::PrintToString(names(s));
    // The quoted string none and the literal none are two task instances.
    auto both = evaluate({"t:o=none", "t:o='none'"});
    ASSERT_EQ(both.exit_code, 0) << errors(both);
    EXPECT_TRUE(instance(both, "t:o=none@linux-amd64-gcc")) << ::testing::PrintToString(names(both));
    EXPECT_TRUE(instance(both, "t:o='none'@linux-amd64-gcc")) << ::testing::PrintToString(names(both));
    // The instance whose optional param is none by default and the one a
    // request binds to none are one task instance.
    write("t/jolt.build", "task t {\n  param o: string? = none\n}\n");
    auto one = evaluate({"t", "t:o=none"});
    ASSERT_EQ(one.exit_code, 0) << errors(one);
    EXPECT_EQ(names(one), std::vector<std::string>{"t@linux-amd64-gcc"});
}

TEST_F(OptionalTest, DSL033_S11_NoneAndTheEmptyStringAreDifferentTaskInstances) {
    NEED_SANDBOX();
    write("t/jolt.build", "task t {\n  param suffix: string? = none\n  use rule.gen\n  gen.header = \"h.txt\"\n}\n");
    auto first = session({"t"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    EXPECT_NE(printed.find("succeeded t@linux-amd64-gcc job x.txt"), std::string::npos) << printed;
    auto second = session({"t:suffix=''"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    ASSERT_EQ(second.instances.size(), 1u);
    EXPECT_NE(second.instances[0].name, "t@linux-amd64-gcc");
    // Its job ran: not found in the cache.
    EXPECT_NE(printed.find("succeeded " + second.instances[0].name + " job x.txt"), std::string::npos) << printed;
    ASSERT_TRUE(instance(first, "t@linux-amd64-gcc"));
    EXPECT_NE(instance(first, "t@linux-amd64-gcc")->fingerprints, second.instances[0].fingerprints);
}

TEST_F(OptionalTest, DSL033_S12_JoltInspectJsonShowsNoneAsNull) {
    write("t/jolt.build", "task t {\n  use rule.gen\n}\n");
    auto [code, out] = cli({"inspect", "--json", "t"});
    ASSERT_EQ(code, 0) << out;
    EXPECT_NE(out.find("header\",\"value\":null"), std::string::npos) << out;
    // And as none in text.
    auto [tcode, text] = cli({"inspect", "t"});
    ASSERT_EQ(tcode, 0) << text;
    EXPECT_NE(text.find("header = none"), std::string::npos) << text;
}

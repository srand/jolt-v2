// End-to-end tests of locals (DSL-029): let name[: type] = expr names a
// value inside a block, which rules don't see and derived tasks don't
// inherit.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

// The Background of DSL-029.feature.
const char* ppRules = R"(rule pp.gen {
  param inputs: list<path>
  param level: string = "1"
  for each i in inputs {
    job {
      inputs  = [i]
      outputs = ["${i.stem}.cpp"]
      run     = ["pp", "-l", level, i]
    }
  }
}
)";

class LetTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "let-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace());
        write("rules/pp.rules", ppRules);
        write("app/main.cpp", "int main() { return 0; }\n");
        write("cli/main.cpp", "int main() { return 0; }\n");
        write("gen/a.in", "a\n");
        write("gen/b.in", "b\n");
        write("zlib/jolt.build", "task zlib {\n}\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    static std::string workspace(const std::string& extra = "") {
        return "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n" +
               extra + "}\n";
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult evaluate(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.print = [](const std::string&) {};
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const jolt::dsl::DeclaredJob* compile(const SessionResult& r, const std::string& instance, const std::string& source) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind != "cxx.compile") continue;
                auto src = j.fields.find("source");
                if (src != j.fields.end() && src->second.text.ends_with(source)) return &j;
            }
        }
        return nullptr;
    }
    static std::vector<std::string> defines(const SessionResult& r, const std::string& instance, const std::string& source) {
        std::vector<std::string> out;
        auto* j = compile(r, instance, source);
        if (!j) return {"(no compile)"};
        for (const auto& d : j->fields.at("defines").items) out.push_back(d.Plain());
        return out;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> ruleJobs(const SessionResult& r, const std::string& instance, const std::string& rule) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.rule == rule) out.push_back(&j);
            }
        }
        return out;
    }
    // Expects a failure before any job runs whose errors name each of what.
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0) << errors(r);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
    // The app task: its use line, then the lines given.
    void app(const std::string& lines) { write("app/jolt.build", "task app {\n  use rule.cxx.executable\n" + lines + "}\n"); }
};

const char* cliBuild = R"(task jolt.cli {
  use rule.cxx.executable
  let v = "2"
  cxx.sources = ["main.cpp"]
  cxx.defines = ["V=${v}"]
}

task jolt.cli.debug : jolt.cli {
  cxx.optimize = off
}
)";

}  // namespace

TEST_F(LetTest, DSL029_S01_ALocalNamesAValueUsedInSeveralPlaces) {
    app("  let version = \"1.2.3\"\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"VERSION=${version}\", \"SOVERSION=${version}\"]\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(r, "app@linux-amd64-gcc", "app/main.cpp"), (std::vector<std::string>{"VERSION=1.2.3", "SOVERSION=1.2.3"}));
}

TEST_F(LetTest, DSL029_S02_ADeclaredTypeConvertsTheValue) {
    app("  let gen: path = \"build/gen\"\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"GEN_DIR=${gen.name}\"]\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(r, "app@linux-amd64-gcc", "app/main.cpp"), std::vector<std::string>{"GEN_DIR=gen"});
}

TEST_F(LetTest, DSL029_S03_AValueThatDoesntConvertToTheDeclaredTypeIsAnError) {
    app("  let level: int = \"3\"\n  cxx.sources = [\"main.cpp\"]\n");
    failsNaming(evaluate({"app"}), {"app/jolt.build:3:", "int", "string"});
}

TEST_F(LetTest, DSL029_S04_ALocalCantBeChanged) {
    app("  let defs = [\"A\"]\n  cxx.sources = [\"main.cpp\"]\n  defs       += [\"B\"]\n");
    failsNaming(evaluate({"app"}), {"\"defs\"", "app/jolt.build:5:", "line 3", "can't be changed"});
}

TEST_F(LetTest, DSL029_S05_ASecondLetOfTheSameNameInOneBlockIsAnError) {
    app("  let v = \"1\"\n  let v = \"2\"\n  cxx.sources = [\"main.cpp\"]\n");
    failsNaming(evaluate({"app"}), {"\"v\"", "app/jolt.build:4:", "line 3"});
}

TEST_F(LetTest, DSL029_S06_ReadingALocalBeforeItsLetIsAnError) {
    app("  cxx.defines = [\"V=${v}\"]\n  let v = \"1\"\n  cxx.sources = [\"main.cpp\"]\n");
    failsNaming(evaluate({"app"}), {"\"v\"", "app/jolt.build:3:", "line 4"});
}

// A let that can't be evaluated fails with its expression's own error
// (rule 2), also when what reads the local is requires, which is found
// before the task's rules run: the read comes after the let, so it isn't a
// read before its let (rule 4).
TEST_F(LetTest, DSL029_RequiresReadingALocalWhoseLetFailedReportsTheLetsError) {
    write("app/jolt.build", "task app {\n  let libs = syslib.nosuchlib.libs\n  requires = [zlib] + libs\n}\n");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:2:"), std::string::npos) << e;  // where the let is
    EXPECT_NE(e.find("nosuchlib"), std::string::npos) << e;
    EXPECT_NE(e.find("the local \"libs\" is read on app/jolt.build line 3 for the task's requires, which are found before its rules run"), std::string::npos)
        << e;
    EXPECT_EQ(e.find("before its let"), std::string::npos) << e;
}

// A read by requires that does come before the let is that error still.
TEST_F(LetTest, DSL029_RequiresReadingALocalBeforeItsLetIsAnError) {
    write("app/jolt.build", "task app {\n  requires = [zlib] + libs\n  let libs = syslib.nosuchlib.libs\n}\n");
    failsNaming(evaluate({"app"}), {"\"libs\"", "before its let", "app/jolt.build:2:", "line 3"});
}

TEST_F(LetTest, DSL029_S07_ALocalIsntVisibleOutsideItsBlock) {
    app("  switch config.os {\n    case \"linux\" { let v = \"1\" }\n    default {\n    }\n  }\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"V=${v}\"]\n");
    failsNaming(evaluate({"app@linux-amd64-gcc"}), {"\"v\"", "app/jolt.build:9:"});
}

TEST_F(LetTest, DSL029_S08_AUseBlockReadsALocalOfTheTaskBody) {
    write("gen/jolt.build", "task gen {\n  let level = \"3\"\n  use rule.pp.gen { level = level }\n  pp.inputs = [\"a.in\"]\n}\n");
    auto r = evaluate({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto js = ruleJobs(r, "gen@linux-amd64-gcc", "pp.gen");
    ASSERT_EQ(js.size(), 1u);
    EXPECT_EQ(js[0]->run[2].Plain(), "3");
}

TEST_F(LetTest, DSL029_S09_RulesDontSeeATasksLocals) {
    write("gen/jolt.build", "task gen {\n  let level = \"3\"\n  use rule.pp.gen\n  pp.inputs = [\"a.in\"]\n}\n");
    auto r = evaluate({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto js = ruleJobs(r, "gen@linux-amd64-gcc", "pp.gen");
    ASSERT_EQ(js.size(), 1u);
    EXPECT_EQ(js[0]->run[2].Plain(), "1");
}

TEST_F(LetTest, DSL029_S10_ALocalNamedLikeANameTheTaskCanReadIsAnError) {
    const std::vector<std::pair<std::string, std::string>> examples = {
        {"debug", "param \"debug\""}, {"pp", "result \"pp\""}, {"zlib", "dependency \"zlib\""}, {"cxx", "family \"cxx\""}, {"config", "\"config\""}};
    for (const auto& [name, other] : examples) {
        write("app/jolt.build", "task app {\n  param debug: bool = false\n  requires = [zlib]\n  pp = use rule.pp.gen { inputs = [\"a.in\"] }\n"
                                "  use rule.cxx.executable { sources = [\"main.cpp\"] }\n  let " +
                                    name + " = \"x\"\n}\n");
        write("app/a.in", "a\n");
        SCOPED_TRACE(name);
        failsNaming(evaluate({"app"}), {"\"" + name + "\"", other, "app/jolt.build:6:"});
    }
}

TEST_F(LetTest, DSL029_S11_InheritedStatementsReadTheBaseTasksLocals) {
    write("cli/jolt.build", cliBuild);
    auto r = evaluate({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(r, "jolt.cli.debug@linux-amd64-gcc", "cli/main.cpp"), std::vector<std::string>{"V=2"});
}

TEST_F(LetTest, DSL029_S12_ADerivedTasksOwnBodyDoesntSeeTheBaseTasksLocals) {
    std::string text = cliBuild;
    text.replace(text.find("  cxx.optimize = off\n"), 21, "  cxx.defines += [\"W=${v}\"]\n  cxx.optimize = off\n");
    write("cli/jolt.build", text);
    failsNaming(evaluate({"jolt.cli.debug"}), {"\"v\"", "cli/jolt.build:9:"});
}

TEST_F(LetTest, DSL029_S13_ARuleNamesAValueWithALocalInAForEachBody) {
    write("rules/pp.rules", R"(rule pp.gen {
  param inputs: list<path>
  param level: string = "1"
  for each i in inputs {
    let out = "${i.stem}.cpp"
    job {
      inputs  = [i]
      outputs = [out]
      run     = ["pp", "-l", level, i]
    }
  }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.pp.gen\n  pp.inputs = [\"a.in\", \"b.in\"]\n}\n");
    auto r = evaluate({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::vector<std::string> outs;
    for (const auto* j : ruleJobs(r, "gen@linux-amd64-gcc", "pp.gen")) outs.insert(outs.end(), j->outputs.begin(), j->outputs.end());
    EXPECT_EQ(outs, (std::vector<std::string>{"a.cpp", "b.cpp"}));
}

TEST_F(LetTest, DSL029_S14_AValueWrittenThroughALocalKeepsItsFingerprint) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    auto fingerprint = [&] {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, "app", InspectLevel::debug);
        EXPECT_TRUE(r.inspection) << (r.errors.empty() ? "" : r.errors[0]);
        if (!r.inspection || r.inspection->jobs.empty()) return std::string();
        const auto& j = r.inspection->jobs[0];
        return j.fingerprint.value_or(j.base.value_or(""));
    };
    app("  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"V=1\"]\n");
    auto before = fingerprint();
    ASSERT_FALSE(before.empty());
    app("  let v = \"1\"\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"V=${v}\"]\n");
    EXPECT_EQ(fingerprint(), before);
}

TEST_F(LetTest, DSL029_S16_ALetInABlockOfJoltWorkspaceIsAnError) {
    write("jolt.workspace", workspace("  let os_name = \"linux\"\n"));
    app("  cxx.sources = [\"main.cpp\"]\n");
    auto r = evaluate({"app"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.workspace:10:"), std::string::npos) << errors(r);
}

TEST_F(LetTest, DSL029_S17_ALetInANestedBlockCantHideALocalOfItsEnclosingBlock) {
    app("  let v = \"1\"\n  cxx.sources = [\"main.cpp\"]\n  file \"main.cpp\" {\n    let v = \"2\"\n    cxx.defines += [\"V=${v}\"]\n  }\n");
    failsNaming(evaluate({"app"}), {"\"v\"", "app/jolt.build:6:", "line 3"});
}

TEST_F(LetTest, DSL029_S18_AComprehensionsVariableCantHideALocal) {
    app("  let d = \"X\"\n  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [for d in [\"A\", \"B\"]: \"${d}=1\"]\n");
    failsNaming(evaluate({"app"}), {"\"d\"", "app/jolt.build:5:", "line 3"});
}

namespace {

const char* libClass = R"(class lib {
  param sources: list<path>
  let d = "CLASS"

  task ${name} {
    use rule.cxx.library
    cxx.sources = sources
    cxx.defines = [d, "N=${name}"]
  }
}
)";

}  // namespace

TEST_F(LetTest, DSL029_AComponentAndAClassNameValuesWithLet) {
    write("rules/lib.classes", libClass);
    write("net/jolt.build", "component net {\n  use class.lib\n  let src = \"a.cpp\"\n  sources = [src]\n\n  task net {\n    cxx.defines += [src]\n  }\n}\n");
    write("net/a.cpp", "int a() { return 0; }\n");
    auto r = evaluate({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(r, "net@linux-amd64-gcc", "net/a.cpp"), (std::vector<std::string>{"CLASS", "N=net", "a.cpp"}));
}

TEST_F(LetTest, DSL029_AClassDoesntSeeTheComponentsLocals) {
    std::string cls = libClass;
    cls.replace(cls.find("[d, "), 4, "[src, ");
    write("rules/lib.classes", cls);
    write("net/jolt.build", "component net {\n  use class.lib\n  let src = \"a.cpp\"\n  sources = [src]\n}\n");
    write("net/a.cpp", "int a() { return 0; }\n");
    auto r = evaluate({"net"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"src\""), std::string::npos) << errors(r);
}

TEST_F(LetTest, DSL029_AComponentsLocalNamedLikeAClassParamIsAnError) {
    write("rules/lib.classes", libClass);
    write("net/jolt.build", "component net {\n  use class.lib\n  let sources = [\"a.cpp\"]\n}\n");
    auto r = evaluate({"net"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("net/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the param \"sources\""), std::string::npos) << errors(r);
}

TEST_F(LetTest, DSL029_AComponentValueReadingALocalBeforeItsLetIsAnError) {
    write("rules/lib.classes", libClass);
    write("net/jolt.build", "component net {\n  use class.lib\n  sources = [src]\n  let src = \"a.cpp\"\n}\n");
    auto r = evaluate({"net"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("net/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("line 4"), std::string::npos) << errors(r);
}

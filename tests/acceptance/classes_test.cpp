// Classes and components (DSL-010), and a component's file blocks (DSL-012).
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <set>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* classes = R"(class cxx_component {
  param sources: list<path>
  param defines: list<string> = []

  task ${name} {
    use rule.cxx.library
    cxx.sources = sources
    cxx.defines = defines
  }

  task ${name}.test {
    use rule.cxx.executable
    requires    = [${name}]
    cxx.sources = sources
  }
}

class clang_tidy {
  param sources: list<path>
  param defines: list<string> = []

  task ${name}.tidy {
    use rule.tidy
    tidy.sources = sources
    tidy.defines = defines
  }
}
)";

// It reads the sources and defines a C/C++ library gets, as clang-tidy
// would, in its own family, tidy (DSL-008).
const char* tidyRule = R"(rule tidy {
  param sources: list<path>
  param defines: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)";

const char* netBuild = R"(component net {
  use class.cxx_component
  use class.clang_tidy { defines += ["TIDY"] }
  sources = glob("src/*.cpp")
  defines = ["NET_STATIC"]
}
)";

class ClassesTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "classes-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("rules/cxx.classes", classes);
        write("rules/tidy.rules", tidyRule);
        write("net/jolt.build", netBuild);
        write("net/src/a.cpp", "int a() { return 0; }\n");
        write("net/src/fast_path.cpp", "int f() { return 0; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = Join(Dir(ws), "cache");
        o.run_jobs = false;  // evaluation only
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    // Each job of the instance: its kind and arguments.
    static std::vector<std::string> jobs(const SessionResult& r, const std::string& name) {
        std::vector<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return {"(no instance " + name + ")"};
        for (const auto& j : i->jobs) {
            std::string s = j.kind;
            for (const auto& a : j.run) s += " " + a.String();
            out.push_back(s);
        }
        return out;
    }
    // The source of each job of the instance.
    static std::set<std::string> sources(const SessionResult& r, const std::string& name) {
        std::set<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (!j.inputs.empty() && j.inputs[0].text.ends_with(".cpp")) out.insert(j.inputs[0].text);
        }
        return out;
    }
    static std::string jobFor(const SessionResult& r, const std::string& name, const std::string& source) {
        for (const auto& j : jobs(r, name)) {
            if (j.find(source) != std::string::npos) return j;
        }
        return "(no job for " + source + ")";
    }
};

const std::vector<std::string> generated = {"net", "net.test", "net.tidy"};

}  // namespace

TEST_F(ClassesTest, DSL010_S01_AComponentStampsOutTheTasksOfItsClasses) {
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& t : generated) EXPECT_NE(instance(r, t + "@linux-amd64-gcc"), nullptr) << t;
    // ${name} in requires names the generated task.
    EXPECT_EQ(instance(r, "net.test@linux-amd64-gcc")->deps, std::vector<std::string>{"net@linux-amd64-gcc"});
}

TEST_F(ClassesTest, DSL010_S02_SharedValuesReachEveryClass) {
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(sources(r, "net@linux-amd64-gcc"), (std::set<std::string>{"net/src/a.cpp", "net/src/fast_path.cpp"}));
    EXPECT_EQ(sources(r, "net@linux-amd64-gcc"), sources(r, "net.tidy@linux-amd64-gcc"));
}

TEST_F(ClassesTest, DSL010_S03_AUseBlockAppliesToItsClassOnly) {
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string tidy = jobFor(r, "net.tidy@linux-amd64-gcc", "a.cpp");
    EXPECT_NE(tidy.find("\"NET_STATIC\" \"TIDY\""), std::string::npos) << tidy;
    std::string compile = jobFor(r, "net@linux-amd64-gcc", "a.cpp");
    EXPECT_NE(compile.find("\"-DNET_STATIC\""), std::string::npos) << compile;
    EXPECT_EQ(compile.find("TIDY"), std::string::npos) << compile;
}

TEST_F(ClassesTest, DSL010_S04_AGeneratedTaskCanBeExtended) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "\n  task net.test { env += [\"NET_TEST_PORT\"] }\n");
    write("net/jolt.build", text);
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(instance(r, "net.test@linux-amd64-gcc")->env, std::vector<std::string>{"NET_TEST_PORT"});
    EXPECT_TRUE(instance(r, "net@linux-amd64-gcc")->env.empty());
}

TEST_F(ClassesTest, DSL010_S05_OrderOfClassesDoesntMatter) {
    auto before = run(generated);
    ASSERT_EQ(before.exit_code, 0) << errors(before);
    write("net/jolt.build", R"(component net {
  use class.clang_tidy { defines += ["TIDY"] }
  use class.cxx_component
  sources = glob("src/*.cpp")
  defines = ["NET_STATIC"]
}
)");
    auto after = run(generated);
    ASSERT_EQ(after.exit_code, 0) << errors(after);
    for (const auto& t : generated) EXPECT_EQ(jobs(before, t + "@linux-amd64-gcc"), jobs(after, t + "@linux-amd64-gcc")) << t;
}

TEST_F(ClassesTest, DSL010_S06_AGeneratedNameClashIsAnError) {
    write("misc/jolt.build", "task net.tidy {\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the task \"net.tidy\" is defined twice"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the component \"net\" in net/jolt.build line 1"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("misc/jolt.build line 1"), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_S07_ACycleBetweenClassesIsAnError) {
    write("rules/cycle.classes", "class a {\n  use class.b\n}\n\nclass b {\n  use class.a\n}\n");
    write("cyc/jolt.build", "component cyc {\n  use class.a\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("a cycle between classes: \"a\" -> \"b\" -> \"a\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_AComponentValueNoClassDeclaresIsAnError) {
    write("net/jolt.build", "component net {\n  use class.clang_tidy\n  sources = glob(\"src/*.cpp\")\n  headers = []\n}\n");
    auto r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("no class used by the component \"net\" declares \"headers\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_TwoClassesDeclaringOneParamWithDifferentTypesAreAnError) {
    write("rules/other.classes", "class other {\n  param defines: list<path> = []\n\n  task ${name}.other {\n  }\n}\n");
    write("net/jolt.build", "component net {\n  use class.clang_tidy\n  use class.other\n  sources = glob(\"src/*.cpp\")\n}\n");
    auto r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the classes \"clang_tidy\" and \"other\" both declare \"defines\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_AnUnknownClassIsAnError) {
    write("net/jolt.build", "component net {\n  use class.nosuch\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("there is no class named \"class.nosuch\""), std::string::npos) << errors(r);
}

// The task net.tidy reads cxx.sources and cxx.defines in the use block of
// rule.tidy.run, which is in its own family, tidy, and declares defines
// per_file, so the component's file block reaches it (DSL-012, DSL-008).
TEST_F(ClassesTest, DSL012_S08_AComponentsFileBlockReachesItsGeneratedTasks) {
    std::string text = classes;
    const std::string old = "    use rule.tidy\n    tidy.sources = sources\n    tidy.defines = defines\n";
    text.replace(text.find(old), old.size(),
                 "    use rule.tidy.run {\n      sources = cxx.sources\n      defines = cxx.defines\n    }\n"
                 "    cxx.sources = sources\n    cxx.defines = defines\n");
    write("rules/cxx.classes", text);
    std::string rule = tidyRule;
    rule.replace(0, std::string("rule tidy {").size(), "rule tidy.run {");
    write("rules/tidy.rules", rule);
    std::string build = netBuild;
    build.insert(build.rfind("}"), "\n  file \"src/fast_path.cpp\" { cxx.defines += [\"NET_FAST\"] }\n");
    write("net/jolt.build", build);
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string compile = jobFor(r, "net@linux-amd64-gcc", "fast_path.cpp");
    EXPECT_NE(compile.find("\"-DNET_FAST\""), std::string::npos) << compile;
    std::string tidy = jobFor(r, "net.tidy@linux-amd64-gcc", "fast_path.cpp");
    EXPECT_NE(tidy.find("\"NET_FAST\""), std::string::npos) << tidy;
    EXPECT_NE(tidy.find("\"TIDY\""), std::string::npos) << tidy;
    std::string a = jobFor(r, "net.tidy@linux-amd64-gcc", "a.cpp");
    EXPECT_NE(a.find("\"NET_STATIC\" \"TIDY\""), std::string::npos) << a;
    EXPECT_EQ(a.find("NET_FAST"), std::string::npos) << a;
}

TEST_F(ClassesTest, DSL010_S08_AUseBlocksValuesReachTheClassesItsClassUses) {
    write("rules/wrap.classes", R"(class wrapper {
  param sources: list<path>

  use class.clang_tidy
}
)");
    write("net/jolt.build", R"(component net {
  use class.wrapper { defines += ["NET_API"] }
  sources = glob("src/*.cpp")
}
)");
    auto r = run({"net.tidy"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // defines is declared by clang_tidy, which wrapper uses, not by wrapper.
    EXPECT_NE(jobFor(r, "net.tidy@linux-amd64-gcc", "a.cpp").find("\"NET_API\""), std::string::npos)
        << jobFor(r, "net.tidy@linux-amd64-gcc", "a.cpp");
}

TEST_F(ClassesTest, DSL010_AUseBlockValueNoClassOnTheWayDeclaresIsAnError) {
    write("rules/wrap.classes", R"(class wrapper {
  param sources: list<path>

  use class.clang_tidy
}
)");
    write("net/jolt.build", R"(component net {
  use class.wrapper { flavor = "x" }
  sources = glob("src/*.cpp")
}
)");
    auto r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"flavor\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_S09_AGeneratedTasksOwnParamsCantBeAssigned) {
    write("rules/cxx.classes", std::string(classes).replace(std::string(classes).find("  task ${name} {\n"), 17,
                                                             "  task ${name} {\n    param debug: bool = false\n"));
    write("net/jolt.build", R"(component net {
  use class.cxx_component
  sources = glob("src/*.cpp")

  task net {
    debug = true
  }
}
)");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:6:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"debug\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL012_S09_AComponentsFileBlockThatMatchesNothingIsAnError) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "\n  file \"src/fastpath.cpp\" { cxx.defines += [\"X\"] }\n");
    write("net/jolt.build", text);
    auto r = run(generated);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:7:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"src/fastpath.cpp\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, DSL010_S10_AClassUseHasNoResult) {
    Remove(Join(ws, "net", "jolt.build"));
    write("libs/jolt.build", "component net {\n  x = use class.cxx_component\n  sources = glob(\"src/*.cpp\")\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("libs/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("a class use has no result"), std::string::npos) << errors(r);
}

// Also in a class's body (DSL-010 rule 10).
TEST_F(ClassesTest, DSL010_AClassUseInAClassHasNoResult) {
    write("rules/wrap.classes", "class wrap {\n  param sources: list<path>\n  x = use class.clang_tidy\n}\n");
    write("net/jolt.build", "component net {\n  use class.wrap\n  sources = glob(\"src/*.cpp\")\n}\n");
    auto r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("rules/wrap.classes:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("a class use has no result"), std::string::npos) << errors(r);
}

namespace {

// The class of DSL-010-S11 and S12, as examples/component writes it: in
// rules/, applied by a component in net/.
const char* exampleClasses = R"(class example_component {
  param cxx.sources: list<path> = glob("src/*.cpp")

  task ${name}.library {
    use rule.cxx.library {
      sources = cxx.sources
    }
    export headers {
      incpaths += ["include/"]
    }
  }
}
)";

}  // namespace

TEST_F(ClassesTest, DSL010_S11_AClassGlobIsRelativeToTheComponentRecipe) {
    write("rules/example.classes", exampleClasses);
    write("net/jolt.build", "component net {\n  use class.example_component\n}\n");
    write("net/src/main.cpp", "int main() { return 0; }\n");
    write("rules/src/ignored.cpp", "int ignored() { return 0; }\n");
    auto r = run({"net.library"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto s = sources(r, "net.library@linux-amd64-gcc");
    EXPECT_TRUE(s.contains("net/src/main.cpp")) << ::testing::PrintToString(s);
    EXPECT_FALSE(s.contains("rules/src/ignored.cpp")) << ::testing::PrintToString(s);
}

// The task's own compiles read its exported include paths
// (exports.headers.incpaths in rule.cxx.library), as its dependents do.
TEST_F(ClassesTest, DSL010_S12_AnExportedPathInAClassIsRelativeToTheComponentRecipe) {
    write("rules/example.classes", exampleClasses);
    write("net/jolt.build", "component net {\n  use class.example_component\n}\n");
    write("net/src/main.cpp", "int main() { return 0; }\n");
    auto r = run({"net.library"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "net.library@linux-amd64-gcc");
    ASSERT_NE(i, nullptr);
    bool compiled = false;
    for (const auto& j : i->jobs) {
        if (j.kind != "cxx.compile") continue;
        compiled = true;
        const auto& incpaths = j.fields.at("incpaths");
        EXPECT_NE(std::find(incpaths.items.begin(), incpaths.items.end(), jolt::dsl::Value::Path("net/include")), incpaths.items.end())
            << incpaths.String();
        EXPECT_EQ(incpaths.String().find("rules/include"), std::string::npos) << incpaths.String();
    }
    EXPECT_TRUE(compiled);
}

// inherit belongs in a rule's use block: not in a component's or class's
// body, nor in a class's use block (DSL-010 rule 10, DSL-008).
TEST_F(ClassesTest, DSL010_InheritBelongsInARulesUseBlock) {
    write("net/jolt.build", "component net {\n  use class.clang_tidy\n  inherit none\n  sources = glob(\"src/*.cpp\")\n}\n");
    auto r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"inherit\" belongs in a rule's use block"), std::string::npos) << errors(r);

    write("rules/wrap.classes", "class wrap {\n  param sources: list<path>\n  inherit none\n}\n");
    write("net/jolt.build", "component net {\n  use class.wrap\n  sources = glob(\"src/*.cpp\")\n}\n");
    r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("rules/wrap.classes:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"inherit\" belongs in a rule's use block"), std::string::npos) << errors(r);

    Remove(Join(ws, "rules", "wrap.classes"));
    write("net/jolt.build", "component net {\n  use class.clang_tidy {\n    inherit none\n  }\n  sources = glob(\"src/*.cpp\")\n}\n");
    r = run({"net.tidy"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"inherit\" belongs in a rule's use block"), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, ENGINE011_S01_S02_EveryTaskSortedIncludingGeneratedOnes) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = []\n}\n\ntask app {\n  use rule.cxx.executable\n  cxx.sources = []\n}\n");
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    MkdirAll(Join(ws, ".jolt/out/keep"));
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = Join(Dir(ws), "cache");
    auto r = ListTasks(o);
    ASSERT_EQ(r.exit_code, 0) << [&] {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }();
    EXPECT_EQ(r.tasks, (std::vector<std::string>{"app", "default", "lib", "net", "net.test", "net.tidy"}));
    EXPECT_TRUE(Exists(Join(ws, ".jolt/out/keep"))) << "jolt list changed .jolt";
}

TEST_F(ClassesTest, ENGINE011_S03_ASyntaxErrorIsReported) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = Join(Dir(ws), "cache");
    auto r = ListTasks(o);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(r.tasks.empty());
    ASSERT_FALSE(r.errors.empty());
    EXPECT_NE(r.errors[0].find("lib/jolt.build:"), std::string::npos) << r.errors[0];
}

namespace {

// The Background of DSL-019: rule.cxx.library shares the params of
// rule.cxx.executable, the family cxx (DSL-008).
const char* cliBuild = R"(task jolt.cli {
  use rule.cxx.executable
  requires    = [jolt.lib]
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["JOLT_CLI"]
}

task jolt.cli.debug : jolt.cli {
  cxx.optimize = "none"
}
)";

// A generator of C++ sources from its inputs, which provides them, and a
// rule whose params all have defaults (DSL-019-S10, S11).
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
  provides sources += outputs(".cpp")
}

rule tidy.run {
  param checks: string = "*"
  job {
    outputs = ["tidy.log"]
    run     = ["tidy", checks]
  }
}
)";

}  // namespace

class InheritTest : public ClassesTest {
protected:
    void SetUp() override {
        ClassesTest::SetUp();
        write("cli/jolt.build", cliBuild);
        write("cli/src/main.cpp", "int main() { return 0; }\n");
        write("cli/src/debug_main.cpp", "int main() { return 1; }\n");
        write("lib/jolt.build", "task jolt.lib {\n  use rule.cxx.library\n  cxx.sources = []\n}\n");
        write("rules/pp.rules", ppRules);
    }
    // The source and defines of each compile of the instance.
    static std::vector<std::string> compiles(const SessionResult& r, const std::string& name) {
        std::vector<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return {"(no instance " + name + ")"};
        for (const auto& j : i->jobs) {
            if (j.kind != "cxx.compile") continue;
            std::string s = j.fields.at("source").text;
            for (const auto& d : j.fields.at("defines").items) s += " " + d.Plain();
            out.push_back(s);
        }
        return out;
    }
    static std::string field(const SessionResult& r, const std::string& name, const std::string& f) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + ")";
        for (const auto& j : i->jobs) {
            if (j.kind == "cxx.compile" && j.fields.contains(f)) return j.fields.at(f).Plain();
        }
        return "(no compile)";
    }
    static std::size_t count(const SessionResult& r, const std::string& name, const std::string& kind) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return 0;
        return static_cast<std::size_t>(std::count_if(i->jobs.begin(), i->jobs.end(), [&](const auto& j) { return j.kind == kind; }));
    }
    // The name of the first instance of the task.
    static std::string byTask(const SessionResult& r, const std::string& task) {
        for (const auto& i : r.instances) {
            if (i.task == task) return i.name;
        }
        return "(no instance of " + task + ")";
    }
    // cli/jolt.build with its line n (1-based) replaced.
    void cliLine(int n, const std::string& line) {
        std::string text = cliBuild;
        std::size_t at = 0;
        for (int k = 1; k < n; ++k) at = text.find('\n', at) + 1;
        text.replace(at, text.find('\n', at) - at, line);
        write("cli/jolt.build", text);
    }
    InspectResult inspect(const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = Join(Dir(ws), "cache");
        return InspectTask(o, request, InspectLevel::jobs);
    }
    static std::string errors(const InspectResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    using ClassesTest::errors;
};

TEST_F(InheritTest, DSL019_S01_TheNewTaskGetsTheBaseTasksValuesAndDependencies) {
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, "jolt.cli.debug@linux-amd64-gcc"), (std::vector<std::string>{"cli/src/debug_main.cpp JOLT_CLI", "cli/src/main.cpp JOLT_CLI"}));
    EXPECT_EQ(field(r, "jolt.cli.debug@linux-amd64-gcc", "optimize"), "none");
    EXPECT_EQ(instance(r, "jolt.cli.debug@linux-amd64-gcc")->deps, std::vector<std::string>{"jolt.lib@linux-amd64-gcc"});
}

TEST_F(InheritTest, DSL019_S02_ItGetsTheBaseTasksRules) {
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(count(r, "jolt.cli.debug@linux-amd64-gcc", "cxx.link"), 1u);
}

TEST_F(InheritTest, DSL019_S03_ValuesCanBeReplacedOrExtended) {
    cliLine(9, "  cxx.optimize = \"none\"\n  cxx.defines += [\"DEBUG\"]\n  cxx.sources  = [\"src/main.cpp\"]");
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, "jolt.cli.debug@linux-amd64-gcc"), std::vector<std::string>{"cli/src/main.cpp JOLT_CLI DEBUG"});
}

TEST_F(InheritTest, DSL019_S04_AMissingBaseIsAnError) {
    cliLine(8, "task jolt.cli.debug : jolt.cly {");
    auto r = run({"jolt.cli.debug"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("cli/jolt.build:8:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"jolt.cly\""), std::string::npos) << errors(r);
}

TEST_F(InheritTest, DSL019_S05_ACycleOfInheritingTasksIsAnError) {
    write("cyc/jolt.build", "task a : b {\n  use rule.cxx.library\n}\n\ntask b : a {\n  use rule.cxx.library\n}\n");
    auto r = run({"a"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("a cycle of tasks inheriting from each other: \"a\" -> \"b\" -> \"a\""), std::string::npos) << errors(r);
}

TEST_F(InheritTest, DSL019_S06_AnInheritedPathStaysRelativeToTheBaseTasksRecipe) {
    write("analysis/jolt.build", "task cli.debug : jolt.cli {\n  cxx.optimize = \"none\"\n}\n");
    write("analysis/src/x.cpp", "int x() { return 0; }\n");
    auto r = run({"cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, "cli.debug@linux-amd64-gcc"), (std::vector<std::string>{"cli/src/debug_main.cpp JOLT_CLI", "cli/src/main.cpp JOLT_CLI"}));
}

TEST_F(InheritTest, DSL019_S07_ValuesInsideTheBaseTasksUseBlocksArePassedOn) {
    cliLine(2, "  use rule.cxx.executable { defines += [\"MAIN\"] }");
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const auto cs = compiles(r, "jolt.cli.debug@linux-amd64-gcc");
    ASSERT_EQ(cs.size(), 2u);
    for (const auto& c : cs) EXPECT_TRUE(c.ends_with(" JOLT_CLI MAIN")) << c;
}

TEST_F(InheritTest, DSL019_S08_AUseBlockOfTheNewTaskAmendsTheInheritedOneAndTheRuleRunsOnce) {
    std::string text;
    {
        std::string t = cliBuild;
        t.replace(t.find("  use rule.cxx.executable\n"), 26, "  use rule.cxx.executable { defines += [\"MAIN\"] }\n");
        t.replace(t.find("  cxx.optimize = \"none\"\n"), 24, "  cxx.optimize = \"none\"\n  use rule.cxx.executable { defines += [\"TRACE\"] }\n");
        text = t;
    }
    write("cli/jolt.build", text);
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& c : compiles(r, "jolt.cli.debug@linux-amd64-gcc")) EXPECT_TRUE(c.ends_with(" JOLT_CLI MAIN TRACE")) << c;
    EXPECT_EQ(count(r, "jolt.cli.debug@linux-amd64-gcc", "cxx.link"), 1u);
}

TEST_F(InheritTest, DSL019_S09_EqualsInTheNewTasksUseBlockReplacesTheInheritedBlocksValue) {
    std::string t = cliBuild;
    t.replace(t.find("  use rule.cxx.executable\n"), 26, "  use rule.cxx.executable { sources = [\"src/main.cpp\"] }\n");
    t.replace(t.find("  cxx.optimize = \"none\"\n"), 24, "  cxx.optimize = \"none\"\n  use rule.cxx.executable { sources = [\"src/debug_main.cpp\"] }\n");
    write("cli/jolt.build", t);
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, "jolt.cli.debug@linux-amd64-gcc"), std::vector<std::string>{"cli/src/debug_main.cpp JOLT_CLI"});
}

TEST_F(InheritTest, DSL019_S10_InheritedRulesRunFirstInTheBaseTasksOrderEachOnce) {
    write("gen/jolt.build", R"(task gen.lib {
  use rule.pp.gen
  use rule.cxx.library
  pp.inputs   = ["a.in"]
  cxx.sources = []
}

task gen.lib.tidy : gen.lib {
  use rule.tidy.run
  use rule.pp.gen { inputs += ["b.in"] }
}
)");
    write("gen/a.in", "a\n");
    write("gen/b.in", "b\n");
    auto r = inspect("gen.lib.tidy");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    EXPECT_EQ(r.inspection->rules, (std::vector<std::string>{"pp.gen", "cxx.library", "tidy.run"}));
    std::vector<std::string> inputs;
    for (const auto& rp : r.inspection->rule_params) {
        for (const auto& p : rp.params) {
            if (p.name != "pp.inputs") continue;
            for (const auto& v : p.value.items) inputs.push_back(v.text);
        }
    }
    EXPECT_EQ(inputs, (std::vector<std::string>{"gen/a.in", "gen/b.in"}));
}

namespace {

const char* genBuild = R"(task gen.base {
  g = use rule.pp.gen { inputs = ["a.in"] }
}

task gen.lib : gen.base {
  use rule.cxx.library { sources = g.sources }
}
)";

}  // namespace

TEST_F(InheritTest, DSL019_S11_TheNewTaskReadsAnInheritedResult) {
    write("gen/jolt.build", genBuild);
    write("gen/a.in", "a\n");
    auto r = run({"gen.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "gen.lib@linux-amd64-gcc");
    ASSERT_NE(i, nullptr);
    std::string producer;
    for (const auto& j : i->jobs) {
        if (j.rule == "pp.gen") producer = j.id;
    }
    bool found = false;
    for (const auto& j : i->jobs) {
        if (j.kind != "cxx.compile") continue;
        const auto& src = j.fields.at("source");
        found = found || (src.producer == producer && src.text == "a.cpp");
    }
    EXPECT_TRUE(found) << "the compile of the generated a.cpp";
}

TEST_F(InheritTest, DSL019_S12_AnAssignedUseLineOfAnInheritedRuleIsAnError) {
    write("gen/jolt.build", std::string(genBuild).replace(std::string(genBuild).find("  use rule.cxx.library"), 0,
                                                            "  g2 = use rule.pp.gen { inputs += [\"b.in\"] }\n"));
    auto r = run({"gen.lib"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("gen/jolt.build:6:"), std::string::npos) << e;
    EXPECT_NE(e.find("gen/jolt.build line 2"), std::string::npos) << e;
    EXPECT_NE(e.find("use rule.pp.gen { ... }"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S13_TheBaseTasksExportBlockAppliesBeforeTheNewTasks) {
    write("lib/jolt.build", R"(task jolt.lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  export headers { incpaths = ["include"] }
}

task jolt.lib.gen : jolt.lib {
  export headers { incpaths += ["gen"] }
}
)");
    auto r = inspect("jolt.lib.gen");
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    ASSERT_TRUE(r.inspection);
    std::vector<std::string> inc;
    for (const auto& v : r.inspection->artifacts.at("headers").at("incpaths").items) inc.push_back(v.text);
    EXPECT_EQ(inc, (std::vector<std::string>{"lib/include", "lib/gen"}));
}

TEST_F(InheritTest, DSL019_S14_AmendingARuleThatTheBaseTaskUsesTwiceIsAnError) {
    write("gen/jolt.build", R"(task gen.all {
  use rule.pp.gen { inputs = ["a.in"] }
  use rule.pp.gen { inputs = ["b.in"] }
}

task gen.more : gen.all {
  use rule.pp.gen { inputs += ["c.in"] }
}
)");
    auto r = run({"gen.more"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("gen/jolt.build:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("gen/jolt.build line 2"), std::string::npos) << e;
    EXPECT_NE(e.find("gen/jolt.build line 3"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S15_TwoTasksShareTheirSettingsThroughAnAbstractTask) {
    write("cli/jolt.build", R"(abstract task jolt.cli.common {
  requires    = [jolt.lib]
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["JOLT_CLI"]
}

task jolt.cli : jolt.cli.common {
  use rule.cxx.executable
}

task jolt.cli.objs : jolt.cli.common {
  use rule.cxx.library
}
)");
    auto r = run({"jolt.cli.objs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& c : compiles(r, "jolt.cli.objs@linux-amd64-gcc")) EXPECT_TRUE(c.ends_with(" JOLT_CLI")) << c;
    EXPECT_EQ(count(r, "jolt.cli.objs@linux-amd64-gcc", "cxx.archive"), 1u);
    EXPECT_EQ(count(r, "jolt.cli.objs@linux-amd64-gcc", "cxx.link"), 0u);
}

namespace {

const char* fwBuild = R"(abstract task fw.base {
  param board: string
  use rule.cxx.executable
  cxx.defines = ["BOARD=${board}"]
}

task fw : fw.base {
  cxx.sources = ["main.cpp"]
}
)";

}  // namespace

TEST_F(InheritTest, DSL019_S16_AnAbstractTaskMayLeaveParamsUnboundAndValuesUnset) {
    write("fw/jolt.build", fwBuild);
    write("fw/main.cpp", "int main() { return 0; }\n");
    auto r = run({"fw:board=nrf52"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, byTask(r, "fw")), std::vector<std::string>{"fw/main.cpp BOARD=nrf52"});
    EXPECT_EQ(errors(r).find("fw.base"), std::string::npos) << errors(r);
    // jolt list doesn't list it (ENGINE-011).
    SessionOptions o;
    o.cwd = ws;
    auto l = ListTasks(o);
    ASSERT_EQ(l.exit_code, 0);
    EXPECT_EQ(std::find(l.tasks.begin(), l.tasks.end(), "fw.base"), l.tasks.end());
    EXPECT_NE(std::find(l.tasks.begin(), l.tasks.end(), "fw"), l.tasks.end());
}

TEST_F(InheritTest, DSL019_S17_RequestingAnAbstractTaskIsAnError) {
    write("fw/jolt.build", fwBuild);
    auto r = run({"fw.base:board=nrf52"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"fw.base\""), std::string::npos) << e;
    EXPECT_NE(e.find("is abstract: only tasks derived from it can be built"), std::string::npos) << e;
    // jolt inspect reports it as jolt build does (ENGINE-009).
    auto i = inspect("fw.base:board=nrf52");
    EXPECT_NE(i.exit_code, 0);
    EXPECT_NE(errors(i).find("is abstract"), std::string::npos) << errors(i);
}

TEST_F(InheritTest, DSL019_S18_RequiringAnAbstractTaskIsAnError) {
    write("fw/jolt.build", fwBuild);
    write("app/jolt.build", "task app {\n  use rule.flash\n  requires = [fw.base { board = \"nrf52\" }]\n}\n");
    write("rules/flash.rules", "rule flash {\n  job {\n    outputs = [\"flash.log\"]\n    run     = [\"flash\"]\n  }\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"fw.base\" is abstract"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S18_UsingAnAbstractTaskAsAToolIsAnError) {
    write("fw/jolt.build", fwBuild);
    write("app/jolt.build", "task app {\n  use rule.flash\n}\n");
    write("rules/flash.rules", "rule flash {\n  param x: string = \"\"\n  tool image = task fw.base\n  job {\n    outputs = [\"flash.log\"]\n    run     = [image]\n  }\n}\n");
    auto r = run({"app"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("rules/flash.rules:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"fw.base\" is abstract"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S19_OnlyATaskAtTheTopLevelOfAJoltBuildFileCanBeAbstract) {
    write("rules/lib.classes", "class lib {\n  abstract task ${name}.base {\n  }\n}\n");
    write("net/jolt.build", "component net {\n  use class.lib\n}\n");
    auto r = run({"net"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("rules/lib.classes:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("only a task defined at the top level of a jolt.build file can be abstract"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S20_TheNewTaskGetsTheBaseTasksUseConfigLine) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
}
)");
    cliLine(2, "  use rule.cxx.executable\n  use config.linux-arm64-gcc");
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(instance(r, "jolt.cli.debug@linux-arm64-gcc"), nullptr);
}

TEST_F(InheritTest, DSL019_S21_AUseConfigLineOfTheNewTaskReplacesTheInheritedOne) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
}
)");
    std::string t = cliBuild;
    t.replace(t.find("  use rule.cxx.executable\n"), 26, "  use rule.cxx.executable\n  use config.linux-arm64-gcc\n");
    t.replace(t.find("  cxx.optimize = \"none\"\n"), 24, "  cxx.optimize = \"none\"\n  use config.linux-amd64-gcc\n");
    write("cli/jolt.build", t);
    auto r = run({"jolt.cli.debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(instance(r, "jolt.cli.debug@linux-amd64-gcc"), nullptr);
}

TEST_F(InheritTest, DSL019_S22_AUseLineWithoutABlockForAnInheritedRuleIsAnError) {
    cliLine(9, "  use rule.cxx.executable");
    auto r = run({"jolt.cli.debug"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("cli/jolt.build:9:"), std::string::npos) << e;
    EXPECT_NE(e.find("cli/jolt.build line 2"), std::string::npos) << e;
    EXPECT_NE(e.find("already uses rule.cxx.executable"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_S23_ADerivedTaskGivesAnInheritedParamADefault) {
    write("fw/jolt.build", std::string(fwBuild) + "\ntask fw.nrf : fw.base {\n  param board: string = \"nrf52\"\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("fw/main.cpp", "int main() { return 0; }\n");
    auto r = run({"fw.nrf"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compiles(r, byTask(r, "fw.nrf")), std::vector<std::string>{"fw/main.cpp BOARD=nrf52"});
}

TEST_F(InheritTest, DSL019_S24_DeclaringAnInheritedParamAgainWithAnotherTypeIsAnError) {
    write("fw/jolt.build", std::string(fwBuild) + "\ntask fw.nrf : fw.base {\n  param board: int = 52\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"fw.nrf"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"board\""), std::string::npos) << e;
    EXPECT_NE(e.find("fw/jolt.build:12:"), std::string::npos) << e;
    EXPECT_NE(e.find("fw/jolt.build line 2"), std::string::npos) << e;
}

TEST_F(InheritTest, DSL019_TheNewTaskIsFormattedCanonically) {
    auto r = run({"jolt.cli.debug"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);  // the recipe passes the format check of DSL-017
}

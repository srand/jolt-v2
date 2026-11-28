// Classes and components (DSL-010), and a component's file blocks (DSL-012).
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>

using namespace jolt::engine;
namespace fs = std::filesystem;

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
    cxx.sources = sources
    cxx.defines = defines
  }
}
)";

// It reads the params of the builtin C/C++ rules, as clang-tidy would
// (DSL-008).
const char* tidyRule = R"(rule tidy {
  param cxx.sources: list<path>
  param cxx.defines: list<string> = [] per_file
  for each s in cxx.sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + cxx.defines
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
    fs::path ws;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("classes-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        fs::create_directories(ws);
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
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = ws.parent_path() / "cache";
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

TEST_F(ClassesTest, DSL012_S08_AComponentsFileBlockReachesItsGeneratedTasks) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "\n  file \"src/fast_path.cpp\" { cxx.defines += [\"NET_FAST\"] }\n");
    write("net/jolt.build", text);
    auto r = run(generated);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string compile = jobFor(r, "net@linux-amd64-gcc", "fast_path.cpp");
    EXPECT_NE(compile.find("\"-DNET_FAST\""), std::string::npos) << compile;
    std::string tidy = jobFor(r, "net.tidy@linux-amd64-gcc", "fast_path.cpp");
    EXPECT_NE(tidy.find("\"NET_FAST\""), std::string::npos) << tidy;
    EXPECT_EQ(jobFor(r, "net.tidy@linux-amd64-gcc", "a.cpp").find("NET_FAST"), std::string::npos);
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
    text.insert(text.rfind("}"), "\n  file \"src/fastpath.cpp\" { defines += [\"X\"] }\n");
    write("net/jolt.build", text);
    auto r = run(generated);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:7:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"src/fastpath.cpp\""), std::string::npos) << errors(r);
}

TEST_F(ClassesTest, ENGINE011_S01_S02_EveryTaskSortedIncludingGeneratedOnes) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = []\n}\n\ntask app {\n  use rule.cxx.executable\n  cxx.sources = []\n}\n");
    write("jolt.build", "task default {\n  requires = [app]\n}\n");
    fs::create_directories(ws / ".jolt/out/keep");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = ws.parent_path() / "cache";
    auto r = ListTasks(o);
    ASSERT_EQ(r.exit_code, 0) << [&] {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }();
    EXPECT_EQ(r.tasks, (std::vector<std::string>{"app", "default", "lib", "net", "net.test", "net.tidy"}));
    EXPECT_TRUE(fs::exists(ws / ".jolt/out/keep")) << "jolt list changed .jolt";
}

TEST_F(ClassesTest, ENGINE011_S03_ASyntaxErrorIsReported) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = ws.parent_path() / "cache";
    auto r = ListTasks(o);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_TRUE(r.tasks.empty());
    ASSERT_FALSE(r.errors.empty());
    EXPECT_NE(r.errors[0].find("lib/jolt.build:"), std::string::npos) << r.errors[0];
}

namespace {

// A rule of the cxx family, which shares the params of rule.cxx.executable
// (DSL-008, DSL-019).
const char* checkRule = R"(rule cxx.cppcheck {
  param cxx.sources: list<path>
  param cxx.defines: list<string> = []
  for each s in cxx.sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.check"]
      run     = ["check", s] + cxx.defines
    }
  }
}
)";

const char* cliBuild = R"(task jolt.cli {
  use rule.cxx.executable
  requires    = [jolt.lib]
  cxx.sources = glob("src/*.cpp")
  cxx.defines = ["JOLT_CLI"]
}

task jolt.cli.cppcheck : jolt.cli {
  use rule.cxx.cppcheck
}
)";

}  // namespace

class InheritTest : public ClassesTest {
protected:
    void SetUp() override {
        ClassesTest::SetUp();
        write("rules/check.rules", checkRule);
        write("cli/jolt.build", cliBuild);
        write("cli/src/main.cpp", "int main() { return 0; }\n");
        write("lib/jolt.build", "task jolt.lib {\n  use rule.cxx.library\n  cxx.sources = []\n}\n");
    }
    static std::vector<std::string> checks(const SessionResult& r, const std::string& name) {
        std::vector<std::string> out;
        const InstanceInfo* i = instance(r, name);
        if (!i) return {"(no instance " + name + ")"};
        for (const auto& j : i->jobs) {
            std::string s;
            for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
            out.push_back(s);
        }
        return out;
    }
};

TEST_F(InheritTest, DSL019_S01_TheNewTaskGetsTheBaseTasksValuesAndDependencies) {
    auto r = run({"jolt.cli.cppcheck"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(checks(r, "jolt.cli.cppcheck@linux-amd64-gcc"), std::vector<std::string>{"\"check\" \"${path:cli/src/main.cpp}\" \"JOLT_CLI\""});
    EXPECT_EQ(instance(r, "jolt.cli.cppcheck@linux-amd64-gcc")->deps, std::vector<std::string>{"jolt.lib@linux-amd64-gcc"});
}

TEST_F(InheritTest, DSL019_S02_ItDoesntGetTheBaseTasksRules) {
    auto r = run({"jolt.cli.cppcheck"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& j : instance(r, "jolt.cli.cppcheck@linux-amd64-gcc")->jobs) {
        EXPECT_NE(j.kind, "cxx.link");
        EXPECT_NE(j.kind, "cxx.compile");
    }
}

TEST_F(InheritTest, DSL019_S03_ValuesCanBeReplacedOrExtended) {
    std::string text = cliBuild;
    text.replace(text.find("  use rule.cxx.cppcheck\n"), 24, "  use rule.cxx.cppcheck\n  cxx.defines += [\"CPPCHECK\"]\n  cxx.sources  = [\"src/main.cpp\"]\n");
    write("cli/jolt.build", text);
    write("cli/src/other.cpp", "int other() { return 0; }\n");
    auto r = run({"jolt.cli.cppcheck"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(checks(r, "jolt.cli.cppcheck@linux-amd64-gcc"),
              std::vector<std::string>{"\"check\" \"${path:cli/src/main.cpp}\" \"JOLT_CLI\" \"CPPCHECK\""});
}

TEST_F(InheritTest, DSL019_S04_AMissingBaseIsAnError) {
    std::string text = cliBuild;
    text.replace(text.find(": jolt.cli {"), 12, ": jolt.cly {");
    write("cli/jolt.build", text);
    auto r = run({"jolt.cli.cppcheck"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("cli/jolt.build:8:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"jolt.cly\""), std::string::npos) << errors(r);
}

TEST_F(InheritTest, DSL019_S05_ACycleOfInheritingTasksIsAnError) {
    write("cyc/jolt.build", "task a : b {\n  use rule.cxx.cppcheck\n}\n\ntask b : a {\n  use rule.cxx.cppcheck\n}\n");
    auto r = run({"a"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("a cycle of tasks inheriting from each other: \"a\" -> \"b\" -> \"a\""), std::string::npos) << errors(r);
}

TEST_F(InheritTest, DSL019_S06_AnInheritedPathStaysRelativeToTheBaseTasksRecipe) {
    write("analysis/jolt.build", "task cli.lint : jolt.cli {\n  use rule.cxx.cppcheck\n}\n");
    auto r = run({"cli.lint"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(checks(r, "cli.lint@linux-amd64-gcc"), std::vector<std::string>{"\"check\" \"${path:cli/src/main.cpp}\" \"JOLT_CLI\""});
}

TEST_F(InheritTest, DSL019_TheNewTaskIsFormattedCanonically) {
    auto r = run({"jolt.cli.cppcheck"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);  // the recipe passes the format check of DSL-017
}

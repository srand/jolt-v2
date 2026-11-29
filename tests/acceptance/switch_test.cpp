// End-to-end tests of switch statements (DSL-013), through the build
// session on real workspaces.
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const char* workspace = R"(workspace {
  default_config = linux
  rules          = "build/rules"
}
config linux {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config macos {
  os        = "macos"
  arch      = "arm64"
  toolchain = "clang"
}
config windows {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}
config none {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)";

// Stand-ins for rules whose values the tests read from the job's command:
// rule.cmake_args stands in for the scenarios' rule.cmake, as the builtin
// one (CMAKE-001) needs a CMake project.
const char* rules = R"(rule cmake_args {
  param options: list<string> = []
  param libs: list<string> = []
  job {
    outputs = ["build"]
    run     = ["cmake"] + options + ["--libs"] + libs
  }
}
rule msvc_manifest {
  job {
    outputs = ["manifest"]
    run     = ["mt"]
  }
}
rule plain {
  param defines: list<string> = []
  job {
    outputs = ["out"]
    run     = ["cc"] + defines
  }
}
)";

const char* nng = R"(task nng {
  param tls: bool = false
  use rule.cmake_args
  switch tls {
    case true {
      requires           += [mbedtls]
      cmake_args.options += ["NNG_ENABLE_TLS=ON"]
    }
    case false { cmake_args.options += ["NNG_ENABLE_TLS=OFF"] }
  }
  switch config.os {
    case "windows" { cmake_args.libs += ["ws2_32"] }
    case "linux", "macos" { cmake_args.libs += ["pthread"] }
  }
}
)";

class SwitchTest : public ::testing::Test {
protected:
    fs::path ws;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-switch-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
        write("jolt.workspace", workspace);
        write("build/rules/standins.rules", rules);
        write("nng/jolt.build", nng);
        write("mbedtls/jolt.build", "task mbedtls {\n  use rule.plain\n}\n");
    }
    void TearDown() override { fs::remove_all(ws.parent_path()); }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.cache_dir = ws.parent_path() / "cache";
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& task, const std::string& config) {
        for (const auto& i : r.instances) {
            if (i.task == task && i.config == config) return &i;
        }
        return nullptr;
    }
    // The command of the instance's job of the rule, as text.
    static std::string command(const InstanceInfo& i, const std::string& rule) {
        for (const auto& j : i.jobs) {
            if (j.rule != rule) continue;
            std::string s;
            for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
            return s;
        }
        return "no job of rule." + rule;
    }
    static bool dependsOn(const InstanceInfo& i, const std::string& task) {
        for (const auto& d : i.deps) {
            if (d.starts_with(task + "@") || d.starts_with(task + ":")) return true;
        }
        return false;
    }
};

}  // namespace

TEST_F(SwitchTest, DSL013_S01_ASwitchOnAParameterSelectsItsCase) {
    auto r = run({"nng:tls=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* on = instance(r, "nng", "linux");
    ASSERT_TRUE(on);
    EXPECT_NE(command(*on, "cmake_args").find("\"NNG_ENABLE_TLS=ON\""), std::string::npos) << command(*on, "cmake_args");
    EXPECT_TRUE(dependsOn(*on, "mbedtls"));

    r = run({"nng:tls=false"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* off = instance(r, "nng", "linux");
    ASSERT_TRUE(off);
    EXPECT_NE(command(*off, "cmake_args").find("\"NNG_ENABLE_TLS=OFF\""), std::string::npos) << command(*off, "cmake_args");
    EXPECT_FALSE(dependsOn(*off, "mbedtls"));
}

TEST_F(SwitchTest, DSL013_S02_OneCaseCanListSeveralValues) {
    auto r = run({"nng@linux", "nng@macos", "nng@windows"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto& [config, lib] : std::vector<std::pair<std::string, std::string>>{{"linux", "pthread"}, {"macos", "pthread"}, {"windows", "ws2_32"}}) {
        auto* i = instance(r, "nng", config);
        ASSERT_TRUE(i) << config;
        EXPECT_TRUE(command(*i, "cmake_args").ends_with("\"--libs\" \"" + lib + "\"")) << config << ": " << command(*i, "cmake_args");
    }
}

TEST_F(SwitchTest, DSL013_S03_DefaultAppliesWhenNoCaseMatches) {
    write("nng/jolt.build", R"(task nng {
  use rule.cmake_args
  switch config.os {
    case "windows" { cmake_args.libs += ["ws2_32"] }
    case "linux", "macos" { cmake_args.libs += ["pthread"] }
    default { cmake_args.libs += ["c"] }
  }
}
)");
    auto r = run({"nng@none"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* i = instance(r, "nng", "none");
    ASSERT_TRUE(i);
    EXPECT_TRUE(command(*i, "cmake_args").ends_with("\"--libs\" \"c\"")) << command(*i, "cmake_args");
}

TEST_F(SwitchTest, DSL013_S04_NoMatchAndNoDefaultAddsNothing) {
    auto r = run({"nng@none"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* i = instance(r, "nng", "none");
    ASSERT_TRUE(i);
    EXPECT_TRUE(command(*i, "cmake_args").ends_with("\"--libs\"")) << command(*i, "cmake_args");
}

TEST_F(SwitchTest, DSL013_S05_AnImpossibleCaseValueIsAnError) {
    write("nng/jolt.build", R"(task nng {
  param tls: bool = false
  use rule.cmake_args
  switch tls {
    case true { cmake_args.options += ["NNG_ENABLE_TLS=ON"] }
    case false { cmake_args.options += ["NNG_ENABLE_TLS=OFF"] }
  }
  switch config.os {
    case "widnows" { cmake_args.libs += ["ws2_32"] }
    case "linux", "macos" { cmake_args.libs += ["pthread"] }
  }
}
)");
    auto r = run({"nng"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("nng/jolt.build:9:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"widnows\""), std::string::npos) << e;
    EXPECT_NE(e.find("config.os"), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_AnImpossibleCaseValueOfAParameterIsAnError) {
    write("nng/jolt.build", R"(task nng {
  param backend: string in ["epoll", "uring"] = "epoll"
  use rule.cmake_args
  switch backend {
    case "epoll" { cmake_args.options += ["EPOLL"] }
    case "kqueue" { cmake_args.options += ["KQUEUE"] }
  }
}
)");
    auto r = run({"nng"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("nng/jolt.build:6:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"kqueue\""), std::string::npos) << e;
    EXPECT_NE(e.find("backend"), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_AnImpossibleCaseValueInARequiresSwitchIsAnError) {
    // Only requires entries are read from this switch before the task is
    // evaluated (DSL-007), and its cases are still checked.
    write("nng/jolt.build", R"(task nng {
  use rule.cmake_args
  switch config.os {
    case "widnows" { requires += [mbedtls] }
  }
}
)");
    auto r = run({"nng"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("nng/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"widnows\""), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_S06_TheSameValueInTwoCasesIsAnError) {
    write("nng/jolt.build", R"(task nng {
  use rule.cmake_args
  switch config.os {
    case "linux" { cmake_args.libs += ["dl"] }
    case "linux", "macos" { cmake_args.libs += ["pthread"] }
  }
}
)");
    auto r = run({"nng"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"linux\""), std::string::npos) << e;
    EXPECT_NE(e.find("line 4 and line 5"), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_S07_ACaseCanApplyARule) {
    write("lib/jolt.build", R"(task lib {
  use rule.plain
  switch config.toolchain {
    case "msvc" { use rule.msvc_manifest }
  }
}
)");
    auto r = run({"lib@windows", "lib@linux"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* msvc = instance(r, "lib", "windows");
    ASSERT_TRUE(msvc);
    EXPECT_EQ(command(*msvc, "msvc_manifest"), "\"mt\"");
    auto* gcc = instance(r, "lib", "linux");
    ASSERT_TRUE(gcc);
    EXPECT_EQ(command(*gcc, "msvc_manifest"), "no job of rule.msvc_manifest");
}

TEST_F(SwitchTest, DSL013_ACaseCanHoldAnExportBlockAndANestedSwitch) {
    write("lib/jolt.build", R"(task lib {
  param debug: bool = false
  use rule.plain
  switch config.os {
    case "linux" {
      switch debug {
        case true { plain.defines += ["LINUX_DEBUG"] }
        default { plain.defines += ["LINUX"] }
      }
      export headers { incpaths = ["include"] }
    }
  }
}
)");
    write("build/rules/reader.rules", R"(rule reader {
  job {
    outputs = ["x"]
    run     = ["cc"] + deps.headers.incpaths
  }
}
)");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.reader\n}\n");
    auto r = run({"lib", "app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* lib = instance(r, "lib", "linux");
    ASSERT_TRUE(lib);
    EXPECT_EQ(command(*lib, "plain"), "\"cc\" \"LINUX\"");
    auto* app = instance(r, "app", "linux");
    ASSERT_TRUE(app);
    EXPECT_NE(command(*app, "reader").find("include"), std::string::npos) << command(*app, "reader");
}

TEST_F(SwitchTest, DSL013_AFileBlockCanHoldASwitch) {
    write("build/rules/files.rules", R"(rule compile {
  param sources: list<path>
  param defines: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.o"]
      run     = ["cc"] + defines + [s]
    }
  }
}
)");
    write("lib/a.c", "");
    write("lib/b.c", "");
    write("lib/jolt.build", R"(task lib {
  use rule.compile
  compile.sources = ["a.c", "b.c"]
  file "a.c" {
    switch config.os {
      case "linux" { compile.defines += ["A_LINUX"] }
      case "windows" { compile.defines += ["A_WINDOWS"] }
    }
  }
}
)");
    auto r = run({"lib@linux"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* lib = instance(r, "lib", "linux");
    ASSERT_TRUE(lib);
    ASSERT_EQ(lib->jobs.size(), 2u);
    std::string a, b;
    for (const auto& a2 : lib->jobs[0].run) a += a2.String() + " ";
    for (const auto& b2 : lib->jobs[1].run) b += b2.String() + " ";
    EXPECT_NE(a.find("\"A_LINUX\""), std::string::npos) << a;
    EXPECT_EQ(a.find("\"A_WINDOWS\""), std::string::npos) << a;
    EXPECT_EQ(b.find("\"A_LINUX\""), std::string::npos) << b;
}

TEST_F(SwitchTest, DSL013_ARuleCanHoldASwitchOnItsParameter) {
    write("build/rules/kind.rules", R"(rule kind {
  param shared: bool = false
  switch shared {
    case true {
      job {
        outputs = ["lib.so"]
        run     = ["ld", "-shared"]
      }
    }
    case false {
      job {
        outputs = ["lib.a"]
        run     = ["ar"]
      }
    }
  }
}
)");
    write("lib/jolt.build", "task lib {\n  use rule.kind { shared = true }\n}\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* lib = instance(r, "lib", "linux");
    ASSERT_TRUE(lib);
    EXPECT_EQ(command(*lib, "kind"), "\"ld\" \"-shared\"");
}

TEST_F(SwitchTest, DSL013_S10_ACaseForATargetTheWorkspaceHasntConfiguredIsAllowed) {
    write("jolt.workspace", R"(workspace {
  default_config = linux
  rules          = "build/rules"
}
config linux {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("lib/jolt.build", R"(task lib {
  use rule.plain
  switch config.toolchain {
    case "msvc" { plain.defines += ["MSVC"] }
    default {
    }
  }
}
)");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* lib = instance(r, "lib", "linux");
    ASSERT_TRUE(lib);
    EXPECT_EQ(command(*lib, "plain"), "\"cc\"");
}

TEST_F(SwitchTest, DSL013_AnInheritingTaskDoesntInheritUseLinesInItsBasesSwitches) {
    // DSL-019: a base task's use lines aren't inherited, wherever they are.
    write("lib/jolt.build", R"(task lib {
  use rule.plain
  switch config.os {
    case "linux" {
      use rule.msvc_manifest
      plain.defines += ["LINUX"]
    }
  }
}
task lib2 : lib {
  use rule.plain
}
)");
    auto r = run({"lib2"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* lib2 = instance(r, "lib2", "linux");
    ASSERT_TRUE(lib2);
    EXPECT_EQ(command(*lib2, "msvc_manifest"), "no job of rule.msvc_manifest");
    EXPECT_EQ(command(*lib2, "plain"), "\"cc\" \"LINUX\"");
}

namespace {

const char* componentClasses = R"(class cxx_component {
  param defines: list<string> = []
  param tests: bool = true

  task ${name} {
    use rule.plain
    plain.defines = defines
  }

  switch config.os {
    case "linux" {
      task ${name}.valgrind {
        use rule.plain
      }
    }
  }

  switch tests {
    case true {
      task ${name}.test {
        use rule.plain
      }
    }
  }
}

class extra {
  task ${name}.extra {
    use rule.plain
  }
}
)";

}  // namespace

TEST_F(SwitchTest, DSL013_S08_AClassCanGenerateATaskConditionally) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    auto r = run({"net.valgrind@linux", "net@windows"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(instance(r, "net.valgrind", "linux"));
    EXPECT_TRUE(instance(r, "net", "windows"));
}

TEST_F(SwitchTest, DSL013_S11_ATaskGeneratedForOtherConfigurationsCantBeRequested) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    auto r = run({"net.valgrind@windows"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"net.valgrind\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"windows\""), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_ATaskGeneratedForOtherConfigurationsCantBeRequired) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    write("app/jolt.build", "task app {\n  requires = [net.valgrind]\n  use rule.plain\n}\n");
    ASSERT_EQ(run({"app@linux"}).exit_code, 0);
    auto r = run({"app@windows"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"net.valgrind\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"windows\""), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_S12_JoltListListsTasksGeneratedInASwitch) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    SessionOptions o;
    o.cwd = ws;
    auto r = ListTasks(o);
    ASSERT_EQ(r.exit_code, 0) << (r.errors.empty() ? "" : r.errors[0]);
    EXPECT_NE(std::find(r.tasks.begin(), r.tasks.end(), "net.valgrind"), r.tasks.end());
    EXPECT_NE(std::find(r.tasks.begin(), r.tasks.end(), "net.test"), r.tasks.end());
}

TEST_F(SwitchTest, DSL013_S13_TwoCasesThatGenerateOneTaskNameAreAnError) {
    write("build/rules/cxx.classes", R"(class cxx_component {
  switch config.os {
    case "linux" {
      task ${name}.check {
        use rule.plain
      }
    }
    case "macos" {
      task ${name}.check {
        use rule.msvc_manifest
      }
    }
  }
}
)");
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    auto r = run({"net.check"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"net.check\""), std::string::npos) << e;
    EXPECT_NE(e.find("line 4"), std::string::npos) << e;
    EXPECT_NE(e.find("line 9"), std::string::npos) << e;
}

TEST_F(SwitchTest, DSL013_AClassCanSwitchOnItsParameter) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n  tests = false\n}\n");
    auto r = run({"net.test"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"net.test\""), std::string::npos) << errors(r);
    write("net/jolt.build", "component net {\n  use class.cxx_component\n}\n");
    EXPECT_EQ(run({"net.test"}).exit_code, 0);
}

TEST_F(SwitchTest, DSL013_AComponentCanChooseItsValuesClassesAndTaskBlocks) {
    write("build/rules/cxx.classes", componentClasses);
    write("net/jolt.build", R"(component net {
  use class.cxx_component
  defines = ["NET"]
  switch config.os {
    case "linux" {
      defines += ["LINUX"]
      use class.extra
    }
    case "windows" {
      task net {
        plain.defines += ["WIN"]
      }
    }
  }
}
)");
    auto r = run({"net@linux", "net.extra@linux", "net@windows"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(command(*instance(r, "net", "linux"), "plain"), "\"cc\" \"NET\" \"LINUX\"");
    EXPECT_EQ(command(*instance(r, "net", "windows"), "plain"), "\"cc\" \"NET\" \"WIN\"");
    EXPECT_TRUE(instance(r, "net.extra", "linux"));
    auto w = run({"net.extra@windows"});
    EXPECT_EQ(w.exit_code, 1);
    EXPECT_NE(errors(w).find("\"net.extra\""), std::string::npos) << errors(w);
}

TEST_F(SwitchTest, DSL013_AClassDeclaresItsParamsOutsideSwitches) {
    write("build/rules/cxx.classes", R"(class k {
  switch config.os {
    case "linux" {
      param x: bool = true
    }
  }
}
)");
    write("net/jolt.build", "component net {\n  use class.k\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/cxx.classes:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("outside switches"), std::string::npos) << errors(r);
}

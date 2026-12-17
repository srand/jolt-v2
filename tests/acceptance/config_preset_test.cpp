// End-to-end tests of a configuration's presets (DSL-027): use preset lines
// in a config block of jolt.workspace give every task instance built in the
// configuration the presets' values, before everything else the task gets.
// The compiles' commands are those cxx::Translate makes of the fields their
// rules evaluated; S05 runs its job in the sandbox.
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

// The Background of DSL-027.feature, with its presets debug and release
// named dbg and rel: preset.debug and preset.release are builtin presets,
// whose names a workspace preset can't take (DSL-032 rule 2).
const char* build = R"(preset dbg {
  cxx.optimize   = "debug"
  cxx.debug_info = true
}

preset rel {
  cxx.optimize   = "speed"
  cxx.debug_info = false
  cxx.defines   += ["NDEBUG"]
}

task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}
)";

const char* workspace = R"(workspace {
  default_config = linux-amd64-gcc-debug
  rules          = "rules"
}

config linux-amd64-gcc-debug {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.dbg
}

config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.rel
}
)";

class ConfigPresetTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "config-preset-" + std::to_string(gopp::os::Getpid()) + "-" +
                                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace);
        write("jolt.build", build);
        write("rules/.keep", "");
        write("main.cpp", "int main() { return 0; }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The file as it is, with text in place of from.
    void replace(const std::string& file, const std::string& from, const std::string& text) {
        std::string s = ReadFile(Join(ws, file));
        auto at = s.find(from);
        ASSERT_NE(at, std::string::npos) << from;
        s.replace(at, from.size(), text);
        write(file, s);
    }
    std::string printed;  // by the last session
    SessionResult session(std::vector<std::string> requests, bool jobs) {
        printed.clear();
        SessionOptions o;
        o.print = [this](const std::string& s) { printed += s; };
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.stage_after = std::chrono::hours(1);
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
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
    // The command of the instance's compile of source, as one string: text
    // as is, ${placeholder} and <path>; "(no compile)" if there is none.
    static std::string compile(const SessionResult& r, const std::string& name, const std::string& source) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + ")";
        for (const auto& j : i->jobs) {
            if (j.kind != "cxx.compile") continue;
            auto src = j.fields.find("source");
            if (src == j.fields.end() || !src->second.text.ends_with(source)) continue;
            jolt::cxx::Context ctx;
            ctx.toolchain = "gcc";
            ctx.target_os = "linux";
            ctx.target_arch = "amd64";
            auto c = jolt::cxx::Translate(j.kind, j.fields, ctx);
            if (auto* e = std::get_if<std::string>(&c)) return "(error " + *e + ")";
            std::string s;
            for (const auto& a : std::get<jolt::cxx::Command>(c).run) {
                s += " ";
                for (const auto& seg : a.segments) {
                    if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
                    if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
                    if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
                }
            }
            return s + " ";
        }
        return "(no compile of " + source + " in " + name + ")";
    }
    static bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }
};

}  // namespace

TEST_F(ConfigPresetTest, DSL027_S01_AConfigurationsPresetsSetTheParamsOfEveryTaskBuiltInIt) {
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-release", "main.cpp");
    EXPECT_TRUE(has(c, "${toolchain.cxx}")) << c;  // g++
    EXPECT_TRUE(has(c, "-O2")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
    EXPECT_FALSE(has(c, "-g")) << c;
}

TEST_F(ConfigPresetTest, DSL027_S02_TheSameTaskInAnotherConfigurationGetsThatConfigurationsPresets) {
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-debug", "main.cpp");
    EXPECT_TRUE(has(c, "-Og")) << c;
    EXPECT_TRUE(has(c, "-g")) << c;
    EXPECT_FALSE(has(c, "-DNDEBUG")) << c;
    // Both configurations in one build, as separate task instances (DSL-005).
    auto both = evaluate({"app@linux-amd64-gcc-debug", "app@linux-amd64-gcc-release"});
    ASSERT_EQ(both.exit_code, 0) << errors(both);
    EXPECT_TRUE(has(compile(both, "app@linux-amd64-gcc-debug", "main.cpp"), "-Og"));
    EXPECT_TRUE(has(compile(both, "app@linux-amd64-gcc-release", "main.cpp"), "-O2"));
}

TEST_F(ConfigPresetTest, DSL027_S03_ATasksOwnValueReplacesTheConfigurationsAndPlusEqualsAppendsToIt) {
    replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n", "  cxx.sources  = [\"main.cpp\"]\n  cxx.optimize = \"size\"\n  cxx.defines += [\"APP\"]\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-release", "main.cpp");
    EXPECT_TRUE(has(c, "-Os")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
    EXPECT_TRUE(has(c, "-DAPP")) << c;
    EXPECT_FALSE(has(c, "-O2")) << c;
    EXPECT_LT(c.find("-DNDEBUG"), c.find("-DAPP")) << c;
}

TEST_F(ConfigPresetTest, DSL027_S04_ATaskOfAnIncludedWorkspaceGetsTheConfigurationsPresets) {
    replace("jolt.workspace", "  rules          = \"rules\"\n", "  rules          = \"rules\"\n  include        = [\"third_party/zlib\"]\n");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable\n  requires    = [zlib]\n");
    write("third_party/zlib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("third_party/zlib/rules/.keep", "");
    write("third_party/zlib/jolt.build", "task zlib {\n  use rule.cxx.library\n  cxx.sources = [\"adler32.c\", \"crc32.c\"]\n}\n");
    write("third_party/zlib/adler32.c", "int adler32(void) { return 1; }\n");
    write("third_party/zlib/crc32.c", "int crc32(void) { return 2; }\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const char* src : {"adler32.c", "crc32.c"}) {
        std::string c = compile(r, "zlib@linux-amd64-gcc-release", src);
        EXPECT_TRUE(has(c, "${toolchain.cc}")) << c;  // gcc
        EXPECT_TRUE(has(c, "-O2")) << c;
        EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
    }
}

TEST_F(ConfigPresetTest, DSL027_S05_AJobWhoseRulesDontReadAPresetsValuesSharesItsCacheEntryBetweenTheConfigurations) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configurations' toolchain";
    jolt::testing::HelperOnPath();  // host jolttest
    write("rules/docs.rules", R"(host jolttest

rule docs {
  param title: string = "Manual"
  use host.jolttest
  job {
    outputs = ["manual.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "manual.txt=${title}"]
  }
  export doc {
    files = outputs(".txt")
  }
}
)");
    write("manual/jolt.build", "task manual {\n  use rule.docs\n}\n");
    auto first = session({"manual@linux-amd64-gcc-debug"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    EXPECT_NE(printed.find("succeeded manual@linux-amd64-gcc-debug job manual.txt"), std::string::npos) << printed;
    const InstanceInfo* a = instance(first, "manual@linux-amd64-gcc-debug");
    ASSERT_TRUE(a);
    // The release configuration's jobs of manual are in the local cache.
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto in = InspectTask(o, "manual@linux-amd64-gcc-release", InspectLevel::debug);
    ASSERT_EQ(in.exit_code, 0) << ::testing::PrintToString(in.errors);
    ASSERT_TRUE(in.inspection);
    ASSERT_FALSE(in.inspection->jobs.empty());
    for (const auto& j : in.inspection->jobs) {
        EXPECT_TRUE(j.cached) << j.name << " " << j.fingerprint.value_or("(none)") << " " << ::testing::PrintToString(j.waits_for) << " vs "
                              << ::testing::PrintToString(a->fingerprints);
    }
    auto second = session({"manual@linux-amd64-gcc-release"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    const InstanceInfo* b = instance(second, "manual@linux-amd64-gcc-release");
    ASSERT_TRUE(b);
    EXPECT_EQ(a->fingerprints, b->fingerprints);
    // Taken from the local cache: it didn't run again.
    EXPECT_EQ(printed.find("succeeded manual@"), std::string::npos) << printed;
    // The compile of app, whose rule reads them, differs.
    auto da = InspectTask(o, "app@linux-amd64-gcc-debug", InspectLevel::debug);
    auto ra = InspectTask(o, "app@linux-amd64-gcc-release", InspectLevel::debug);
    ASSERT_TRUE(da.inspection && ra.inspection);
    ASSERT_FALSE(da.inspection->jobs.empty());
    auto fp = [](const Inspection::Job& j) { return j.fingerprint.value_or(j.base.value_or("")); };
    EXPECT_NE(fp(da.inspection->jobs[0]), fp(ra.inspection->jobs[0]));
}

TEST_F(ConfigPresetTest, DSL027_S06_APresetThatDoesntExistIsAnError) {
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rle\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"rle\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc-release\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.workspace:17:"), std::string::npos) << e;
    // Once, though the task instance built in the configuration gets it too.
    EXPECT_EQ(r.errors.size(), 1u) << e;
}

TEST_F(ConfigPresetTest, DSL027_S07_AnAddressNoRuleDeclaresIsAnError) {
    replace("jolt.build", "  cxx.optimize   = \"speed\"\n", "  cxx.optimise   = \"speed\"\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"cxx.optimise\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.build:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc-release\""), std::string::npos) << e;
    EXPECT_EQ(r.errors.size(), 1u) << e;
}

TEST_F(ConfigPresetTest, DSL027_S09_AConfigurationTheBuildDoesntUseHasItsPresetsCheckedToo) {
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rle\n");
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"rle\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc-release\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.workspace:17:"), std::string::npos) << e;
    EXPECT_EQ(r.errors.size(), 1u) << e;
}

// Rule 9: an address no rule declares, in a preset of a configuration the
// build doesn't use, fails the build too.
TEST_F(ConfigPresetTest, DSL027_S09_AnAddressNoRuleDeclaresInAConfigurationTheBuildDoesntUseIsAnError) {
    replace("jolt.build", "  cxx.optimize   = \"speed\"\n", "  cxx.optimise   = \"speed\"\n");
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"cxx.optimise\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.build:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc-release\""), std::string::npos) << e;
}

// Rule 9: an exec block's presets are checked too, as those of <name>.exec.
TEST_F(ConfigPresetTest, DSL027_S09_AnExecBlocksPresetsAreCheckedToo) {
    replace("jolt.workspace", "  use preset.rel\n",
            "  use preset.rel\n  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n    use preset.fast\n  }\n");
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"fast\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"linux-amd64-gcc-release.exec\""), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.workspace:21:"), std::string::npos) << e;
}

// Rule 9: jolt list, jolt inspect and the editor's diagnostics (IDE-001)
// report it as a build does; the diagnostics of jolt.workspace at the use
// line.
TEST_F(ConfigPresetTest, DSL027_S09_ListInspectAndDiagnosticsReportIt) {
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rle\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = cache;
    auto l = ListTasks(o);
    EXPECT_NE(l.exit_code, 0);
    ASSERT_EQ(l.errors.size(), 1u) << ::testing::PrintToString(l.errors);
    EXPECT_TRUE(l.errors[0].starts_with("jolt.workspace:17:3: ")) << l.errors[0];
    EXPECT_NE(l.errors[0].find("\"rle\""), std::string::npos) << l.errors[0];
    auto in = InspectTask(o, "app@linux-amd64-gcc-debug", InspectLevel::instance);
    EXPECT_NE(in.exit_code, 0);
    ASSERT_EQ(in.errors.size(), 1u) << ::testing::PrintToString(in.errors);
    EXPECT_TRUE(in.errors[0].starts_with("jolt.workspace:17:3: ")) << in.errors[0];
    auto c = CheckRecipe(o, "jolt.workspace");
    ASSERT_EQ(c.errors.size(), 1u) << ::testing::PrintToString(c.errors);
    EXPECT_TRUE(c.errors[0].starts_with("jolt.workspace:17:3: ")) << c.errors[0];
    // The recipe's tasks are evaluated in the default configuration, whose
    // presets are fine; the error is the workspace's.
    auto b = CheckRecipe(o, "jolt.build");
    ASSERT_EQ(b.errors.size(), 1u) << ::testing::PrintToString(b.errors);
    EXPECT_TRUE(b.errors[0].starts_with("jolt.workspace:17:3: ")) << b.errors[0];
}

TEST_F(ConfigPresetTest, DSL027_S10_AConfigurationsPresetMaySetAnAddressThatAUseBlockReads) {
    replace("jolt.build", "  cxx.defines   += [\"NDEBUG\"]\n", "  cxx.defines   += [\"NDEBUG\"]\n  app.level      = \"3\"\n");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable {\n    defines += [\"LEVEL=${app.level}\"]\n  }\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-release", "main.cpp");
    EXPECT_TRUE(has(c, "-DLEVEL=3")) << c;
    EXPECT_TRUE(has(c, "-DNDEBUG")) << c;
}

TEST_F(ConfigPresetTest, DSL027_S08_TheExecutionPlatformGetsItsExecBlocksPresetsNotTheConfigurations) {
    replace("jolt.workspace", "  use preset.dbg\n",
            "  use preset.dbg\n  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n    use preset.rel\n  }\n");
    write("rules/codegen.rules", R"(rule codegen {
  tool gen = task gen@exec
  job {
    outputs = ["gen.txt"]
    run     = ["${gen}", "${out}/gen.txt"]
  }
}
)");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable\n  use rule.codegen\n");
    write("gen/jolt.build", "task gen {\n  use rule.cxx.executable\n  cxx.sources = [\"gen.cpp\"]\n}\n");
    write("gen/gen.cpp", "int main() { return 0; }\n");
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string gen = compile(r, "gen@linux-amd64-gcc-debug.exec", "gen.cpp");
    EXPECT_TRUE(has(gen, "-O2")) << gen;
    EXPECT_FALSE(has(gen, "-g")) << gen;
    std::string app = compile(r, "app@linux-amd64-gcc-debug", "main.cpp");
    EXPECT_TRUE(has(app, "-Og")) << app;
    EXPECT_TRUE(has(app, "-g")) << app;
}

// Rule 6: without an exec block's presets, the execution platform gets none.
TEST_F(ConfigPresetTest, DSL027_TheExecutionPlatformDoesntGetTheConfigurationsPresets) {
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rel\n  exec {\n    os   = \"linux\"\n    arch = \"amd64\"\n  }\n");
    write("rules/codegen.rules", "rule codegen {\n  tool gen = task gen@exec\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"${gen}\", \"${out}/gen.txt\"]\n  }\n}\n");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable\n  use rule.codegen\n");
    write("gen/jolt.build", "task gen {\n  use rule.cxx.executable\n  cxx.sources = [\"gen.cpp\"]\n}\n");
    write("gen/gen.cpp", "int main() { return 0; }\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string gen = compile(r, "gen@linux-amd64-gcc-release.exec", "gen.cpp");
    EXPECT_TRUE(has(gen, "-Og")) << gen;  // the rule's default
    EXPECT_FALSE(has(gen, "-DNDEBUG")) << gen;
    EXPECT_TRUE(has(compile(r, "app@linux-amd64-gcc-release", "main.cpp"), "-O2"));
}

// Rule 10: without an exec block, the execution platform has the
// configuration's own OS and architecture, and is a configuration of its
// own, without the configuration's presets; a toolchain the configuration
// takes from a task (DSL-016) is the builtin one of its kind there.
TEST_F(ConfigPresetTest, DSL027_ASamePlatformExecutionPlatformIsAConfigurationOfItsOwn) {
    write("jolt.workspace", std::string(workspace) + R"(
config linux-amd64-sdk {
  os        = "linux"
  arch      = "amd64"
  toolchain = "x"
  use preset.rel
}
)");
    write("rules/toolchains.rules", "toolchain x : gcc { task = x_sdk }\n");
    write("rules/sdk.rules", R"(host sh

rule sdk {
  use host.sh
  job {
    outputs = ["sdk/bin/x-gcc", "sdk/bin/x-g++", "sdk/bin/x-ar"]
    run     = ["${host.sh}", "-c", "true"]
  }
}
)");
    write("sdk/jolt.build", R"(task x_sdk {
  use rule.sdk

  export toolchain {
    kind = "gcc"
    cc   = "sdk/bin/x-gcc"
    cxx  = "sdk/bin/x-g++"
    ar   = "sdk/bin/x-ar"
  }
}
)");
    write("rules/codegen.rules", "rule codegen {\n  tool gen = task gen@exec\n  job {\n    outputs = [\"gen.txt\"]\n    run     = [\"${gen}\", \"${out}/gen.txt\"]\n  }\n}\n");
    replace("jolt.build", "  use rule.cxx.executable\n", "  use rule.cxx.executable\n  use rule.codegen\n");
    write("gen/jolt.build", "task gen {\n  use rule.cxx.executable\n  cxx.sources = [\"gen.cpp\"]\n}\n");
    write("gen/gen.cpp", "int main() { return 0; }\n");
    auto r = evaluate({"app@linux-amd64-sdk"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string gen = compile(r, "gen@linux-amd64-sdk.exec", "gen.cpp");
    EXPECT_TRUE(has(gen, "-Og")) << gen;  // the rule's default
    EXPECT_FALSE(has(gen, "-DNDEBUG")) << gen;
    std::string app = compile(r, "app@linux-amd64-sdk", "main.cpp");
    EXPECT_TRUE(has(app, "-O2")) << app;
    EXPECT_TRUE(has(app, "-DNDEBUG")) << app;
    // The toolchain task is built once, in linux-amd64-sdk.exec, whose
    // toolchain is the builtin gcc: gen there needs no toolchain task.
    std::vector<std::string> sdks;
    for (const auto& i : r.instances) {
        if (i.task == "x_sdk") sdks.push_back(i.name);
    }
    EXPECT_EQ(sdks, std::vector<std::string>{"x_sdk@linux-amd64-sdk.exec"});
}

// Rule 4: a base task's values (DSL-019) and the task's own presets
// (DSL-020) replace the configuration's.
TEST_F(ConfigPresetTest, DSL027_ABaseTasksValuesAndTheTasksOwnPresetsComeAfterTheConfigurations) {
    write("jolt.build", std::string(build) + R"(
preset small {
  cxx.optimize = "size"
}

task base {
  use rule.cxx.library
  cxx.optimize = "none"
}

task derived : base {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}

task own {
  use rule.cxx.executable
  use preset.small
  cxx.sources = ["main.cpp"]
}
)");
    auto r = evaluate({"derived@linux-amd64-gcc-release", "own@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string d = compile(r, "derived@linux-amd64-gcc-release", "main.cpp");
    EXPECT_FALSE(has(d, "-O2")) << d;  // optimize = "none"
    EXPECT_FALSE(has(d, "-Os")) << d;
    EXPECT_TRUE(has(d, "-DNDEBUG")) << d;
    std::string o = compile(r, "own@linux-amd64-gcc-release", "main.cpp");
    EXPECT_TRUE(has(o, "-Os")) << o;
    EXPECT_FALSE(has(o, "-O2")) << o;
    EXPECT_TRUE(has(o, "-DNDEBUG")) << o;
}

// Rule 3: the presets apply in the order of the use preset lines, each
// with the presets it uses first.
TEST_F(ConfigPresetTest, DSL027_PresetsApplyInTheOrderOfTheUsePresetLines) {
    write("jolt.build", std::string(build) + R"(
preset strict {
  use preset.base
  cxx.defines += ["STRICT"]
}

preset base {
  cxx.defines = ["BASE"]
}
)");
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rel\n  use preset.strict\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-release", "main.cpp");
    // base's = replaces release's defines; strict's += appends.
    EXPECT_FALSE(has(c, "-DNDEBUG")) << c;
    EXPECT_TRUE(has(c, "-DBASE")) << c;
    EXPECT_TRUE(has(c, "-DSTRICT")) << c;
    EXPECT_LT(c.find("-DBASE"), c.find("-DSTRICT")) << c;
    EXPECT_TRUE(has(c, "-O2")) << c;
}

// Rule 5: a value no rule of the task declares is ignored for that task;
// rule 8: a relative path stays relative to the preset's directory.
TEST_F(ConfigPresetTest, DSL027_AValueNoRuleOfTheTaskDeclaresIsIgnoredAndPathsStayThePresets) {
    write("jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("presets/jolt.build", R"(preset dbg {
  cxx.incpaths = ["include"]
  go.tags      = ["netgo"]
}

preset rel {
  cxx.optimize = "speed"
}
)");
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-debug", "main.cpp");
    EXPECT_TRUE(has(c, "-I<presets/include>")) << c;
}

// Rule 2: the presets are those of the workspace whose jolt.workspace
// holds the config block, not an included workspace's.
TEST_F(ConfigPresetTest, DSL027_AConfigurationsPresetsAreTheRootWorkspaces) {
    replace("jolt.workspace", "  rules          = \"rules\"\n", "  rules          = \"rules\"\n  include        = [\"third_party/zlib\"]\n");
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.zlib.fast\n");
    write("third_party/zlib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    write("third_party/zlib/rules/.keep", "");
    write("third_party/zlib/jolt.build", "preset zlib.fast {\n  cxx.optimize = \"speed\"\n}\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"zlib.fast\""), std::string::npos) << errors(r);
}

TEST_F(ConfigPresetTest, DSL027_S11_ATasksEqualsDoesntDropTheConfigurationsFinalPresetsPlusEqualsValues) {
    write("jolt.build", std::string(build) + "\npreset abi { cxx.defines += [\"ABI=2\"] }\n");
    replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n", "  cxx.sources = [\"main.cpp\"]\n  cxx.defines = [\"APP\"]\n");
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rel\n  use final preset.abi\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-gcc-release", "main.cpp");
    EXPECT_TRUE(has(c, "-DAPP")) << c;
    EXPECT_TRUE(has(c, "-DABI=2")) << c;
    EXPECT_FALSE(has(c, "-DNDEBUG")) << c;
}

// DSL-027-S12 and S13: the preset abi sets cxx.std (abi/jolt.build line 2),
// the release configuration applies it final (jolt.workspace line 18), and
// the task app sets cxx.std itself (jolt.build line 15).
namespace {

class FinalAbiTest : public ConfigPresetTest {
protected:
    void SetUp() override {
        ConfigPresetTest::SetUp();
        write("abi/jolt.build", "preset abi {\n  cxx.std = \"c++23\"\n}\n");
        replace("jolt.workspace", "  use preset.rel\n", "  use preset.rel\n  use final preset.abi\n");
        replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n", "  cxx.sources = [\"main.cpp\"]\n  cxx.std     = \"c++20\"\n");
    }
};

}  // namespace

TEST_F(FinalAbiTest, DSL027_S12_ATasksEqualsAtAnAddressAConfigurationsFinalPresetSetsIsAnError) {
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    EXPECT_NE(r.exit_code, 0) << errors(r);
    const std::string e = errors(r);
    for (const char* w : {"cxx.std", "abi/jolt.build line 2", "jolt.workspace line 18", "jolt.build:15:", "\"linux-amd64-gcc-release\""}) {
        EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
}

TEST_F(FinalAbiTest, DSL027_S13_InAConfigurationWithoutTheFinalPresetTheTasksEqualsApplies) {
    auto r = evaluate({"app@linux-amd64-gcc-debug"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compile(r, "app@linux-amd64-gcc-debug", "main.cpp"), "-std=c++20")) << compile(r, "app@linux-amd64-gcc-debug", "main.cpp");
}

TEST_F(ConfigPresetTest, DSL027_S14_ATasksUsePresetLineOfAConfigurationsFinalPresetChangesNothing) {
    write("jolt.build", std::string(build) + "\npreset abi { cxx.std = \"c++23\" }\n");
    replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n", "  use preset.abi\n  cxx.sources = [\"main.cpp\"]\n");
    replace("jolt.workspace", "  use preset.rel\n", "  use preset.rel\n  use final preset.abi\n");
    auto r = evaluate({"app@linux-amd64-gcc-release"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compile(r, "app@linux-amd64-gcc-release", "main.cpp"), "-std=c++23")) << compile(r, "app@linux-amd64-gcc-release", "main.cpp");
}

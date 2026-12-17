// End-to-end tests of presets (DSL-020): groups of values defined once in a
// jolt.build and applied to tasks with use preset.<name>.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

const char* rootBuild = R"(preset jolt.cxx {
  cxx.std      = "c++26"
  cxx.optimize = "speed"
  cxx.flags    = ["-freflection"]
}

task jolt.lib {
  use rule.cxx.library
  use preset.jolt.cxx
  cxx.sources = ["a.cpp"]
}

task jolt.cli {
  use rule.cxx.executable
  use preset.jolt.cxx
  cxx.sources = ["main.cpp"]
  cxx.flags  += ["-pedantic"]
}
)";

class PresetTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "preset-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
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
        write("rules/.keep", "");
        write("jolt.build", rootBuild);
        write("a.cpp", "int a() { return 1; }\n");
        write("main.cpp", "int main() { return 0; }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult evaluate(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = false;
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // A field of the instance's compile of source.
    static Value compileField(const SessionResult& r, const std::string& instance, const std::string& source, const std::string& field) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind != "cxx.compile") continue;
                auto src = j.fields.find("source");
                if (src == j.fields.end() || !src->second.text.ends_with(source)) continue;
                auto f = j.fields.find(field);
                return f == j.fields.end() ? Value::String("(no field)") : f->second;
            }
        }
        return Value::String("(no compile)");
    }
    static std::vector<std::string> strings(const Value& v) {
        std::vector<std::string> out;
        for (const auto& x : v.items) out.push_back(x.kind == Value::Kind::path ? x.text : x.Plain());
        return out;
    }
};

}  // namespace

TEST_F(PresetTest, DSL020_S01_TasksGetThePresetsValues) {
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "optimize").Plain(), "speed");
    EXPECT_EQ(strings(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "flags")), std::vector<std::string>{"-freflection"});
}

TEST_F(PresetTest, DSL020_S02_ATasksOwnValuesReplaceOrAppendToThePresets) {
    auto r = evaluate({"jolt.cli"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(strings(compileField(r, "jolt.cli@linux-amd64-gcc", "main.cpp", "flags")), (std::vector<std::string>{"-freflection", "-pedantic"}));
    write("jolt.build", std::string(rootBuild) + "\ntask jolt.o0 {\n  use rule.cxx.library\n  use preset.jolt.cxx\n  cxx.sources  = [\"a.cpp\"]\n  cxx.optimize = \"none\"\n}\n");
    auto o = evaluate({"jolt.o0"});
    ASSERT_EQ(o.exit_code, 0) << errors(o);
    EXPECT_EQ(compileField(o, "jolt.o0@linux-amd64-gcc", "a.cpp", "optimize").Plain(), "none");
}

TEST_F(PresetTest, DSL020_S03_APresetIsntATask) {
    auto r = evaluate({"jolt.cxx"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("there is no task named \"jolt.cxx\""), std::string::npos) << errors(r);
    SessionOptions o;
    o.cwd = ws;
    auto l = ListTasks(o);
    ASSERT_EQ(l.exit_code, 0);
    EXPECT_EQ(std::find(l.tasks.begin(), l.tasks.end(), "jolt.cxx"), l.tasks.end());
    EXPECT_NE(std::find(l.tasks.begin(), l.tasks.end(), "jolt.lib"), l.tasks.end());
}

TEST_F(PresetTest, DSL020_S04_ChangingAPresetRebuildsTheTasksThatUseIt) {
    if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++";
    auto fingerprints = [&](const std::string& request) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        auto r = InspectTask(o, request, InspectLevel::debug);
        std::vector<std::string> out;
        if (!r.inspection) return out;
        // A compile that hasn't run has only its base fingerprint (IDENT-002).
        for (const auto& j : r.inspection->jobs) out.push_back(j.fingerprint.value_or(j.base.value_or("")));
        return out;
    };
    auto lib = fingerprints("jolt.lib");
    auto cli = fingerprints("jolt.cli");
    ASSERT_FALSE(lib.empty());
    std::string text = rootBuild;
    text.replace(text.find("optimize = \"speed\""), 18, "optimize = \"size\"");
    write("jolt.build", text);
    auto lib2 = fingerprints("jolt.lib");
    auto cli2 = fingerprints("jolt.cli");
    ASSERT_EQ(lib.size(), lib2.size());
    ASSERT_FALSE(lib[0].empty());
    EXPECT_NE(lib[0], lib2[0]);  // the compile of a.cpp
    EXPECT_NE(cli[0], cli2[0]);  // the compile of main.cpp
}

TEST_F(PresetTest, DSL020_S05_APresetUsedFromAnotherDirectoryKeepsItsPaths) {
    std::string text = rootBuild;
    text.insert(text.find("}\n"), "  cxx.incpaths = [\"include\"]\n");
    write("jolt.build", text);
    write("third_party/jolt.build", "task gopp {\n  use rule.cxx.library\n  use preset.jolt.cxx\n  cxx.sources = [\"g.cpp\"]\n}\n");
    write("third_party/g.cpp", "int g() { return 0; }\n");
    auto r = evaluate({"gopp"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto inc = strings(compileField(r, "gopp@linux-amd64-gcc", "g.cpp", "incpaths"));
    EXPECT_NE(std::find(inc.begin(), inc.end(), "include"), inc.end()) << ::testing::PrintToString(inc);
    EXPECT_EQ(std::find(inc.begin(), inc.end(), "third_party/include"), inc.end()) << ::testing::PrintToString(inc);
}

TEST_F(PresetTest, DSL020_S06_PresetsApplyInOrderAndCanUsePresets) {
    std::string text = rootBuild;
    text.insert(text.find("task jolt.lib"), "preset jolt.strict {\n  use preset.jolt.cxx\n  cxx.flags += [\"-Werror\"]\n}\n\n");
    text.replace(text.find("use preset.jolt.cxx\n  cxx.sources = [\"a.cpp\"]"), 19, "use preset.jolt.strict");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
    EXPECT_EQ(strings(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "flags")), (std::vector<std::string>{"-freflection", "-Werror"}));
}

TEST_F(PresetTest, DSL020_S07_AnUnknownPresetIsAnError) {
    std::string text = rootBuild;
    text.replace(text.find("use preset.jolt.cxx\n  cxx.sources = [\"a.cpp\"]"), 19, "use preset.jolt.cxxx");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("\"preset.jolt.cxxx\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("jolt.build:9:"), std::string::npos) << errors(r);
}

TEST_F(PresetTest, DSL020_S08_TwoPresetsWithTheSameNameAreAnError) {
    write("lib/jolt.build", "preset jolt.cxx {\n  cxx.optimize = \"size\"\n}\n");
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("jolt.build line 1"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("lib/jolt.build line 1"), std::string::npos) << errors(r);
}

TEST_F(PresetTest, DSL020_S09_APresetValueNoRuleOfTheTaskDeclaresIsIgnored) {
    std::string text = rootBuild;
    text.insert(text.find("}\n"), "  cxx_sdt      = \"c++23\"\n");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
}

TEST_F(PresetTest, DSL020_S10_APresetHoldsOnlyValues) {
    std::string text = rootBuild;
    text.insert(text.find("  cxx.std"), "  use rule.cxx.library\n");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("use rule.cxx.library"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("jolt.build:2:"), std::string::npos) << errors(r);
}

TEST_F(PresetTest, DSL020_ACycleOfPresetsIsAnError) {
    write("jolt.build", std::string(rootBuild) + "\npreset a {\n  use preset.b\n}\n\npreset b {\n  use preset.a\n}\n\n"
                                                 "task c {\n  use rule.cxx.library\n  use preset.a\n  cxx.sources = [\"a.cpp\"]\n}\n");
    auto r = evaluate({"c"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("a cycle of presets"), std::string::npos) << errors(r);
}

TEST_F(PresetTest, DSL020_AnInheritingTaskGetsItsBasesPresetValues) {
    write("jolt.build", std::string(rootBuild) + "\ntask jolt.lib2 : jolt.lib {\n}\n");
    auto r = evaluate({"jolt.lib2"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib2@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
}

TEST_F(PresetTest, DSL020_AComponentAndAClassTaskBlockApplyPresets) {
    write("rules/lib.classes", "class lib {\n  param sources: list<path>\n\n  task ${name} {\n    use rule.cxx.library\n    cxx.sources = sources\n  }\n\n"
                               "  task ${name}.fast {\n    use rule.cxx.library\n    use preset.fast\n    cxx.sources = sources\n  }\n}\n");
    write("comp/jolt.build", "preset fast {\n  cxx.optimize = \"speed\"\n}\n\ncomponent net {\n  use class.lib\n  use preset.jolt.cxx\n  sources = [\"n.cpp\"]\n}\n");
    write("comp/n.cpp", "int n() { return 0; }\n");
    auto r = evaluate({"net", "net.fast"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "net@linux-amd64-gcc", "n.cpp", "std").Plain(), "c++26");
    EXPECT_EQ(compileField(r, "net.fast@linux-amd64-gcc", "n.cpp", "optimize").Plain(), "speed");
}

TEST_F(PresetTest, DSL020_APresetInATasksSwitchAppliesWhereTheCaseDoes) {
    write("jolt.build", std::string(rootBuild) + "\ntask s {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n  switch config.os {\n    case \"linux\" {\n"
                                                 "      use preset.jolt.cxx\n    }\n  }\n}\n");
    auto r = evaluate({"s"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "s@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
}

TEST_F(PresetTest, DSL020_S11_APresetInAUseBlockAppliesToThatRuleOnly) {
    write("jolt.build", "preset jolt.std {\n  cxx.std = \"c++26\"\n}\n\n"
                        "task app {\n  use rule.cxx.library {\n    use preset.jolt.std\n    sources = [\"a.cpp\"]\n  }\n"
                        "  use rule.cxx.executable { sources = [\"main.cpp\"] }\n}\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "app@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
    EXPECT_EQ(compileField(r, "app@linux-amd64-gcc", "main.cpp", "std").Plain(), "c++20");
}

TEST_F(PresetTest, DSL020_S12_APresetValueOfAnotherFamilyIsIgnoredInAUseBlock) {
    write("jolt.build", "preset mixed {\n  cxx.std      = \"c++26\"\n  cmake.shared = true\n}\n\n"
                        "task jolt.lib {\n  use rule.cxx.library {\n    use preset.mixed\n    sources = [\"a.cpp\"]\n  }\n}\n");
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++26");
}

// A use block's presets apply as if written first in the block: after the
// task-scope values it inherits, in the order of its use preset lines, and
// before its own assignments (DSL-020).
TEST_F(PresetTest, DSL020_APresetInAUseBlockComesBeforeTheBlocksOwnAssignments) {
    write("jolt.build", "preset b {\n  cxx.flags += [\"-B\"]\n\n  cxx.std = \"c++23\"\n}\n\npreset c {\n  cxx.flags += [\"-C\"]\n}\n\n"
                        "task jolt.lib {\n  cxx.flags = [\"-A\"]\n\n  cxx.std = \"c++17\"\n\n"
                        "  use rule.cxx.library {\n    use preset.b\n    use preset.c\n    sources = [\"a.cpp\"]\n\n    flags += [\"-D\"]\n  }\n}\n");
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++23");
    EXPECT_EQ(strings(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "flags")), (std::vector<std::string>{"-A", "-B", "-C", "-D"}));
    write("jolt.build", "preset b {\n  cxx.std = \"c++23\"\n}\n\n"
                        "task jolt.lib {\n  use rule.cxx.library {\n    use preset.b\n    sources = [\"a.cpp\"]\n    std     = \"c++17\"\n  }\n}\n");
    auto o = evaluate({"jolt.lib"});
    ASSERT_EQ(o.exit_code, 0) << errors(o);
    EXPECT_EQ(compileField(o, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++17");
}

// With nothing inherited, a preset's += in a use block appends to the
// param's default, as the block's own += does (DSL-020, DSL-008).
TEST_F(PresetTest, DSL020_APresetsPlusEqualsInAUseBlockAppendsToTheDefault) {
    write("rules/demo.rules", "rule demo.opt {\n  param flags: list<string> = [\"-O1\"]\n"
                              "  job {\n    outputs = [\"o\"]\n    run     = [\"cc\"] + flags\n  }\n}\n");
    write("jolt.build", "preset p {\n  demo.flags += [\"-g\"]\n}\n\n"
                        "task t {\n  demo.flags = [\"-O3\"]\n  use rule.demo.opt {\n    inherit none\n    use preset.p\n  }\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::vector<std::string> run;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            for (const auto& a : j.run) run.push_back(a.Plain());
        }
    }
    EXPECT_EQ(run, (std::vector<std::string>{"cc", "-O1", "-g"}));
}

// A per_file param's per-file value keeps the block's preset values before
// the block's own assignments (DSL-020, DSL-012).
TEST_F(PresetTest, DSL020_APresetInAUseBlockAppliesToEachSourcesPerFileValue) {
    write("b.cpp", "int b() { return 2; }\n");
    write("jolt.build", "preset p {\n  cxx.defines = [\"P\"]\n}\n\n"
                        "task jolt.lib {\n  use rule.cxx.library {\n    use preset.p\n    sources = [\"a.cpp\", \"b.cpp\"]\n\n    defines += cxx.defines\n  }\n\n"
                        "  cxx.defines = [\"T\"]\n\n  file \"a.cpp\" {\n    cxx.defines += [\"F\"]\n  }\n}\n");
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(strings(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "defines")), (std::vector<std::string>{"P", "T", "F"}));
    EXPECT_EQ(strings(compileField(r, "jolt.lib@linux-amd64-gcc", "b.cpp", "defines")), (std::vector<std::string>{"P", "T"}));
}

// A param declared with from <address> takes a block preset's value at that
// address, not at <family>.<name> of its rule (DSL-020, DSL-008).
TEST_F(PresetTest, DSL020_APresetInAUseBlockFillsAParamFromItsDeclaredAddress) {
    write("rules/tidy.rules", "rule tidy.run {\n  param defines: list<string> from cxx.defines = []\n"
                              "  job {\n    outputs = [\"tidy.txt\"]\n    run     = [\"tidy\"] + defines\n  }\n}\n");
    write("jolt.build", "preset p {\n  cxx.defines  = [\"P\"]\n  tidy.defines = [\"Q\"]\n}\n\n"
                        "task t {\n  use rule.tidy.run {\n    use preset.p\n  }\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::vector<std::string> run;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.rule != "tidy.run") continue;
            for (const auto& a : j.run) run.push_back(a.Plain());
        }
    }
    EXPECT_EQ(run, (std::vector<std::string>{"tidy", "P"}));
}

namespace {

// The task jolt.lib of the Background with the lines given after its use
// preset line (line 9): the first is line 10.
std::string libWith(const std::string& lines, const std::string& more = "") {
    return std::string(R"(preset jolt.cxx {
  cxx.std      = "c++26"
  cxx.optimize = "speed"
  cxx.flags    = ["-freflection"]
}

task jolt.lib {
  use rule.cxx.library
  use preset.jolt.cxx
)") + lines + "}\n" + more;
}

std::string defines(const Value& v) {
    std::string s;
    for (const auto& x : v.items) s += (s.empty() ? "" : " ") + x.Plain();
    return s;
}

}  // namespace

TEST_F(PresetTest, DSL020_S13_ATasksEqualsDoesntDropAFinalPresetsPlusEqualsValues) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n  cxx.defines = [\"LIB\"]\n"));
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "defines")), "LIB ABI=2");
}

TEST_F(PresetTest, DSL020_S14_SettingWithEqualsAnAddressAFinalPresetSetsWithEqualsIsAnError) {
    write("abi/jolt.build", "preset abi {\n  cxx.std = \"c++23\"\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n  cxx.std     = \"c++20\"\n"));
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* w : {"cxx.std", "abi/jolt.build line 2", "jolt.build line 10", "jolt.build:12:"}) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
}

TEST_F(PresetTest, DSL020_S15_AFinalPresetsEqualsReplacesAValueSetBeforeIt) {
    write("abi/jolt.build", "preset abi {\n  cxx.std = \"c++23\"\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n"));
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++23");
}

TEST_F(PresetTest, DSL020_S16_ATaskDerivedFromATaskWithAFinalPresetCantReplaceItsValues) {
    write("abi/jolt.build", "preset abi {\n  cxx.std = \"c++23\"\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n", "\ntask jolt.lib.old : jolt.lib {\n  cxx.std = \"c++20\"\n}\n"));
    auto r = evaluate({"jolt.lib.old"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* w : {"cxx.std", "abi/jolt.build line 2", "jolt.build line 10", "jolt.build:15:"}) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
}

TEST_F(PresetTest, DSL020_S17_ThePlusEqualsValuesOfSeveralFinalPresetsComeLastInTheOrderOfTheirUseLines) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n\npreset hardening {\n  cxx.defines += [\"FORTIFY=3\"]\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  use final preset.hardening\n  cxx.sources  = [\"a.cpp\"]\n  cxx.defines += [\"LIB\"]\n"));
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "defines")), "LIB ABI=2 FORTIFY=3");
}

TEST_F(PresetTest, DSL020_S18_AFinalPresetInAUseBlockAppliesAfterTheBlocksOwnValues) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.library {\n    use final preset.abi\n    sources = [\"a.cpp\"]\n    defines = [\"X\"]\n  }\n}\n");
    write("app/a.cpp", "int a() { return 1; }\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(compileField(r, "app@linux-amd64-gcc", "a.cpp", "defines")), "X ABI=2");
}

TEST_F(PresetTest, DSL020_S19_OnlyAPresetCanBeFinal) {
    write("jolt.build", libWith("  use final rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n").replace(std::string(rootBuild).find("  use preset.jolt.cxx\n"), 22, ""));
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("jolt.build:9:"), std::string::npos) << e;
    EXPECT_NE(e.find("only a preset can be final"), std::string::npos) << e;
}

TEST_F(PresetTest, DSL020_S20_AUseBlocksEqualsForAParamAFinalPresetSetsIsAnError) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n");
    std::string text = libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n");
    text.replace(text.find("  use rule.cxx.library\n"), 23, "  use rule.cxx.library { defines = [\"LIB\"] }\n");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* w : {"defines", "jolt.build:8:", "abi/jolt.build line 2", "jolt.build line 10"}) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
}

TEST_F(PresetTest, DSL020_S21_AnInheritStatementThatKeepsAFinalPresetsValueFromARuleIsAnError) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n");
    std::string text = libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n");
    text.replace(text.find("  use rule.cxx.library\n"), 23, "  use rule.cxx.library { inherit [std] }\n");
    write("jolt.build", text);
    auto r = evaluate({"jolt.lib"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* w : {"defines", "jolt.build:8:", "abi/jolt.build line 2", "jolt.build line 10"}) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
}

TEST_F(PresetTest, DSL020_S22_APresetAppliedAsFinalIsntAppliedAgain) {
    write("abi/jolt.build", "preset abi {\n  cxx.std      = \"c++23\"\n  cxx.defines += [\"ABI=2\"]\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  use preset.abi\n  cxx.sources = [\"a.cpp\"]\n"));
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "std").Plain(), "c++23");
    EXPECT_EQ(defines(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "defines")), "ABI=2");
}

TEST_F(PresetTest, DSL020_AFinalPresetsPlusEqualsValuesComeAfterAFileBlocksValues) {
    write("abi/jolt.build", "preset abi {\n  cxx.defines += [\"ABI=2\"]\n}\n");
    write("jolt.build", libWith("  use final preset.abi\n  cxx.sources = [\"a.cpp\"]\n  cxx.defines = [\"LIB\"]\n\n  file \"a.cpp\" { cxx.defines += [\"FILE\"] }\n"));
    auto r = evaluate({"jolt.lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(defines(compileField(r, "jolt.lib@linux-amd64-gcc", "a.cpp", "defines")), "LIB FILE ABI=2");
}

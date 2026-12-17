// End-to-end tests of configurations derived from another with
// config <name> : <base> (DSL-035): the derived configuration's task
// instances get the base's attributes, presets and exec block, then its
// own. The compiles' commands are those cxx::Translate makes of the fields
// their rules evaluated; S10 runs its jobs in the sandbox.
#include "cxx/primitives.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background of DSL-035.feature. The task notes copies a file with
// rule.tree, so none of its rules read a cxx param.
const char* build = R"(task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}

task notes {
  use rule.tree
  tree.files = { "notes.txt" = "notes.txt" }
}
)";

const char* workspace = R"(workspace { default_config = linux-amd64 }

config linux-amd64-asan : linux-amd64 {
  use preset.cxx.asan
}

config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  board     = "pc"
  use preset.cxx.release
}
)";

class ConfigInheritTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "config-inherit-" + std::to_string(gopp::os::Getpid()) + "-" +
                                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace);
        write("jolt.build", build);
        write("main.cpp", "int main() { return 0; }\n");
        write("notes.txt", "notes\n");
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
    static bool contains(const std::string& text, const std::vector<std::string>& words, std::string& missing) {
        for (const auto& w : words) {
            if (text.find(w) == std::string::npos) {
                missing = w;
                return false;
            }
        }
        return true;
    }
    // The task app also defines what it reads of its configuration.
    void defineConfig() {
        replace("jolt.build", "  cxx.sources = [\"main.cpp\"]\n",
                "  cxx.sources  = [\"main.cpp\"]\n  cxx.defines += [\"BOARD_${config.board}\", \"OS_${config.os}\", \"ARCH_${config.arch}\", "
                "\"TC_${config.toolchain}\"]\n");
    }
};

}  // namespace

TEST_F(ConfigInheritTest, DSL035_S01_ADerivedConfigurationGetsItsBasesAttributesAndPresetsAndItsOwnPresetsAfterThem) {
    defineConfig();
    auto r = evaluate({"app@linux-amd64-asan"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-asan", "main.cpp");
    for (const char* a : {"${toolchain.cxx}", "-O2", "-DNDEBUG", "-DBOARD_pc", "-DOS_linux", "-DARCH_amd64", "-DTC_gcc", "-fsanitize=address",
                          "-fsanitize=undefined"}) {
        EXPECT_TRUE(has(c, a)) << a << "\n" << c;
    }
    // The base is a configuration of its own, without the derived one's presets.
    auto b = evaluate({"app@linux-amd64"});
    ASSERT_EQ(b.exit_code, 0) << errors(b);
    std::string bc = compile(b, "app@linux-amd64", "main.cpp");
    EXPECT_TRUE(has(bc, "-O2")) << bc;
    EXPECT_FALSE(has(bc, "-fsanitize=address")) << bc;
}

TEST_F(ConfigInheritTest, DSL035_S02_AnAttributeOfTheDerivedConfigurationReplacesTheBases) {
    defineConfig();
    replace("jolt.workspace", "  use preset.cxx.asan\n", "  use preset.cxx.asan\n  toolchain = \"clang\"\n");
    auto r = evaluate({"app@linux-amd64-asan", "app@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-asan", "main.cpp");
    EXPECT_TRUE(has(c, "-DTC_clang")) << c;
    EXPECT_TRUE(has(c, "-fsanitize=address")) << c;
    std::string b = compile(r, "app@linux-amd64", "main.cpp");
    EXPECT_TRUE(has(b, "-DTC_gcc")) << b;
}

TEST_F(ConfigInheritTest, DSL035_S03_APresetOfTheDerivedConfigurationReplacesAnInheritedPresetsValue) {
    replace("jolt.workspace", "  use preset.cxx.asan\n", "  use preset.cxx.asan\n  use preset.cxx.debug\n");
    auto r = evaluate({"app@linux-amd64-asan"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-asan", "main.cpp");
    for (const char* a : {"-Og", "-g", "-DNDEBUG", "-fsanitize=address"}) EXPECT_TRUE(has(c, a)) << a << "\n" << c;
    EXPECT_FALSE(has(c, "-O2")) << c;
}

TEST_F(ConfigInheritTest, DSL035_S04_AnInheritedFinalPresetStaysFinal) {
    write("jolt.build", std::string(build) + "\npreset abi { cxx.defines = [\"ABI=2\"] }\npreset other { cxx.defines = [\"X\"] }\n");
    replace("jolt.workspace", "  use preset.cxx.release\n", "  use final preset.abi\n");  // line 12
    replace("jolt.workspace", "  use preset.cxx.asan\n", "  use preset.other\n");         // line 4
    // An evaluation error: no job runs.
    auto r = session({"app@linux-amd64-asan"}, true);
    EXPECT_NE(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(r.jobs.empty() || printed.find("succeeded app") == std::string::npos) << printed;
    std::string e = errors(r), missing;
    EXPECT_TRUE(contains(e, {"cxx.defines", "jolt.workspace line 12", "jolt.workspace line 4", "\"linux-amd64-asan\""}, missing))
        << missing << "\n" << e;
    // In the base, without the other preset, it builds.
    auto b = evaluate({"app@linux-amd64"});
    ASSERT_EQ(b.exit_code, 0) << errors(b);
    EXPECT_TRUE(has(compile(b, "app@linux-amd64", "main.cpp"), "-DABI=2"));
}

TEST_F(ConfigInheritTest, DSL035_S05_AConfigurationDerivedFromADerivedConfigurationGetsTheWholeChain) {
    defineConfig();
    write("jolt.workspace", std::string(workspace) + "\nconfig linux-amd64-asan-pc2 : linux-amd64-asan { board = \"pc2\" }\n");
    auto r = evaluate({"app@linux-amd64-asan-pc2"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string c = compile(r, "app@linux-amd64-asan-pc2", "main.cpp");
    for (const char* a : {"-O2", "-DNDEBUG", "-DBOARD_pc2", "-fsanitize=address"}) EXPECT_TRUE(has(c, a)) << a << "\n" << c;
}

TEST_F(ConfigInheritTest, DSL035_S06_AnExecBlockOfTheDerivedConfigurationAmendsTheInheritedOneFieldByField) {
    write("jolt.workspace", std::string(workspace) + R"(
config cortex-m4 {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  exec {
    os   = "linux"
    arch = "amd64"
    use preset.cxx.release
  }
}

config cortex-m4-arm-host : cortex-m4 {
  exec { arch = "arm64" }
}
)");
    write("fw/jolt.build", "task fw {\n  requires = [codegen@exec]\n}\n");
    write("codegen/jolt.build",
          "task codegen {\n  use rule.cxx.executable\n  cxx.sources  = [\"gen.cpp\"]\n  cxx.defines += [\"OS_${config.os}\", \"ARCH_${config.arch}\"]\n}\n");
    write("codegen/gen.cpp", "int main() { return 0; }\n");
    auto r = evaluate({"fw@cortex-m4-arm-host"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "codegen@cortex-m4-arm-host.exec");
    ASSERT_TRUE(i) << ::testing::PrintToString([&] {
        std::vector<std::string> n;
        for (const auto& x : r.instances) n.push_back(x.name);
        return n;
    }());
    std::string c = compile(r, "codegen@cortex-m4-arm-host.exec", "gen.cpp");
    for (const char* a : {"-DOS_linux", "-DARCH_arm64", "-O2", "-DNDEBUG"}) EXPECT_TRUE(has(c, a)) << a << "\n" << c;
}

TEST_F(ConfigInheritTest, DSL035_S07_ABaseThatDoesntExistIsAnError) {
    replace("jolt.workspace", "config linux-amd64-asan : linux-amd64 {", "config linux-amd64-asan : linux-amd46 {");
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r), missing;
    EXPECT_TRUE(contains(e, {"\"linux-amd46\"", "jolt.workspace:3:", "\"linux-amd64\"", "\"linux-amd64-asan\""}, missing)) << missing << "\n" << e;
}

TEST_F(ConfigInheritTest, DSL035_S08_TheBuiltinHostConfigurationCantBeABase) {
    replace("jolt.workspace", "config linux-amd64-asan : linux-amd64 {", "config linux-amd64-asan : host {");
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r), missing;
    EXPECT_TRUE(contains(e, {"jolt.workspace:3:", "host is the builtin configuration of the client's machine and can't be a base"}, missing))
        << missing << "\n" << e;
}

TEST_F(ConfigInheritTest, DSL035_S09_ACycleOfConfigurationsIsAnError) {
    replace("jolt.workspace", "config linux-amd64 {", "config linux-amd64 : linux-amd64-asan {");
    auto r = evaluate({"app"});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    std::string e = errors(r), missing;
    EXPECT_TRUE(contains(e, {"cycle", "\"linux-amd64-asan\" (", "line 3)", "\"linux-amd64\" (", "line 7)"}, missing)) << missing << "\n" << e;
}

TEST_F(ConfigInheritTest, DSL035_S10_JobsThatTheDerivedConfigurationsPresetsDontReachShareTheBasesCacheEntries) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto first = session({"notes@linux-amd64"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const InstanceInfo* a = instance(first, "notes@linux-amd64");
    ASSERT_TRUE(a);
    ASSERT_FALSE(a->fingerprints.empty());
    auto second = session({"notes@linux-amd64-asan"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    const InstanceInfo* b = instance(second, "notes@linux-amd64-asan");
    ASSERT_TRUE(b);
    EXPECT_EQ(a->fingerprints, b->fingerprints);
    // Taken from the cache: no job of notes ran again.
    EXPECT_EQ(printed.find("succeeded notes@"), std::string::npos) << printed;
}

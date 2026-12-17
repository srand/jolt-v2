// Configurations derived from another with config <name> : <base>
// (DSL-035): what they inherit from their base, and the errors of a base
// that doesn't exist, is host or an execution platform, or a cycle.
#include "dsl/config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using namespace jolt::dsl;

namespace {

using ConfigMap = std::map<std::string, Config>;

std::variant<ConfigMap, Error> configs(const std::string& text, const Toolchains& toolchains = BuiltinToolchains()) {
    auto r = Parse(SourceFile{"jolt.workspace", text, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadConfigs(*r.file, toolchains);
}

std::string err(const std::variant<ConfigMap, Error>& r) {
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error";
        return {};
    }
    return std::get<Error>(r).String();
}

std::vector<std::string> names(const std::vector<Config::PresetUse>& v) {
    std::vector<std::string> out;
    for (const auto& u : v) out.push_back(u.name);
    return out;
}

// The Background of DSL-035.feature: the derived configuration comes first.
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

const Config& get(const std::variant<ConfigMap, Error>& r, const char* name) { return std::get<ConfigMap>(r).at(name); }

}  // namespace

// Rules 1 to 4: the base's attributes and presets, its own presets after
// them, whichever block comes first; the base stays a configuration.
TEST(DSL035, ADerivedConfigurationGetsItsBasesAttributesAndPresets) {
    auto r = configs(workspace);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = get(r, "linux-amd64-asan");
    EXPECT_EQ(c.name, "linux-amd64-asan");
    EXPECT_EQ(c.pos.line, 3);
    EXPECT_EQ(c.attrs.at("os").Plain(), "linux");
    EXPECT_EQ(c.attrs.at("arch").Plain(), "amd64");
    EXPECT_EQ(c.attrs.at("toolchain").Plain(), "gcc");
    EXPECT_EQ(c.attrs.at("board").Plain(), "pc");
    ASSERT_NE(c.CxxToolchain(), nullptr);
    EXPECT_EQ(c.CxxToolchain()->name, "gcc");
    EXPECT_EQ(names(c.presets), (std::vector<std::string>{"cxx.release", "cxx.asan"}));
    // An inherited line keeps the base's file and line.
    EXPECT_EQ(c.presets[0].pos.line, 12);
    EXPECT_EQ(c.presets[1].pos.line, 4);
    EXPECT_EQ(c.exec_os, "linux");
    EXPECT_EQ(c.exec_arch, "amd64");
    const Config& b = get(r, "linux-amd64");
    EXPECT_EQ(names(b.presets), (std::vector<std::string>{"cxx.release"}));
}

// Rule 3: an attribute of its own replaces the base's; toolchain replaces
// the whole list.
TEST(DSL035, AnAttributeOfTheDerivedConfigurationReplacesTheBases) {
    Toolchains t = BuiltinToolchains();
    std::string ws = workspace;
    ws.replace(ws.find("  toolchain = \"gcc\"\n"), 20, "  toolchain = [\"gcc\", \"go\"]\n");
    ws.replace(ws.find("  use preset.cxx.asan\n"), 22, "  use preset.cxx.asan\n  toolchain = \"clang\"\n  board = \"pc2\"\n");
    auto r = configs(ws, t);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = get(r, "linux-amd64-asan");
    EXPECT_EQ(c.attrs.at("toolchain").Plain(), "clang");
    EXPECT_EQ(c.attrs.at("board").Plain(), "pc2");
    ASSERT_EQ(c.toolchains.size(), 1u);
    EXPECT_EQ(c.toolchains[0].name, "clang");
    EXPECT_EQ(c.GoToolchain(), nullptr);
    EXPECT_EQ(get(r, "linux-amd64").toolchains.size(), 2u);
}

// Rule 3: a toolchain list without a C/C++ toolchain drops the inherited
// config.toolchain.
TEST(DSL035, AToolchainWithoutCxxDropsTheInheritedConfigToolchain) {
    std::string ws = workspace;
    ws.replace(ws.find("  use preset.cxx.asan\n"), 22, "  toolchain = \"go\"\n");
    auto r = configs(ws);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = get(r, "linux-amd64-asan");
    EXPECT_FALSE(c.attrs.contains("toolchain"));
    EXPECT_EQ(c.CxxToolchain(), nullptr);
    ASSERT_NE(c.GoToolchain(), nullptr);
}

// Rule 3: an attribute set twice in the derived block is still an error;
// once replacing the base's isn't.
TEST(DSL035, AnAttributeSetTwiceInTheDerivedBlockIsAnError) {
    std::string ws = workspace;
    ws.replace(ws.find("  use preset.cxx.asan\n"), 22, "  board = \"a\"\n  board = \"b\"\n");
    auto r = configs(ws);
    EXPECT_NE(err(r).find("\"board\" is set twice"), std::string::npos) << err(r);
}

// Rule 6: the chain is applied from the first base.
TEST(DSL035, AChainIsAppliedFromTheFirstBase) {
    auto r = configs(std::string(workspace) + "config linux-amd64-asan-pc2 : linux-amd64-asan {\n  board = \"pc2\"\n  use preset.cxx.debug\n}\n");
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = get(r, "linux-amd64-asan-pc2");
    EXPECT_EQ(c.attrs.at("board").Plain(), "pc2");
    EXPECT_EQ(c.attrs.at("os").Plain(), "linux");
    EXPECT_EQ(names(c.presets), (std::vector<std::string>{"cxx.release", "cxx.asan", "cxx.debug"}));
}

// Rule 5: an exec block amends the inherited one field by field, its
// presets after the inherited ones.
TEST(DSL035, AnExecBlockAmendsTheInheritedOne) {
    auto r = configs(R"(config cortex-m4 {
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
  exec {
    arch = "arm64"
    use preset.cxx.strict
  }
}

config cortex-m4-same : cortex-m4 {
  board = "x"
}
)");
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = get(r, "cortex-m4-arm-host");
    EXPECT_EQ(c.attrs.at("os").Plain(), "none");
    EXPECT_EQ(c.exec_os, "linux");
    EXPECT_EQ(c.exec_arch, "arm64");
    EXPECT_EQ(names(c.exec_presets), (std::vector<std::string>{"cxx.release", "cxx.strict"}));
    // Rule 3: os = "none" with the base's exec block needs none of its own.
    const Config& s = get(r, "cortex-m4-same");
    EXPECT_EQ(s.exec_os, "linux");
    EXPECT_EQ(s.exec_arch, "amd64");
    EXPECT_EQ(names(s.exec_presets), (std::vector<std::string>{"cxx.release"}));
}

// Rule 5: without an inherited exec block, the derived one is as in
// DSL-005, and without any, the execution platform is the derived
// configuration's own OS and architecture.
TEST(DSL035, WithoutAnInheritedExecBlockTheExecutionPlatformIsItsOwn) {
    std::string ws = workspace;
    ws.replace(ws.find("  use preset.cxx.asan\n"), 22, "  arch = \"arm64\"\n");
    auto r = configs(ws);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    EXPECT_EQ(get(r, "linux-amd64-asan").exec_arch, "arm64");
    EXPECT_EQ(get(r, "linux-amd64").exec_arch, "amd64");
    ws = workspace;
    ws.replace(ws.find("  use preset.cxx.asan\n"), 22, "  exec { arch = \"arm64\" }\n");
    EXPECT_NE(err(configs(ws)).find("must set both os and arch"), std::string::npos);
}

// Rule 7: a base that doesn't exist names it, the line and the
// configurations there are.
TEST(DSL035, ABaseThatDoesntExistIsAnError) {
    std::string ws = workspace;
    ws.replace(ws.find(": linux-amd64 {"), 15, ": linux-amd46 {");
    std::string e = err(configs(ws));
    for (const char* w : {"jolt.workspace:3:", "\"linux-amd46\"", "\"linux-amd64\"", "\"linux-amd64-asan\""}) {
        EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
}

// Rule 7: host and an execution platform can't be bases.
TEST(DSL035, HostAndAnExecutionPlatformCantBeBases) {
    std::string ws = workspace;
    ws.replace(ws.find(": linux-amd64 {"), 15, ": host {");
    std::string e = err(configs(ws));
    EXPECT_NE(e.find("jolt.workspace:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("host is the builtin configuration of the client's machine and can't be a base"), std::string::npos) << e;
    ws = workspace;
    ws.replace(ws.find(": linux-amd64 {"), 15, ": linux-amd64.exec {");
    e = err(configs(ws));
    EXPECT_NE(e.find("jolt.workspace:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("exec names an execution platform"), std::string::npos) << e;
}

// Rule 6: a cycle names its configurations and their lines; so does a
// configuration based on itself.
TEST(DSL035, ACycleIsAnError) {
    std::string ws = workspace;
    ws.replace(ws.find("config linux-amd64 {"), 20, "config linux-amd64 : linux-amd64-asan {");
    std::string e = err(configs(ws));
    for (const char* w : {"cycle", "\"linux-amd64-asan\" (jolt.workspace line 3)", "\"linux-amd64\" (jolt.workspace line 7)"}) {
        EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
    e = err(configs("config a : a {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n}\n"));
    EXPECT_NE(e.find("cycle"), std::string::npos) << e;
    EXPECT_NE(e.find("\"a\" (jolt.workspace line 1)"), std::string::npos) << e;
}

// Rule 3: a derived configuration that, with its base, lacks a required
// attribute is DSL-005's error.
TEST(DSL035, RequiredAttributesMayComeFromTheBase) {
    auto r = configs("config a {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n}\nconfig b : a {}\n");
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    EXPECT_EQ(get(r, "b").attrs.at("os").Plain(), "linux");
}

// jolt fmt keeps the base (DSL-017).
TEST(DSL035, FmtKeepsTheBase) {
    auto r = Format(SourceFile{"jolt.workspace", "config linux-amd64-asan:linux-amd64 {\nuse preset.cxx.asan\n}\n", FileKind::workspace});
    ASSERT_TRUE(std::holds_alternative<std::string>(r)) << std::get<SyntaxError>(r).String();
    const std::string& out = std::get<std::string>(r);
    EXPECT_NE(out.find("config linux-amd64-asan : linux-amd64 {"), std::string::npos) << out;
}

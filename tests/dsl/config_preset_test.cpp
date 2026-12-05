// Parsing the use preset lines of config and exec blocks in jolt.workspace
// (DSL-027), and formatting them (DSL-017).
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

std::variant<ConfigMap, Error> configs(const std::string& text) {
    auto r = Parse(SourceFile{"jolt.workspace", text, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadConfigs(*r.file);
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

const char* release = R"(config linux-amd64-gcc-release {
  os        = "linux"
  arch      = "amd64"
  use preset.release
  toolchain = "gcc"
  use preset.jolt.strict
}
)";

}  // namespace

// Rule 1: use preset lines, any number, among the attributes, in order.
TEST(DSL027, AConfigBlockHoldsUsePresetLinesInOrder) {
    auto r = configs(release);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = std::get<ConfigMap>(r).at("linux-amd64-gcc-release");
    EXPECT_EQ(names(c.presets), (std::vector<std::string>{"release", "jolt.strict"}));
    ASSERT_EQ(c.presets.size(), 2u);
    EXPECT_EQ(c.presets[0].file, "jolt.workspace");
    EXPECT_EQ(c.presets[0].pos.line, 4);
    EXPECT_EQ(c.presets[1].pos.line, 6);
    EXPECT_TRUE(c.exec_presets.empty());
}

// Rule 1: they aren't attributes, so they define no config.<name>.
TEST(DSL027, UsePresetLinesArentAttributes) {
    auto r = configs(release);
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = std::get<ConfigMap>(r).at("linux-amd64-gcc-release");
    std::vector<std::string> attrs;
    for (const auto& [k, _] : c.attrs) attrs.push_back(k);
    EXPECT_EQ(attrs, (std::vector<std::string>{"arch", "os", "toolchain"}));
}

// Rule 6: an exec block's use preset lines are its execution platform's.
TEST(DSL027, AnExecBlocksUsePresetLinesAreTheExecutionPlatforms) {
    auto r = configs(R"(config linux-amd64-gcc-debug {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  use preset.debug
  exec {
    os   = "linux"
    use preset.release
    arch = "amd64"
  }
}
)");
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const Config& c = std::get<ConfigMap>(r).at("linux-amd64-gcc-debug");
    EXPECT_EQ(names(c.presets), std::vector<std::string>{"debug"});
    EXPECT_EQ(names(c.exec_presets), std::vector<std::string>{"release"});
    ASSERT_EQ(c.exec_presets.size(), 1u);
    EXPECT_EQ(c.exec_presets[0].pos.line, 8);
    EXPECT_EQ(c.exec_os, "linux");
    EXPECT_EQ(c.exec_arch, "amd64");
}

// A configuration without use preset lines has no presets.
TEST(DSL027, AConfigurationWithoutUsePresetLinesHasNoPresets) {
    auto r = configs("config c {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    EXPECT_TRUE(std::get<ConfigMap>(r).at("c").presets.empty());
    EXPECT_TRUE(std::get<ConfigMap>(r).at("c").exec_presets.empty());
}

// Rule 1: only presets are used in a config block; another use line, or a
// use preset line with a block, is an error at its line.
TEST(DSL027, AConfigBlockUsesOnlyPresets) {
    for (const char* line : {"  use rule.cxx.library\n", "  use preset.debug {\n    cxx.std = \"c++26\"\n  }\n", "  use config.other\n"}) {
        auto r = configs(std::string("config c {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n") + line + "}\n");
        std::string e = err(r);
        EXPECT_NE(e.find("jolt.workspace:5:"), std::string::npos) << e;
        EXPECT_NE(e.find("uses only presets"), std::string::npos) << e;
    }
    auto r = configs("config c {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n  exec {\n    os = \"linux\"\n    arch = \"amd64\"\n"
                     "    use rule.x\n  }\n}\n");
    std::string e = err(r);
    EXPECT_NE(e.find("jolt.workspace:8:"), std::string::npos) << e;
}

// jolt fmt aligns a config block's attributes around its use preset lines
// and keeps them where they are (DSL-017).
TEST(DSL027, FmtKeepsUsePresetLinesInAConfigBlock) {
    auto r = Format(SourceFile{"jolt.workspace", "config c {\n  os = \"linux\"\n  arch=\"amd64\"\n  use   preset.debug\n  toolchain = \"gcc\"\n}\n",
                               FileKind::workspace});
    ASSERT_TRUE(std::holds_alternative<std::string>(r)) << std::get<SyntaxError>(r).String();
    const std::string& out = std::get<std::string>(r);
    EXPECT_NE(out.find("\n  use preset.debug\n"), std::string::npos) << out;
    EXPECT_LT(out.find("arch"), out.find("use preset.debug")) << out;
    EXPECT_LT(out.find("use preset.debug"), out.find("toolchain")) << out;
    auto again = Format(SourceFile{"jolt.workspace", out, FileKind::workspace});
    ASSERT_TRUE(std::holds_alternative<std::string>(again));
    EXPECT_EQ(std::get<std::string>(again), out);
}

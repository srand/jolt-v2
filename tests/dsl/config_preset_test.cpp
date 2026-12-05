// Parsing the use preset lines of config and exec blocks in jolt.workspace
// (DSL-027), and formatting them (DSL-017).
#include "dsl/config.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <set>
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

namespace {

std::shared_ptr<const File> buildFile(const std::string& text) {
    auto r = Parse(SourceFile{"jolt.build", text, FileKind::build});
    EXPECT_FALSE(r.error) << (r.error ? r.error->String() : "");
    return std::make_shared<const File>(std::move(*r.file));
}

// The presets of a jolt.build, found by name, and an address declared if it
// is in declared.
ConfigPresets presetsOf(std::shared_ptr<const File> f, std::set<std::string> declared) {
    auto ps = CollectPresets(f);
    EXPECT_TRUE(std::holds_alternative<std::vector<PresetDef>>(ps));
    auto defs = std::make_shared<std::map<std::string, PresetDef>>();
    for (auto& p : std::get<std::vector<PresetDef>>(ps)) defs->emplace(p.name, p);
    return ConfigPresets{[defs](const std::string& n) -> std::optional<PresetDef> {
                             auto it = defs->find(n);
                             if (it == defs->end()) return std::nullopt;
                             return it->second;
                         },
                         [declared](const std::string& a) { return declared.contains(a); }};
}

std::vector<Config::PresetUse> uses(std::vector<std::string> names) {
    std::vector<Config::PresetUse> out;
    int line = 10;
    for (auto& n : names) out.push_back(Config::PresetUse{n, "jolt.workspace", Pos{line++, 3}});
    return out;
}

}  // namespace

// Rules 2, 5 and 9: the check of a configuration's presets names the
// configuration and the use line for an unknown preset; a preset it uses
// that doesn't exist, or a cycle, gets the errors of DSL-020; an address
// no rule declares and no use block reads, the first line that sets it.
TEST(DSL027, CheckConfigPresetsNamesTheConfigurationAndTheLine) {
    auto f = buildFile("preset release {\n  use preset.base\n  cxx.optimize = \"speed\"\n  app.level = \"3\"\n}\n\n"
                       "preset base {\n  app.level = \"1\"\n}\n\n"
                       "preset broken {\n  use preset.missing\n}\n\n"
                       "preset a {\n  use preset.b\n}\n\npreset b {\n  use preset.a\n}\n");
    auto declared = presetsOf(f, {"cxx.optimize", "app.level"});
    EXPECT_FALSE(CheckConfigPresets("rel", uses({"release"}), declared));
    EXPECT_FALSE(CheckConfigPresets("none", {}, declared));

    auto unknown = CheckConfigPresets("rel", uses({"release", "relase"}), declared);
    ASSERT_TRUE(unknown);
    EXPECT_EQ(unknown->path, "jolt.workspace");
    EXPECT_EQ(unknown->pos.line, 11);
    EXPECT_NE(unknown->message.find("\"rel\""), std::string::npos) << unknown->message;
    EXPECT_NE(unknown->message.find("\"relase\""), std::string::npos) << unknown->message;

    auto inner = CheckConfigPresets("rel", uses({"broken"}), declared);
    ASSERT_TRUE(inner);
    EXPECT_EQ(inner->path, "jolt.build");
    EXPECT_EQ(inner->pos.line, 12);
    EXPECT_NE(inner->message.find("\"preset.missing\""), std::string::npos) << inner->message;

    auto cycle = CheckConfigPresets("rel", uses({"a"}), declared);
    ASSERT_TRUE(cycle);
    EXPECT_NE(cycle->message.find("cycle"), std::string::npos) << cycle->message;

    // app.level is first set in base, which release uses first.
    auto undeclared = CheckConfigPresets("rel", uses({"release"}), presetsOf(f, {"cxx.optimize"}));
    ASSERT_TRUE(undeclared);
    EXPECT_EQ(undeclared->path, "jolt.build");
    EXPECT_EQ(undeclared->pos.line, 8);
    EXPECT_NE(undeclared->message.find("\"app.level\""), std::string::npos) << undeclared->message;
    EXPECT_NE(undeclared->message.find("\"base\""), std::string::npos) << undeclared->message;
    EXPECT_NE(undeclared->message.find("\"rel\""), std::string::npos) << undeclared->message;
}

// Rule 5: the addresses a task's use blocks read count as declared
// (DSL-008 rule 11): on right sides, in strings and in the cases of
// switches; not a result's fields, config.<name>, nor the task's own
// assignments.
TEST(DSL027, UseBlockReadsAreTheAddressesUseBlocksRead) {
    auto f = buildFile(R"(task app {
  pb = use rule.gen.pb
  use rule.cxx.executable {
    defines += ["LEVEL=${app.level}"]
    sources  = pb.sources + cxx.sources
  }
  switch config.os {
    case "linux" {
      use rule.tidy.run {
        defines = tidy.extra
        std     = config.std
      }
    }
  }
  own.value = "x"
}
)");
    auto tasks = CollectTasks(f);
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(tasks));
    const auto& ts = std::get<std::vector<TaskDef>>(tasks);
    ASSERT_EQ(ts.size(), 1u);
    EXPECT_EQ(UseBlockReads(ts[0]), (std::set<std::string>{"app.level", "cxx.sources", "tidy.extra"}));
}

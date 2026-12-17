// Collecting presets from a jolt.build (DSL-020).
#include "dsl/classes.hpp"
#include "dsl/parser.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace jolt::dsl;

namespace {

ParseResult parsed(const std::string& text) { return Parse(SourceFile{"jolt.build", text, FileKind::build}); }

std::variant<std::vector<PresetDef>, Error> collect(const std::string& text) {
    ParseResult r = parsed(text);
    EXPECT_FALSE(r.error) << r.error->String();
    return CollectPresets(std::make_shared<const File>(std::move(*r.file)));
}

}  // namespace

TEST(DSL020, APresetBlockIsAllowedInAJoltBuild) {
    auto r = parsed("preset jolt.cxx {\n  cxx.std = \"c++26\"\n}\n");
    EXPECT_FALSE(r.error) << r.error->String();
}

TEST(DSL020, CollectsPresetsWithTheirNamesAndLocations) {
    auto r = collect("preset jolt.cxx {\n  cxx.std    = \"c++26\"\n  cxx.flags += [\"-g\"]\n  use preset.base\n}\n\npreset base {\n  cxx.optimize = \"speed\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<PresetDef>>(r)) << std::get<Error>(r).String();
    const auto& ps = std::get<std::vector<PresetDef>>(r);
    ASSERT_EQ(ps.size(), 2u);
    EXPECT_EQ(ps[0].name, "jolt.cxx");
    EXPECT_EQ(ps[0].pos.line, 1);
    EXPECT_EQ(ps[1].name, "base");
    EXPECT_EQ(ps[1].file, "jolt.build");
}

TEST(DSL020, S10_APresetHoldsOnlyValuesAndUsePresetLines) {
    for (const char* body : {"  use rule.cxx.library\n", "  requires = [lib]\n", "  env = [\"X\"]\n", "  param x: bool = true\n",
                             "  export headers {\n    incpaths = [\"x\"]\n  }\n", "  file \"*.c\" {\n    defines = [\"X\"]\n  }\n"}) {
        auto r = collect(std::string("preset p {\n") + body + "}\n");
        ASSERT_TRUE(std::holds_alternative<Error>(r)) << body;
        const Error& e = std::get<Error>(r);
        EXPECT_EQ(e.pos.line, 2) << body;
        EXPECT_NE(e.message.find("holds only values, use preset lines and lets"), std::string::npos) << e.message;
    }
}

TEST(DSL020, UsedPresetNamesThePreset) {
    auto r = parsed("task t {\n  use preset.jolt.cxx\n  use rule.cxx.library\n}\n");
    ASSERT_FALSE(r.error);
    const auto& body = r.file->stmts[0].body->stmts;
    EXPECT_EQ(UsedPreset(body[0]), std::optional<std::string>("jolt.cxx"));
    EXPECT_EQ(UsedPreset(body[1]), std::nullopt);
}

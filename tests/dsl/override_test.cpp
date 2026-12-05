// Tests of override task <task> { ... } (DSL-028): parsing, the canonical
// format (DSL-017) and the checks of an override's body. The tests of a
// build with overrides are in tests/acceptance/override_test.cpp.
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

using namespace jolt::dsl;

namespace {

std::shared_ptr<const File> parse(const std::string& path, const std::string& text) {
    auto r = Parse(SourceFile{path, text, KindOf(path)});
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return nullptr;
    }
    return std::make_shared<const File>(std::move(*r.file));
}

std::vector<OverrideDef> overrides(const std::string& text) {
    auto f = parse("app/jolt.build", text);
    if (!f) return {};
    auto r = CollectOverrides(f);
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<std::vector<OverrideDef>>(r);
}

std::string overrideError(const std::string& text) {
    auto f = parse("app/jolt.build", text);
    if (!f) return {};
    auto r = CollectOverrides(f);
    if (auto* e = std::get_if<Error>(&r)) return e->String();
    ADD_FAILURE() << "expected an error for:\n" << text;
    return {};
}

}  // namespace

TEST(DSL028, AnOverrideBlockIsAllowedInAJoltBuild) {
    auto f = parse("app/jolt.build", "override task zlib.src {\n  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"\n}\n");
    ASSERT_TRUE(f);
    EXPECT_EQ(Dump(*f), "(override task (. zlib src) (= http.url \"https://example.org/zlib-1.3.1.tar.gz\"))");
}

TEST(DSL028, TheWordAfterOverrideIsKeptForEvaluationToCheck) {
    auto f = parse("app/jolt.build", "override zlib.src {\n}\noverride rule cxx {\n}\n");
    ASSERT_TRUE(f);
    ASSERT_EQ(f->stmts.size(), 2u);
    EXPECT_EQ(f->stmts[0].name, "");
    EXPECT_EQ(FormatExpr(*f->stmts[0].label), "zlib.src");
    EXPECT_EQ(f->stmts[1].name, "rule");
    EXPECT_EQ(FormatExpr(*f->stmts[1].label), "cxx");
}

TEST(DSL028, AnOverrideBlockIsntAllowedInARulesFile) {
    auto r = Parse(SourceFile{"rules/x.rules", "override task zlib {\n}\n", FileKind::rules});
    ASSERT_FALSE(r.error) << r.error->String();
    auto rules = CollectRules(std::make_shared<const File>(std::move(*r.file)));
    ASSERT_TRUE(std::holds_alternative<Error>(rules));
}

TEST(DSL028, AJoltBuildMayHoldOverrideBlocks) {
    auto r = Parse(SourceFile{"app/jolt.build", "job x {\n}\n", FileKind::build});
    ASSERT_TRUE(r.error);
    EXPECT_NE(r.error->message.find("task, component, preset and override blocks"), std::string::npos) << r.error->String();
}

TEST(DSL028, FmtWritesAnOverrideInCanonicalForm) {
    auto r = Format(SourceFile{"app/jolt.build",
                               "override   task   zlib.src{\nhttp.url=\"u\"\n   http.sha256 = \"s\"\nuse rule.http.get {strip=2}\n}\n",
                               FileKind::build});
    ASSERT_TRUE(std::holds_alternative<std::string>(r)) << std::get<SyntaxError>(r).String();
    EXPECT_EQ(std::get<std::string>(r), "override task zlib.src {\n  http.url    = \"u\"\n  http.sha256 = \"s\"\n  use rule.http.get { strip = 2 }\n}\n");
    // A one-line override stays on one line.
    r = Format(SourceFile{"app/jolt.build", "override task zlib { cmake.options += [\"ZLIB_COMPAT=ON\"] }\n", FileKind::build});
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_EQ(std::get<std::string>(r), "override task zlib { cmake.options += [\"ZLIB_COMPAT=ON\"] }\n");
}

TEST(DSL028, CollectsOverridesWithTheirTasksAndLocations) {
    auto os = overrides("task app {\n}\n\noverride task zlib.src {\n  http.strip = 1\n}\n\noverride task zlib {\n  requires += [app]\n  use preset.fast\n  use rule.cmake { options += [\"X=1\"] }\n}\n");
    ASSERT_EQ(os.size(), 2u);
    EXPECT_EQ(os[0].task, "zlib.src");
    EXPECT_EQ(os[0].file, "app/jolt.build");
    EXPECT_EQ(os[0].pos.line, 4);
    EXPECT_EQ(os[1].task, "zlib");
    EXPECT_EQ(os[1].pos.line, 8);
}

TEST(DSL028, OverrideFollowedByAnythingButTaskSaysOverrideTaskIsWhatThereIs) {
    std::string e = overrideError("override zlib.src {\n  http.strip = 1\n}\n");
    EXPECT_NE(e.find("app/jolt.build:1:1:"), std::string::npos) << e;
    EXPECT_NE(e.find("zlib.src"), std::string::npos) << e;
    EXPECT_NE(e.find("override task is what there is"), std::string::npos) << e;
    e = overrideError("override rule cxx.library {\n}\n");
    EXPECT_NE(e.find("\"override rule\""), std::string::npos) << e;
    EXPECT_NE(e.find("override task is what there is"), std::string::npos) << e;
    e = overrideError("override {\n}\n");
    EXPECT_NE(e.find("override task is what there is"), std::string::npos) << e;
}

TEST(DSL028, AnOverrideHoldsOnlyValuesRequiresUsePresetLinesAndUseRuleLines) {
    for (const char* stmt : {"param debug: bool = false", "env = [\"CC\"]", "export headers { incpaths = [\"include\"] }",
                                     "file \"*.c\" { cxx.defines += [\"X\"] }", "local = true", "use caps.network",
                                     "use host.git", "use config.linux-amd64-gcc", "src = use rule.http.get { strip = 1 }"}) {
        std::string e = overrideError(std::string("override task zlib {\n  ") + stmt + "\n}\n");
        EXPECT_NE(e.find("app/jolt.build:2:3:"), std::string::npos) << stmt << "\n" << e;
        EXPECT_NE(e.find("the override of the task \"zlib\" can't hold"), std::string::npos) << stmt << "\n" << e;
    }
    EXPECT_NE(overrideError("override task zlib {\n  param debug: bool = false\n}\n").find("the param \"debug\""), std::string::npos);
    EXPECT_NE(overrideError("override task zlib {\n  use caps.network\n}\n").find("\"use caps.network\""), std::string::npos);
}

TEST(DSL028, AnOverrideMayHoldSwitchAndResourcesBlocks) {
    auto os = overrides("override task zlib {\n  switch config.os {\n    case \"linux\" {\n      cmake.options += [\"L=1\"]\n      use preset.fast\n"
                        "      use rule.cmake { shared = true }\n      requires += [app]\n    }\n    default {}\n  }\n  resources { cpus = 4 }\n}\n");
    EXPECT_EQ(os.size(), 1u);
    // A switch's cases hold only what an override may hold.
    std::string e = overrideError("override task zlib {\n  switch config.os {\n    case \"linux\" {\n      env = [\"CC\"]\n    }\n    default {}\n  }\n}\n");
    EXPECT_NE(e.find("app/jolt.build:4:7:"), std::string::npos) << e;
    EXPECT_NE(e.find("can't hold \"env =\""), std::string::npos) << e;
}

TEST(DSL028, AUseRuleLineWithoutABlockInAnOverrideIsAnError) {
    std::string e = overrideError("override task zlib.src {\n  use rule.http.get\n}\n");
    EXPECT_NE(e.find("app/jolt.build:2:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"use rule.http.get\" without a block"), std::string::npos) << e;
    // Also in a switch's case.
    e = overrideError("override task zlib.src {\n  switch config.os {\n    default { use rule.http.get }\n  }\n}\n");
    EXPECT_NE(e.find("app/jolt.build:3:15:"), std::string::npos) << e;
}

TEST(DSL028, InheritOutsideAUseBlockOfAnOverrideIsAnError) {
    auto r = Parse(SourceFile{"app/jolt.build", "override task zlib {\n  inherit none\n}\n", FileKind::build});
    ASSERT_TRUE(r.error);
    EXPECT_EQ(r.error->pos.line, 2);
    EXPECT_EQ(r.error->pos.col, 3);
    EXPECT_NE(r.error->message.find("\"inherit\""), std::string::npos) << r.error->String();
    // In a use block of the override, it is the block's (DSL-008).
    EXPECT_EQ(overrides("override task zlib {\n  use rule.cxx.library { inherit none }\n}\n").size(), 1u);
}

TEST(DSL028, AmendAddsTheOverridesBodyAfterTheTasksOwn) {
    auto f = parse("pkgs/jolt.build", "task zlib {\n  cmake.libs = [\"z\"]\n}\n");
    auto o = parse("app/jolt.build", "override task zlib {\n  cmake.libs += [\"zlibstatic\"]\n}\n");
    ASSERT_TRUE(f && o);
    auto tasks = CollectTasks(f);
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(tasks));
    TaskDef t = std::get<std::vector<TaskDef>>(tasks).front();
    auto os = CollectOverrides(o);
    ASSERT_TRUE(std::holds_alternative<std::vector<OverrideDef>>(os));
    Amend(t, std::get<std::vector<OverrideDef>>(os).front(), {});
    auto parts = PartsOf(t);
    ASSERT_EQ(parts.size(), 2u);
    EXPECT_EQ(parts[0].file, "pkgs/jolt.build");
    EXPECT_FALSE(parts[0].override_);
    EXPECT_EQ(parts[1].file, "app/jolt.build");
    EXPECT_TRUE(parts[1].override_);
    ASSERT_EQ(parts[1].stmts.size(), 1u);
    EXPECT_EQ(parts[1].stmts[0]->op, "+=");
    // A task that inherits from it inherits the amended task (DSL-019).
    auto d = parse("pkgs/ng/jolt.build", "task zlibng : zlib {\n}\n");
    TaskDef derived = std::get<std::vector<TaskDef>>(CollectTasks(d)).front();
    TaskDef composed = Inherit(derived, t);
    auto cparts = PartsOf(composed);
    ASSERT_EQ(cparts.size(), 3u);
    EXPECT_TRUE(cparts[1].inherited);
    EXPECT_EQ(cparts[1].file, "app/jolt.build");
}

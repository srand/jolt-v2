// A task's local value (DIST-006): set in a task body as requires is, also
// by the class or component that generates the task (DSL-010) and by its
// base task (DSL-019); false by default; an error if it isn't a bool.
#include "dsl/classes.hpp"
#include "dsl/parser.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>

using namespace jolt::dsl;

namespace {

std::shared_ptr<const File> parse(const std::string& path, const std::string& text) {
    ParseResult r = Parse(SourceFile{path, text, KindOf(path)});
    EXPECT_FALSE(r.error) << r.error->String();
    return std::make_shared<const File>(std::move(*r.file));
}

Config linuxConfig() {
    Config c;
    c.name = "linux-amd64-gcc";
    c.attrs["os"] = Value::String("linux");
    c.attrs["arch"] = Value::String("amd64");
    c.attrs["toolchain"] = Value::String("gcc");
    return c;
}

// The tasks of a jolt.build, by name, with their base tasks' parts.
std::map<std::string, TaskDef> tasks(const std::string& text) {
    auto ts = CollectTasks(parse("app/jolt.build", text));
    std::map<std::string, TaskDef> out;
    for (auto& t : std::get<std::vector<TaskDef>>(ts)) out.emplace(t.name, t);
    for (auto& [name, t] : out) {
        if (!t.base.empty()) t = Inherit(t, out.at(t.base));
    }
    return out;
}

// The task's local value, or its error's text prefixed with "error: ".
std::string local(const TaskDef& t) {
    Config c = linuxConfig();
    bool l = true;  // overwritten
    auto r = EvaluateRequires(t, {}, c, EvalContext(t.file), &l);
    if (auto* e = std::get_if<Error>(&r)) return "error: " + e->String();
    return l ? "true" : "false";
}

// The tasks a component generates from classes.
std::map<std::string, TaskDef> generated(const std::string& classes, const std::string& build) {
    std::map<std::string, ClassDef> cs;
    for (auto& c : std::get<std::vector<ClassDef>>(CollectClasses(parse("rules/x.classes", classes)))) cs.emplace(c.name, c);
    auto comps = std::get<std::vector<ComponentDef>>(CollectComponents(parse("app/jolt.build", build)));
    EXPECT_EQ(comps.size(), 1u);
    auto r = ExpandComponent(comps.at(0), [&](const std::string& n) -> std::optional<ClassDef> {
        auto it = cs.find(n);
        if (it == cs.end()) return std::nullopt;
        return it->second;
    });
    std::map<std::string, TaskDef> out;
    if (auto* e = std::get_if<Error>(&r)) {
        ADD_FAILURE() << e->String();
        return out;
    }
    for (auto& t : std::get<std::vector<TaskDef>>(r)) out.emplace(t.name, t);
    return out;
}

}  // namespace

TEST(DIST006, LocalIsFalseByDefault) {
    auto ts = tasks("task app.image {\n}\n");
    EXPECT_EQ(local(ts.at("app.image")), "false");
}

TEST(DIST006, ATaskBodySetsLocalAsItSetsRequires) {
    auto ts = tasks("task app.image {\n}\n\ntask app.push {\n  local    = true\n  requires = [app.image]\n}\n");
    EXPECT_EQ(local(ts.at("app.push")), "true");
    EXPECT_EQ(local(ts.at("app.image")), "false");
    auto ts2 = tasks("task app.push {\n  local = false\n}\n");
    EXPECT_EQ(local(ts2.at("app.push")), "false");
}

TEST(DIST006, LocalInACaseThatAppliesIsSet) {
    auto ts = tasks(
        "task app.push {\n  switch config.os {\n    case \"linux\" { local = true }\n    default { local = false }\n  }\n}\n\n"
        "task app.other {\n  switch config.os {\n    case \"windows\" { local = true }\n  }\n}\n");
    EXPECT_EQ(local(ts.at("app.push")), "true");
    EXPECT_EQ(local(ts.at("app.other")), "false");
}

TEST(DIST006, ADerivedTaskInheritsLocalFromItsBase) {
    auto ts = tasks(
        "task app.push {\n  local = true\n}\n\ntask app.push_latest : app.push {\n}\n\n"
        "task app.push_cluster : app.push {\n  local = false\n}\n");
    EXPECT_EQ(local(ts.at("app.push_latest")), "true");
    // Its own value replaces the base's.
    EXPECT_EQ(local(ts.at("app.push_cluster")), "false");
}

TEST(DIST006, AClassSetsLocalForTheTasksItGenerates) {
    auto ts = generated("class image {\n  task ${name}.image {\n  }\n\n  task ${name}.push {\n    local = true\n  }\n}\n",
                        "component app {\n  use class.image\n}\n");
    ASSERT_EQ(ts.size(), 2u);
    EXPECT_EQ(local(ts.at("app.push")), "true");
    EXPECT_EQ(local(ts.at("app.image")), "false");
}

TEST(DIST006, AComponentSetsLocalForATaskItGenerates) {
    auto ts = generated("class image {\n  task ${name}.image {\n  }\n\n  task ${name}.push {\n    local = true\n  }\n}\n",
                        "component app {\n  use class.image\n\n  task app.image {\n    local = true\n  }\n\n"
                        "  task app.push {\n    local = false\n  }\n}\n");
    ASSERT_EQ(ts.size(), 2u);
    EXPECT_EQ(local(ts.at("app.image")), "true");
    // The component's value comes after the class's.
    EXPECT_EQ(local(ts.at("app.push")), "false");
}

TEST(DIST006, S03_ALocalValueThatIsntABoolIsAnError) {
    auto ts = tasks("task app.push {\n  local = \"yes\"\n}\n");
    std::string e = local(ts.at("app.push"));
    EXPECT_TRUE(e.starts_with("error: app/jolt.build:2:")) << e;
    EXPECT_NE(e.find("local"), std::string::npos) << e;
    EXPECT_NE(e.find("\"yes\""), std::string::npos) << e;
}

TEST(DIST006, LocalIsSetNotAddedTo) {
    auto ts = tasks("task app.push {\n  local += true\n}\n");
    std::string e = local(ts.at("app.push"));
    EXPECT_TRUE(e.starts_with("error: app/jolt.build:2:")) << e;
    EXPECT_NE(e.find("local"), std::string::npos) << e;
}

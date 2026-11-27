// Expanding components into the tasks of their classes (DSL-010).
#include "dsl/classes.hpp"
#include "dsl/parser.hpp"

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

class Expansion {
public:
    explicit Expansion(const std::string& classes) {
        auto f = parse("rules/x.classes", classes);
        auto cs = CollectClasses(f);
        for (auto& c : std::get<std::vector<ClassDef>>(cs)) classes_.emplace(c.name, c);
    }
    std::variant<std::vector<TaskDef>, Error> Expand(const std::string& build) {
        auto f = parse("net/jolt.build", build);
        auto cs = std::get<std::vector<ComponentDef>>(CollectComponents(f));
        EXPECT_EQ(cs.size(), 1u);
        return ExpandComponent(cs.at(0), [this](const std::string& n) -> std::optional<ClassDef> {
            auto it = classes_.find(n);
            if (it == classes_.end()) return std::nullopt;
            return it->second;
        });
    }

private:
    std::map<std::string, ClassDef> classes_;
};

std::vector<std::string> names(const std::vector<TaskDef>& ts) {
    std::vector<std::string> out;
    for (const auto& t : ts) out.push_back(t.name);
    return out;
}

const char* twoClasses = R"(class lib {
  param sources: list<path>

  task ${name} {
  }

  task ${name}.test {
  }
}

class tidy {
  param sources: list<path>
  param defines: list<string> = []

  task ${name}.tidy {
  }
}
)";

}  // namespace

TEST(DSL010, EachClassAddsItsTasksNamedFromTheComponent) {
    Expansion x(twoClasses);
    auto r = x.Expand("component net {\n  use class.lib\n  use class.tidy\n  sources = []\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << std::get<Error>(r).String();
    const auto& ts = std::get<std::vector<TaskDef>>(r);
    EXPECT_EQ(names(ts), (std::vector<std::string>{"net", "net.test", "net.tidy"}));
    for (const auto& t : ts) {
        EXPECT_EQ(t.file, "net/jolt.build");
        EXPECT_EQ(t.origin, "the component \"net\" in net/jolt.build line 1");
        ASSERT_EQ(t.parts.size(), 1u);
        EXPECT_EQ(t.parts[0].file, "rules/x.classes");
        EXPECT_EQ(t.parts[0].component, "net");
    }
}

TEST(DSL010, AClassGetsTheComponentsValuesAndItsOwnUseBlock) {
    Expansion x(twoClasses);
    auto r = x.Expand("component net {\n  use class.lib\n  use class.tidy { defines += [\"TIDY\"] }\n  sources = []\n  defines = [\"A\"]\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << std::get<Error>(r).String();
    const auto& ts = std::get<std::vector<TaskDef>>(r);
    const auto& tidy = ts.at(2).parts.at(0).params;
    ASSERT_EQ(tidy.size(), 2u);
    EXPECT_EQ(tidy[1].name, "defines");
    ASSERT_EQ(tidy[1].pieces.size(), 2u);
    EXPECT_EQ(tidy[1].pieces[0].op, "=");
    EXPECT_EQ(tidy[1].pieces[1].op, "+=");
    // lib doesn't declare defines, so it gets none of them.
    const auto& lib = ts.at(0).parts.at(0).params;
    ASSERT_EQ(lib.size(), 1u);
    EXPECT_EQ(lib[0].name, "sources");
}

TEST(DSL010, AClassMayUseAnotherClass) {
    Expansion x(R"(class outer {
  use class.inner
}

class inner {
  task ${name}.inner {
  }
}
)");
    auto r = x.Expand("component net {\n  use class.outer\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(names(std::get<std::vector<TaskDef>>(r)), std::vector<std::string>{"net.inner"});
}

TEST(DSL010, ATaskBlockForATaskTheComponentDoesntGenerateIsAnError) {
    Expansion x(twoClasses);
    auto r = x.Expand("component net {\n  use class.lib\n  sources = []\n\n  task net.nope { env += [\"X\"] }\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).String().find("net/jolt.build:5:"), std::string::npos) << std::get<Error>(r).String();
    EXPECT_NE(std::get<Error>(r).String().find("generates no task named \"net.nope\""), std::string::npos);
}

TEST(DSL010, AUseBlockValueItsClassDoesntDeclareIsAnError) {
    Expansion x(twoClasses);
    auto r = x.Expand("component net {\n  use class.lib { defines += [\"X\"] }\n  sources = []\n}\n");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    EXPECT_NE(std::get<Error>(r).String().find("neither the class \"lib\" nor a class it uses declares \"defines\""), std::string::npos)
        << std::get<Error>(r).String();
}

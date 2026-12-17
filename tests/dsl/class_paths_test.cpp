// Relative paths and glob patterns written in a class are relative to the
// recipe directory of the component that applies it (DSL-010 rule 10), on
// every way a class's expression is evaluated: param defaults and the
// values of a class's use class blocks, its task blocks' values, use
// blocks, export blocks, file blocks and switches, a class it uses, and
// requires entries. Errors and jolt inspect still name the class's file
// (DSL-002, ENGINE-009).
#include "dsl/classes.hpp"
#include "files/paths.hpp"
#include "dsl/parser.hpp"
#include "dsl/rules.hpp"
#include "dsl/task.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <memory>
#include <string>
#include <vector>

using namespace jolt::dsl;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

namespace {

const char* rulesText = R"(rule r {
  param sources: list<path> = []
  param incs: list<path> = [] per_file
  param defs: list<string> = [] per_file
  export headers {
    incpaths: list<path> = []
  }
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.o"]
      run     = ["cc", s] + incs + defs
    }
  }
}

rule gen {
  job {
    outputs = ["gen/"]
    run     = ["gen"]
  }
  provide incs += outputs("gen/")
}
)";

// A workspace on disk, for glob, with the recipes of a test: classes in
// rules/ (and elsewhere), components and tasks in their recipes.
class Workspace {
public:
    Workspace() {
        root_ = filepath::Join(gos::TempDir(), "jolt-class-paths-test-" + std::to_string(gos::Getpid()) + "-" +
                                                   ::testing::UnitTest::GetInstance()->current_test_info()->name())
                    .str();
        (void)gos::RemoveAll(root_);
        for (const char* f : {"net/src/a.cpp", "net/src/b.cpp", "rules/src/ignored.cpp", "lib/src/ignored.cpp", "app/src/ignored.cpp"}) {
            (void)gos::MkdirAll(filepath::Dir(filepath::Join(root_, f)), 0777);
            (void)gos::WriteFile(filepath::Join(root_, f), "x", 0666);
        }
        config_.name = "linux";
        config_.attrs["os"] = Value::String("linux");
        add("rules/r.rules", rulesText);
    }
    ~Workspace() { (void)gos::RemoveAll(root_); }

    void add(const std::string& path, const std::string& text) {
        ParseResult r = Parse(SourceFile{path, text, KindOf(path)});
        ASSERT_FALSE(r.error) << r.error->String();
        auto f = std::make_shared<const File>(std::move(*r.file));
        files_.push_back(f);
        switch (KindOf(path)) {
        case FileKind::rules: {
            auto rf = CollectRules(f);
            ASSERT_TRUE(std::holds_alternative<RuleFile>(rf)) << std::get<Error>(rf).String();
            for (auto& d : std::get<RuleFile>(rf).rules) rules_.push_back(d);
            break;
        }
        case FileKind::classes: {
            auto cs = CollectClasses(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<ClassDef>>(cs)) << std::get<Error>(cs).String();
            for (auto& c : std::get<std::vector<ClassDef>>(cs)) classes_.push_back(c);
            break;
        }
        default: {
            auto ts = CollectTasks(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(ts)) << std::get<Error>(ts).String();
            for (auto& t : std::get<std::vector<TaskDef>>(ts)) tasks_.push_back(t);
            auto cs = CollectComponents(f);
            ASSERT_TRUE(std::holds_alternative<std::vector<ComponentDef>>(cs)) << std::get<Error>(cs).String();
            for (auto& c : std::get<std::vector<ComponentDef>>(cs)) components_.push_back(c);
        }
        }
    }

    // A task of the recipes, with its base's parts first, or one a
    // component generates.
    TaskDef Task(const std::string& name) {
        for (const auto& c : components_) {
            auto ts = ExpandComponent(c, [this](const std::string& n) -> std::optional<ClassDef> {
                for (const auto& d : classes_) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            });
            if (auto* e = std::get_if<Error>(&ts)) {
                ADD_FAILURE() << e->String();
                continue;
            }
            for (const auto& t : std::get<std::vector<TaskDef>>(ts)) {
                if (t.name == name) return t;
            }
        }
        for (const auto& t : tasks_) {
            if (t.name != name) continue;
            if (t.base.empty()) return t;
            return Inherit(t, Task(t.base));
        }
        ADD_FAILURE() << "no task " << name;
        return {};
    }

    std::variant<TaskEvaluation, Error> Evaluate(const std::string& name) {
        TaskDef t = Task(name);
        return EvaluateTask(
            t, {}, config_,
            [this](const std::string& n) -> std::optional<RuleDef> {
                for (const auto& d : rules_) {
                    if (d.name == n) return d;
                }
                return std::nullopt;
            },
            [](const std::string&) -> std::optional<HostDef> { return std::nullopt; }, EvalContext(t.file, root_), Value::Map({}),
            name + "/", [](const std::string&) -> std::optional<PresetDef> { return std::nullopt; }, /*inspect=*/true);
    }

    TaskEvaluation Ok(const std::string& name) {
        auto r = Evaluate(name);
        if (auto* e = std::get_if<Error>(&r)) {
            ADD_FAILURE() << e->String();
            return {};
        }
        return std::get<TaskEvaluation>(r);
    }

    // The task's requires entries, each bound to the params of the task it
    // names, as the session binds them (DSL-007).
    std::vector<BoundParams> Required(const std::string& name) {
        TaskDef t = Task(name);
        std::vector<BoundParams> out;
        auto deps = EvaluateRequires(t, {}, config_, EvalContext(t.file, root_));
        if (auto* e = std::get_if<Error>(&deps)) {
            ADD_FAILURE() << e->String();
            return out;
        }
        for (const auto& d : std::get<std::vector<DepRef>>(deps)) {
            auto bound = BindParams(Task(d.task), d.bindings, config_, EvalContext(t.file, root_));
            if (auto* e = std::get_if<Error>(&bound)) {
                ADD_FAILURE() << e->String();
                continue;
            }
            out.push_back(std::get<BoundParams>(bound));
        }
        return out;
    }

private:
    std::string root_;
    Config config_;
    std::vector<std::shared_ptr<const File>> files_;
    std::vector<RuleDef> rules_;
    std::vector<ClassDef> classes_;
    std::vector<TaskDef> tasks_;
    std::vector<ComponentDef> components_;
};

Value paths(const std::vector<std::string>& ps) {
    std::vector<Value> out;
    for (const auto& p : ps) out.push_back(Value::Path(p));
    return Value::List(std::move(out));
}

Value valueOf(const TaskEvaluation& e, const std::string& name) {
    auto it = e.values.find(name);
    return it == e.values.end() ? Value::String("(no value " + name + ")") : it->second;
}

const RuleParamValue* param(const TaskEvaluation& e, const std::string& rule, const std::string& name) {
    for (const auto& r : e.rule_params) {
        if (r.rule != rule) continue;
        for (const auto& p : r.params) {
            if (p.name == name) return &p;
        }
    }
    return nullptr;
}

// The per-file value of a param for a source, as jolt inspect lists it.
const PerFileValue* perFile(const TaskEvaluation& e, const std::string& source, const std::string& name) {
    for (const auto& pf : e.per_file) {
        if (pf.source.text != source) continue;
        for (const auto& p : pf.params) {
            if (p.name == name) return &p;
        }
    }
    return nullptr;
}

const char* netBuild = "component net {\n  use class.c\n}\n";

}  // namespace

// A param default's glob (DSL-010-S11), and a string a list<path> param's
// default converts, in a class in rules/ that a component in net/ applies.
TEST(DSL010, AParamDefaultsPathsAndGlobsAreRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  param srcs: list<path> = glob("src/*.cpp")
  param incs: list<path> = ["include"]

  task ${name}.x {
    use rule.r
    r.sources = srcs
    r.incs    = incs
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.x");
    EXPECT_EQ(valueOf(e, "r.sources"), paths({"net/src/a.cpp", "net/src/b.cpp"}));
    EXPECT_EQ(valueOf(e, "r.incs"), paths({"net/include"}));
}

// The class's values, with jolt inspect naming the class's file and line
// for them (ENGINE-009).
TEST(DSL010, ATaskBlocksValuesInAClassAreRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    use rule.r
    r.sources = ["src/a.cpp"]
    r.sources += glob("src/b*.cpp")
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.x");
    EXPECT_EQ(valueOf(e, "r.sources"), paths({"net/src/a.cpp", "net/src/b.cpp"}));
    const auto* sources = param(e, "r", "r.sources");
    ASSERT_TRUE(sources);
    EXPECT_EQ(sources->origin.kind, "class");
    EXPECT_EQ(sources->origin.name, "c");
    EXPECT_EQ(sources->origin.file, "rules/c.classes");
    EXPECT_EQ(sources->origin.pos.line, 5);
}

// A use block's values in a class are read when its rule runs, after the
// component's own task block for the task (DSL-010 rule 6), which keeps its
// own file's directory.
TEST(DSL010, AUseBlockInAClassIsRelativeToTheComponentAlsoAfterTheComponentsTaskBlock) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    use rule.r {
      sources = ["src/a.cpp"]
      incs    = ["include"]
    }
  }
}
)");
    ws.add("net/jolt.build", "component net {\n  use class.c\n\n  task net.x {\n    r.defs += [\"NET\"]\n  }\n}\n");
    auto e = ws.Ok("net.x");
    const auto* sources = param(e, "r", "r.sources");
    ASSERT_TRUE(sources);
    EXPECT_EQ(sources->value, paths({"net/src/a.cpp"}));
    EXPECT_EQ(sources->origin.kind, "use_block");
    EXPECT_EQ(sources->origin.file, "rules/c.classes");
    const auto* incs = param(e, "r", "r.incs");
    ASSERT_TRUE(incs);
    EXPECT_EQ(incs->value, paths({"net/include"}));
}

TEST(DSL010, AComponentsTaskBlockForAGeneratedTaskIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", "class c {\n  task ${name}.x {\n    use rule.r\n    r.sources = [\"src/a.cpp\"]\n  }\n}\n");
    ws.add("net/jolt.build", "component net {\n  use class.c\n\n  task net.x {\n    r.sources += glob(\"src/b*.cpp\")\n  }\n}\n");
    auto e = ws.Ok("net.x");
    EXPECT_EQ(valueOf(e, "r.sources"), paths({"net/src/a.cpp", "net/src/b.cpp"}));
}

// DSL-010-S12: a class's export block, its strings typed by the rule's
// export of the artifact.
TEST(DSL010, AnExportBlockInAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    use rule.r
    export headers {
      incpaths += ["include/"]
    }
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.x");
    ASSERT_TRUE(e.exports.contains("headers"));
    EXPECT_EQ(e.exports.at("headers").at("incpaths"), paths({"net/include"}));
}

// A file block's pattern is relative to the generated task's recipe
// directory, the component's (DSL-012), and so are its values.
TEST(DSL010, AFileBlockInAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    use rule.r
    r.sources = glob("src/*.cpp")

    file "src/a.cpp" {
      r.incs += ["include"]
    }
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.x");
    const auto* incs = perFile(e, "net/src/a.cpp", "r.incs");
    ASSERT_TRUE(incs);
    EXPECT_EQ(incs->value, paths({"net/include"}));
    EXPECT_EQ(incs->file, "rules/c.classes");
    EXPECT_EQ(perFile(e, "net/src/b.cpp", "r.incs"), nullptr);
}

// A file block's value that reads a result is read when the rule needs it
// (DSL-008), still relative to the component.
TEST(DSL010, AFileBlockValueReadingAResultInAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    g = use rule.gen
    use rule.r
    r.sources = ["src/a.cpp"]

    file "src/a.cpp" {
      r.incs += g.incs + ["include"]
    }
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.x");
    const auto* incs = perFile(e, "net/src/a.cpp", "r.incs");
    ASSERT_TRUE(incs);
    ASSERT_EQ(incs->value.items.size(), 2u) << incs->value.String();
    EXPECT_FALSE(incs->value.items[0].producer.empty()) << incs->value.String();  // the generated directory
    EXPECT_EQ(incs->value.items[1], Value::Path("net/include"));
}

// The values in a case of a switch in a class, in a task block and around
// one (DSL-013).
TEST(DSL010, ASwitchInAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("rules/c.classes", R"(class c {
  task ${name}.x {
    use rule.r
    switch config.os {
      case "linux" {
        r.sources = ["src/a.cpp"]
      }
      default {
        r.sources = []
      }
    }
  }

  switch config.os {
    case "linux" {
      task ${name}.linux {
        use rule.r
        r.sources = glob("src/b*.cpp")
      }
    }
  }
}
)");
    ws.add("net/jolt.build", netBuild);
    EXPECT_EQ(valueOf(ws.Ok("net.x"), "r.sources"), paths({"net/src/a.cpp"}));
    EXPECT_EQ(valueOf(ws.Ok("net.linux"), "r.sources"), paths({"net/src/b.cpp"}));
}

// A class that another class uses, in a file in another directory: its
// defaults, and the values of the use class block of the class that uses
// it, are relative to the component too.
TEST(DSL010, AClassUsedByAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("lib/inner.classes", R"(class inner {
  param more: list<path> = []
  param incs: list<path> = ["include"]

  task ${name}.inner {
    use rule.r
    r.sources = glob("src/b*.cpp") + more
    r.incs    = incs
  }
}
)");
    ws.add("rules/c.classes", "class c {\n  use class.inner {\n    more += [\"src/a.cpp\"]\n  }\n}\n");
    ws.add("net/jolt.build", netBuild);
    auto e = ws.Ok("net.inner");
    EXPECT_EQ(valueOf(e, "r.sources"), paths({"net/src/b.cpp", "net/src/a.cpp"}));
    EXPECT_EQ(valueOf(e, "r.incs"), paths({"net/include"}));
}

// A value bound in a requires entry of a class is converted to the type of
// the required task's param where it is written (DSL-007).
TEST(DSL010, ARequiresBindingInAClassIsRelativeToTheComponent) {
    Workspace ws;
    ws.add("tools/jolt.build", "task tool {\n  param dir: path = \".\"\n}\n");
    ws.add("rules/c.classes", "class c {\n  task ${name}.x {\n    requires = [tool { dir = \"src\" }]\n  }\n}\n");
    ws.add("net/jolt.build", netBuild);
    auto bound = ws.Required("net.x");
    ASSERT_EQ(bound.size(), 1u);
    ASSERT_EQ(bound[0].size(), 1u);
    EXPECT_EQ(bound[0][0].second, Value::Path("net/src"));
}

// A task inheriting a generated task keeps the class's values relative to
// the base task's recipe directory, the component's (DSL-019 rule 7), and
// its own relative to its own.
TEST(DSL010, AnInheritedClassValueStaysRelativeToItsComponent) {
    Workspace ws;
    ws.add("rules/c.classes", "class c {\n  task ${name}.x {\n    use rule.r\n    r.sources = [\"src/a.cpp\"]\n  }\n}\n");
    ws.add("net/jolt.build", netBuild);
    ws.add("app/jolt.build", "task app.x : net.x {\n  r.incs = [\"include\"]\n}\n");
    auto e = ws.Ok("app.x");
    EXPECT_EQ(valueOf(e, "r.sources"), paths({"net/src/a.cpp"}));
    EXPECT_EQ(valueOf(e, "r.incs"), paths({"app/include"}));
}

// An error in a class's expression names the class's file and line, not
// the component's (DSL-002).
TEST(DSL010, AnErrorInAClassesPathNamesTheClassesFile) {
    Workspace ws;
    ws.add("rules/c.classes", "class c {\n  task ${name}.x {\n    use rule.r\n    r.sources = [\"../../a.cpp\"]\n  }\n}\n");
    ws.add("net/jolt.build", netBuild);
    auto r = ws.Evaluate("net.x");
    ASSERT_TRUE(std::holds_alternative<Error>(r));
    const Error& err = std::get<Error>(r);
    EXPECT_EQ(err.path, "rules/c.classes") << err.String();
    EXPECT_EQ(err.pos.line, 4) << err.String();
    EXPECT_NE(err.message.find("outside the workspace"), std::string::npos) << err.String();
}

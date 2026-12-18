// Class params of type list<task> (DSL-038): their type, their values as
// requires lists, a class's for each over them, and the requires entries
// they become. Scenario tests are in tests/acceptance/task_list_test.cpp.
#include "dsl/classes.hpp"
#include "dsl/eval.hpp"
#include "dsl/format.hpp"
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

const ValueType taskList = ValueType::ListOf(ValueType::Of(ValueType::Kind::task));

// The value of x in a task block, evaluated with the expected type.
struct Parsed {
    std::shared_ptr<const File> file;
    std::variant<Value, EvalError> result;
};
Parsed eval(const std::string& text, const Scope& scope, std::optional<ValueType> expected) {
    auto f = parse("net/jolt.build", "task t {\n  x = " + text + "\n}\n");
    return Parsed{f, Evaluate(*f->stmts[0].body->stmts[0].value, scope, EvalContext("net/jolt.build"), expected)};
}

std::string errorOf(const std::variant<Value, EvalError>& r) {
    if (auto* e = std::get_if<EvalError>(&r)) return e->String();
    return "(no error: " + std::get<Value>(r).String() + ")";
}

Type typeOf(const std::string& written) {
    auto f = parse("rules/x.classes", "class c {\n  param p: " + written + "\n}\n");
    return f->stmts[0].body->stmts[0].type;
}

class Expansion {
public:
    explicit Expansion(const std::string& classes) {
        file_ = parse("rules/x.classes", classes);
        auto cs = CollectClasses(file_);
        for (auto& c : std::get<std::vector<ClassDef>>(cs)) classes_.emplace(c.name, c);
    }
    std::variant<std::vector<TaskDef>, Error> Expand(const std::string& build) {
        build_ = parse("net/jolt.build", build);
        auto cs = std::get<std::vector<ComponentDef>>(CollectComponents(build_));
        EXPECT_EQ(cs.size(), 1u);
        return ExpandComponent(cs.at(0), [this](const std::string& n) -> std::optional<ClassDef> {
            auto it = classes_.find(n);
            if (it == classes_.end()) return std::nullopt;
            return it->second;
        });
    }

private:
    std::shared_ptr<const File> file_, build_;
    std::map<std::string, ClassDef> classes_;
};

std::vector<std::string> names(const std::vector<TaskDef>& ts) {
    std::vector<std::string> out;
    for (const auto& t : ts) out.push_back(t.name);
    return out;
}

std::string errorOf(const std::variant<std::vector<TaskDef>, Error>& r) {
    if (auto* e = std::get_if<Error>(&r)) return e->String();
    return "(no error)";
}

const char* depsClass = R"(class lib {
  param deps: list<task> = []

  task ${name} {
    requires = [${name}.gen] + deps
  }

  task ${name}.gen {
  }

  for each d in deps {
    task ${name}.links.${d.name} {
    }
  }
}
)";

}  // namespace

// ---- rule 1 and 6: the type

TEST(DSL038, ListOfTaskIsATypeOfClassParams) {
    auto t = TypeFromAst(typeOf("list<task>"), "rules/x.classes", "deps", false, false, true);
    ASSERT_TRUE(std::holds_alternative<ValueType>(t)) << std::get<EvalError>(t).String();
    EXPECT_EQ(std::get<ValueType>(t).String(), "list<task>");
    EXPECT_TRUE(IsTaskList(std::get<ValueType>(t)));
}

TEST(DSL038, ListOfTaskElsewhereIsAnErrorNamingTheParam) {
    for (bool rule : {false, true}) {
        auto t = TypeFromAst(typeOf("list<task>"), "rules/x.rules", "deps", rule, true);
        ASSERT_TRUE(std::holds_alternative<EvalError>(t));
        const std::string e = std::get<EvalError>(t).String();
        EXPECT_NE(e.find("rules/x.rules:2:"), std::string::npos) << e;
        EXPECT_NE(e.find("\"deps\""), std::string::npos) << e;
        EXPECT_NE(e.find("list<task> is a type of class params only"), std::string::npos) << e;
    }
}

TEST(DSL038, TaskIsntATypeOnItsOwnNorAMapsValueType) {
    for (const char* written : {"task", "map<string, task>"}) {
        auto t = TypeFromAst(typeOf(written), "rules/x.classes", "deps", false, false, true);
        ASSERT_TRUE(std::holds_alternative<EvalError>(t)) << written;
        EXPECT_NE(std::get<EvalError>(t).String().find("task isn't a type on its own"), std::string::npos) << std::get<EvalError>(t).String();
    }
}

TEST(DSL038, AClassThatDeclaresListOfTaskExpands) {
    Expansion x("class lib {\n  param deps: list<task> = []\n\n  task ${name} {\n    requires = deps\n  }\n}\n");
    auto r = x.Expand("component net {\n  use class.lib\n  deps = [zlib]\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << errorOf(r);
}

// ---- rule 2: values written as requires lists

TEST(DSL038, EntriesAreTaskReferencesNotReads) {
    Scope scope;
    scope.Set("name", Value::String("net"));
    auto p = eval("[zlib, codegen@exec, private openssl, net.core { shared = true }, ${name}.gen]", scope, taskList);
    ASSERT_TRUE(std::holds_alternative<Value>(p.result)) << errorOf(p.result);
    const Value& v = std::get<Value>(p.result);
    ASSERT_EQ(v.items.size(), 5u);
    EXPECT_EQ(v.TypeName(), "list<task>");
    EXPECT_EQ(v.items[0].String(), "zlib");
    EXPECT_EQ(v.items[1].String(), "codegen@exec");
    EXPECT_EQ(v.items[2].String(), "private openssl");
    EXPECT_EQ(v.items[3].String(), "net.core { shared = true }");
    EXPECT_EQ(v.items[4].String(), "net.gen");
    auto [file, pos] = TaskSite(v.items[2]);
    EXPECT_EQ(file, "net/jolt.build");
    EXPECT_EQ(pos.line, 2);
    EXPECT_EQ(pos.col, 28);
}

TEST(DSL038, PlusJoinsAParamAndAListWrittenInPlace) {
    Scope scope;
    auto deps = eval("[zlib]", Scope(), taskList);
    scope.Set("deps", std::get<Value>(deps.result));
    auto p = eval("[gen] + deps", scope, taskList);
    ASSERT_TRUE(std::holds_alternative<Value>(p.result)) << errorOf(p.result);
    EXPECT_EQ(std::get<Value>(p.result).String(), "[gen, zlib]");
}

TEST(DSL038, AStringWhereATaskIsExpectedIsATypeError) {
    auto p = eval("[\"zlib\"]", Scope(), taskList);
    EXPECT_NE(errorOf(p.result).find("expected list<task>, found list<string>"), std::string::npos) << errorOf(p.result);
}

TEST(DSL038, AListOfTaskWhereAnotherTypeIsExpectedIsATypeError) {
    Scope scope;
    scope.Set("deps", std::get<Value>(eval("[zlib]", Scope(), taskList).result));
    scope.Set("none_yet", std::get<Value>(eval("[]", Scope(), taskList).result));
    const ValueType strings = ValueType::ListOf(ValueType::Of(ValueType::Kind::string));
    for (const char* name : {"deps", "none_yet"}) {
        auto p = eval(name, scope, strings);
        EXPECT_NE(errorOf(p.result).find("expected list<string>, found list<task>"), std::string::npos) << name << ": " << errorOf(p.result);
    }
}

// ---- rule 4 and 6: members

TEST(DSL038, AnEntryHasNameConfigPrivateAndParams) {
    Scope scope;
    scope.Set("deps", std::get<Value>(eval("[zlib, private codegen@exec { mode = \"fast\", level = 2 }]", Scope(), taskList).result));
    auto q = eval("[for d in deps: d.config == none ? d.name : \"${d.name}@${d.config}\"]", scope, std::nullopt);
    ASSERT_TRUE(std::holds_alternative<Value>(q.result)) << errorOf(q.result);
    EXPECT_EQ(std::get<Value>(q.result).String(), "[\"zlib\", \"codegen@exec\"]");
    auto r = eval("[for d in deps if d.private: d.params]", scope, std::nullopt);
    ASSERT_TRUE(std::holds_alternative<Value>(r.result)) << errorOf(r.result);
    EXPECT_EQ(std::get<Value>(r.result).String(), "[{ level = \"2\", mode = \"fast\" }]");
    auto s = eval("[for d in deps if !d.private: d.params]", scope, std::nullopt);
    ASSERT_TRUE(std::holds_alternative<Value>(s.result)) << errorOf(s.result);
    EXPECT_EQ(std::get<Value>(s.result).String(), "[{}]");
}

TEST(DSL038, AnEntryInAStringSaysToUseItsName) {
    Scope scope;
    scope.Set("deps", std::get<Value>(eval("[zlib]", Scope(), taskList).result));
    auto p = eval("[for d in deps: \"${d}\"]", scope, std::nullopt);
    EXPECT_NE(errorOf(p.result).find("use its name, as ${d.name}"), std::string::npos) << errorOf(p.result);
}

TEST(DSL038, AnotherMemberIsAnErrorNamingItAndTheMembers) {
    Scope scope;
    scope.Set("deps", std::get<Value>(eval("[zlib]", Scope(), taskList).result));
    auto p = eval("[for d in deps: d.headers]", scope, std::nullopt);
    const std::string e = errorOf(p.result);
    EXPECT_NE(e.find("net/jolt.build:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("no member \"headers\"; its members are name, config, private and params"), std::string::npos) << e;
}

// ---- rule 3: requires

TEST(DSL038, RequiresGetsTheEntriesAsIfWrittenThere) {
    Expansion x(depsClass);
    auto r = x.Expand("component net {\n  use class.lib\n  deps = [zlib { shared = true }, private codegen@exec]\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << errorOf(r);
    const TaskDef& net = std::get<std::vector<TaskDef>>(r).at(0);
    ASSERT_EQ(net.name, "net");
    Config config;
    config.name = "linux";
    auto deps = EvaluateRequires(net, {}, config, EvalContext(net.file));
    ASSERT_TRUE(std::holds_alternative<std::vector<DepRef>>(deps)) << std::get<Error>(deps).String();
    const auto& d = std::get<std::vector<DepRef>>(deps);
    ASSERT_EQ(d.size(), 3u);
    EXPECT_EQ(d[0].task, "net.gen");
    EXPECT_EQ(d[0].file, "rules/x.classes");
    EXPECT_TRUE(d[0].via_file.empty());
    EXPECT_EQ(d[1].task, "zlib");
    ASSERT_EQ(d[1].bindings.size(), 1u);
    EXPECT_EQ(d[1].bindings[0].name, "shared");
    EXPECT_EQ(std::get<Value>(d[1].bindings[0].value), Value::Bool(true));
    EXPECT_FALSE(d[1].private_);
    // Where it is written, and the requires line that used it.
    EXPECT_EQ(d[1].file, "net/jolt.build");
    EXPECT_EQ(d[1].pos.line, 3);
    EXPECT_EQ(d[1].via_file, "rules/x.classes");
    EXPECT_EQ(d[1].via_pos.line, 5);
    EXPECT_EQ(d[2].task, "codegen");
    EXPECT_TRUE(d[2].exec);
    EXPECT_TRUE(d[2].private_);
}

TEST(DSL038, TheDefaultAndAUseClassBlockGiveEntries) {
    Expansion x("class lib {\n  param deps: list<task> = [base]\n\n  task ${name} {\n    requires = deps\n  }\n}\n");
    auto r = x.Expand("component net {\n  use class.lib { deps += [openssl] }\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << errorOf(r);
    Config config;
    auto deps = EvaluateRequires(std::get<std::vector<TaskDef>>(r).at(0), {}, config, EvalContext("net/jolt.build"));
    ASSERT_TRUE(std::holds_alternative<std::vector<DepRef>>(deps)) << std::get<Error>(deps).String();
    const auto& d = std::get<std::vector<DepRef>>(deps);
    ASSERT_EQ(d.size(), 1u);  // += adds to the component's value, which it doesn't set: the default isn't kept
    EXPECT_EQ(d[0].task, "openssl");
    EXPECT_EQ(d[0].file, "net/jolt.build");
    auto r2 = x.Expand("component net {\n  use class.lib\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r2)) << errorOf(r2);
    auto deps2 = EvaluateRequires(std::get<std::vector<TaskDef>>(r2).at(0), {}, config, EvalContext("net/jolt.build"));
    ASSERT_TRUE(std::holds_alternative<std::vector<DepRef>>(deps2)) << std::get<Error>(deps2).String();
    ASSERT_EQ(std::get<std::vector<DepRef>>(deps2).size(), 1u);
    EXPECT_EQ(std::get<std::vector<DepRef>>(deps2)[0].task, "base");
    EXPECT_EQ(std::get<std::vector<DepRef>>(deps2)[0].file, "rules/x.classes");
    EXPECT_EQ(std::get<std::vector<DepRef>>(deps2)[0].pos.line, 2);
}

// ---- rule 4: for each

TEST(DSL038, ForEachGeneratesATaskPerEntry) {
    Expansion x(depsClass);
    auto r = x.Expand("component net {\n  use class.lib\n  deps = [zlib, private openssl@exec]\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << errorOf(r);
    const auto& ts = std::get<std::vector<TaskDef>>(r);
    EXPECT_EQ(names(ts), (std::vector<std::string>{"net", "net.gen", "net.links.zlib", "net.links.openssl"}));
    // Its body reads the element as d.
    const auto& vars = ts.at(3).parts.at(0).loop_vars;
    ASSERT_EQ(vars.size(), 1u);
    EXPECT_EQ(vars[0].first, "d");
    EXPECT_EQ(vars[0].second.String(), "private openssl@exec");
    auto values = PartValues(ts.at(3).parts.at(0), nullptr, EvalContext("rules/x.classes"));
    using Names = std::vector<std::pair<std::string, Value>>;
    ASSERT_TRUE(std::holds_alternative<Names>(values)) << std::get<Error>(values).String();
    EXPECT_EQ(std::get<Names>(values).back().first, "d");
}

TEST(DSL038, TwoIterationsGeneratingOneNameIsAnError) {
    Expansion x(depsClass);
    auto r = x.Expand("component net {\n  use class.lib\n  deps = [zlib, zlib { shared = true }]\n}\n");
    const std::string e = errorOf(r);
    EXPECT_NE(e.find("generates the task \"net.links.zlib\" twice"), std::string::npos) << e;
}

TEST(DSL038, ForEachInAClassNeedsAListOfTask) {
    Expansion x("class lib {\n  param names: list<string> = [\"a\"]\n\n  for each d in names {\n    task ${name}.${d} {\n    }\n  }\n}\n");
    const std::string e = errorOf(x.Expand("component net {\n  use class.lib\n}\n"));
    EXPECT_NE(e.find("rules/x.classes:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("iterates over a list<task>, found list<string>"), std::string::npos) << e;
}

TEST(DSL038, ForEachHoldsTaskBlocksAndSwitches) {
    Expansion x("class lib {\n  param deps: list<task> = []\n\n  for each d in deps {\n    switch d.private {\n      case true {\n        task ${name}.p.${d.name} {\n        }\n      }\n      default {\n        task ${name}.${d.name} {\n        }\n      }\n    }\n  }\n}\n");
    auto r = x.Expand("component net {\n  use class.lib\n  deps = [zlib, private openssl]\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::vector<TaskDef>>(r)) << errorOf(r);
    const auto& ts = std::get<std::vector<TaskDef>>(r);
    ASSERT_EQ(names(ts), (std::vector<std::string>{"net.p.zlib", "net.zlib", "net.p.openssl", "net.openssl"}));
    Config config;
    config.name = "linux";
    std::vector<bool> exists;
    for (const auto& t : ts) {
        auto h = GuardsHold(t.guards, config, EvalContext("rules/x.classes"));
        ASSERT_TRUE(std::holds_alternative<bool>(h)) << std::get<Error>(h).String();
        exists.push_back(std::get<bool>(h));
    }
    EXPECT_EQ(exists, (std::vector<bool>{false, true, true, false}));

    Expansion y("class lib {\n  param deps: list<task> = []\n\n  for each d in deps {\n    param x: int = 1\n  }\n}\n");
    const std::string e = errorOf(y.Expand("component net {\n  use class.lib\n  deps = [zlib]\n}\n"));
    EXPECT_NE(e.find("a for each in a class holds task blocks and switches of task blocks"), std::string::npos) << e;
}

TEST(DSL038, ForEachOverAValueSetInASwitchIsAnError) {
    Expansion x(depsClass);
    const std::string e = errorOf(x.Expand("component net {\n  use class.lib\n  switch config.os {\n    case \"linux\" {\n      deps = [zlib]\n    }\n  }\n}\n"));
    EXPECT_NE(e.find("net/jolt.build:5:"), std::string::npos) << e;
    EXPECT_NE(e.find("set in a case of a switch"), std::string::npos) << e;
}

// ---- rule 7: jolt fmt

TEST(DSL038, FmtWritesAListOfTaskAsARequiresList) {
    const std::string canonical = "component net {\n  use class.lib\n  deps = [zlib, codegen@exec, private openssl, net.core { shared = true }]\n}\n";
    auto r = Format(SourceFile{"net/jolt.build", "component net {\n  use class.lib\n  deps = [ zlib,codegen@exec,  private openssl, net.core {shared=true} ]\n}\n", FileKind::build});
    ASSERT_TRUE(std::holds_alternative<std::string>(r)) << std::get<SyntaxError>(r).String();
    EXPECT_EQ(std::get<std::string>(r), canonical);
    auto again = Format(SourceFile{"net/jolt.build", canonical, FileKind::build});
    ASSERT_TRUE(std::holds_alternative<std::string>(again));
    EXPECT_EQ(std::get<std::string>(again), canonical);
}

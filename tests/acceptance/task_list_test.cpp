// A class's params of type list<task> (DSL-038): a component gives the
// tasks its class generates their dependencies.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The Background's class, with rules of the test's own that show what their
// jobs read: a library exporting its include directories, and an executable
// whose job gets those of its dependencies (DSL-009).
const char* classes = R"(class cxx_component {
  param sources: list<path>
  param deps: list<task> = []

  task ${name} {
    use rule.library
    requires        = deps
    library.headers = sources
  }

  task ${name}.test {
    use rule.executable
    requires = [${name}] + deps
  }
}
)";

const char* rules = R"(rule library {
  param headers: list<path> = []
  param incpaths: list<path> = []
  param defines: list<string> = []
  job {
    inputs  = headers
    outputs = ["lib.a"]
    run     = ["ar", "${out}/lib.a"] + defines
  }
  export headers { incpaths = incpaths }
  export archive { files = outputs(".a") }
}

rule executable {
  job {
    outputs = ["app"]
    run     = ["cc", "-o", "${out}/app"] + deps.headers.incpaths
  }
}

rule link_check {
  param target: string
  job {
    outputs = ["${target}.ok"]
    run     = ["check", target]
  }
}

rule notes {
  param names: list<string> = []
  job {
    outputs = ["notes"]
    run     = ["notes"] + names
  }
}
)";

const char* tasks = R"(task zlib {
  param shared: bool = false
  use rule.library
  library.incpaths = ["zlib/include"]
}

task openssl {
  use rule.library
  library.incpaths = ["openssl/include"]
}

task codegen {
  param os: string = config.os
}
)";

class TaskListTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "tasklist-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("rules/cxx.classes", classes);
        write("rules/test.rules", rules);
        write("jolt.build", tasks);
        write("net/src/net.h", "");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The component, with its deps if given, written as jolt fmt writes it.
    void net(const std::string& deps) {
        write("net/jolt.build", "component net {\n  use class.cxx_component\n  sources = glob(\"src/*.h\")\n" +
                                    (deps.empty() ? std::string() : "  deps    = " + deps + "\n") + "}\n");
    }
    SessionOptions options() const {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = Join(Dir(ws), "cache");
        o.run_jobs = false;  // evaluation only
        return o;
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o = options();
        o.requests = std::move(requests);
        return RunSession(o);
    }
    template <class R>
    static std::string errors(const R& r) {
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
    static std::string args(const SessionResult& r, const std::string& name) {
        const InstanceInfo* i = instance(r, name);
        if (!i || i->jobs.empty()) return "(no job of " + name + ")";
        std::string s;
        for (const auto& a : i->jobs[0].run) s += a.String() + " ";
        return s;
    }
    // The requires entries of an instance as jolt inspect shows them.
    std::vector<std::string> inspected(const std::string& request) {
        auto r = InspectTask(options(), request, InspectLevel::instance);
        EXPECT_EQ(r.exit_code, 0) << errors(r);
        std::vector<std::string> out;
        if (!r.inspection) return out;
        for (const auto& d : r.inspection->deps) out.push_back((d.private_ ? "private " : "") + d.instance);
        return out;
    }
};

}  // namespace

TEST_F(TaskListTest, DSL038_S01_AComponentsDependenciesBecomeRequiresEntriesOfTheGeneratedTasks) {
    net("[zlib, private openssl]");
    EXPECT_EQ(inspected("net"), (std::vector<std::string>{"zlib@linux-amd64-gcc", "private openssl@linux-amd64-gcc"}));
    EXPECT_EQ(inspected("net.test"),
              (std::vector<std::string>{"net@linux-amd64-gcc", "zlib@linux-amd64-gcc", "private openssl@linux-amd64-gcc"}));
    // A task that requires net sees zlib's headers but not openssl's.
    write("app/jolt.build", "task app {\n  requires = [net]\n  use rule.executable\n}\n");
    auto r = run({"app", "net.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const std::string app = args(r, "app@linux-amd64-gcc");
    EXPECT_NE(app.find("path:zlib/include"), std::string::npos) << app;
    EXPECT_EQ(app.find("openssl"), std::string::npos) << app;
    // net.test requires openssl itself, privately: it sees its headers.
    const std::string test = args(r, "net.test@linux-amd64-gcc");
    EXPECT_NE(test.find("path:openssl/include"), std::string::npos) << test;
}

TEST_F(TaskListTest, DSL038_S02_AnEntryKeepsItsConfigurationAndBindings) {
    net("[codegen@exec, zlib { shared = true }]");
    auto r = run({"net@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // As if the entries were written in net's requires.
    write("same/jolt.build", "task same {\n  requires = [codegen@exec, zlib { shared = true }]\n}\n");
    auto same = run({"same@linux-amd64-gcc"});
    ASSERT_EQ(same.exit_code, 0) << errors(same);
    ASSERT_NE(instance(r, "net@linux-amd64-gcc"), nullptr);
    ASSERT_NE(instance(same, "same@linux-amd64-gcc"), nullptr);
    EXPECT_EQ(instance(r, "net@linux-amd64-gcc")->deps, instance(same, "same@linux-amd64-gcc")->deps);
    EXPECT_EQ(instance(r, "net@linux-amd64-gcc")->deps.at(1), "zlib:shared=true@linux-amd64-gcc");
    EXPECT_TRUE(instance(r, "net@linux-amd64-gcc")->deps.at(0).starts_with("codegen@linux-amd64-gcc")) << instance(r, "net@linux-amd64-gcc")->deps.at(0);
}

TEST_F(TaskListTest, DSL038_S03_AUseClassBlockAddsToTheList) {
    write("net/jolt.build", "component net {\n  use class.cxx_component { deps += [openssl] }\n  sources = []\n  deps    = [zlib]\n}\n");
    EXPECT_EQ(inspected("net"), (std::vector<std::string>{"zlib@linux-amd64-gcc", "openssl@linux-amd64-gcc"}));
}

TEST_F(TaskListTest, DSL038_S04_AClassGeneratesOneTaskPerDependency) {
    write("rules/links.classes", R"(class links {
  param deps: list<task> = []

  for each d in deps {
    task ${name}.links.${d.name} {
      use rule.link_check
      link_check.target = "${d.name}"
    }
  }
}
)");
    write("net/jolt.build", "component net {\n  use class.cxx_component\n  use class.links\n  sources = []\n  deps    = [zlib, openssl]\n}\n");
    auto l = ListTasks(options());
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(std::find(l.tasks.begin(), l.tasks.end(), "net.links.zlib") != l.tasks.end());
    EXPECT_TRUE(std::find(l.tasks.begin(), l.tasks.end(), "net.links.openssl") != l.tasks.end());
    auto r = run({"net.links.openssl"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(args(r, "net.links.openssl@linux-amd64-gcc"), "\"check\" \"openssl\" ");
}

TEST_F(TaskListTest, DSL038_S05_AComprehensionReadsTheEntriesMembers) {
    std::string text = classes;
    text.replace(text.find("    requires        = deps\n"), 0, "    use rule.notes\n");
    text.replace(text.find("    library.headers = sources\n"), 0,
                 "    notes.names     = [for d in deps: d.config == none ? d.name : \"${d.name}@${d.config}\"]\n");
    write("rules/cxx.classes", text);
    net("[zlib, codegen@exec]");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "net@linux-amd64-gcc");
    ASSERT_NE(i, nullptr);
    std::string notes;
    for (const auto& j : i->jobs) {
        if (!j.run.empty() && j.run[0].String() == "\"notes\"") {
            for (const auto& a : j.run) notes += a.String() + " ";
        }
    }
    EXPECT_EQ(notes, "\"notes\" \"zlib\" \"codegen@exec\" ");
}

TEST_F(TaskListTest, DSL038_S06_AReferenceToATaskThatDoesntExistNamesWhereItWasWritten) {
    net("[zlb]");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("\"zlb\""), std::string::npos) << e;
    EXPECT_NE(e.find("net/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("rules/cxx.classes line 7"), std::string::npos) << e;
}

TEST_F(TaskListTest, DSL038_S07_ListOfTaskIsATypeOfClassParamsOnly) {
    write("rules/lib.rules", "rule lib {\n  param deps: list<task> = []\n}\n");
    write("net/jolt.build", "task net {\n  use rule.lib\n}\n");
    auto r = run({"net"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    EXPECT_NE(e.find("rules/lib.rules:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"deps\""), std::string::npos) << e;
    EXPECT_NE(e.find("list<task> is a type of class params only"), std::string::npos) << e;
}

TEST_F(TaskListTest, DSL038_S08_AListOfTaskWhereAnotherTypeIsExpectedIsATypeError) {
    write("rules/cxx.classes", std::string(classes).insert(std::string(classes).find("    library.headers"), "    library.defines = deps\n"));
    // Also with the default, an empty list<task>.
    for (const char* body : {"[zlib]", ""}) {
        net(body);
        auto r = run({"net"});
        EXPECT_NE(r.exit_code, 0) << body;
        const std::string e = errors(r);
        EXPECT_NE(e.find("rules/cxx.classes:8:"), std::string::npos) << e;
        EXPECT_NE(e.find("expected list<string>, found list<task>"), std::string::npos) << e;
    }
}

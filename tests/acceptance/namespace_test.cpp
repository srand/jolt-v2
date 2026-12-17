// End-to-end tests of an include entry's namespace and tasks (DSL-030):
// include = [{ dir = "third_party/protobuf", namespace = "pb", tasks =
// ["protoc"] }] puts the included workspace's tasks under pb, and the
// including workspace sees only protoc of them.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// The rules of every workspace: <family>.copy copies the task's src into
// its artifact pkg; <family>.join also reads the artifacts pkg of the tasks
// it requires, so that their jobs run when it is built.
std::string copyRule(const std::string& family) {
    return "host jolttest\n\nrule " + family + R"(.copy {
  param src: path
  use host.jolttest
  job {
    inputs  = [src]
    outputs = ["pkg.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/pkg.txt"]
  }
  export pkg { files = outputs(".txt") }
}

rule )" + family + R"(.join {
  param src: path
  use host.jolttest
  job {
    inputs  = [src] + deps.pkg.files
    outputs = ["pkg.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", src, "${out}/pkg.txt"]
  }
  export pkg { files = outputs(".txt") }
}
)";
}

const char* config = "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";

class NamespaceTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    // The Background of DSL-030.feature: third_party/protobuf defines
    // protobuf, protoc and utf8_range; protobuf requires utf8_range and
    // protoc requires protobuf.
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "namespace-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("rules/root.rules", copyRule("root"));
        workspace("third_party/protobuf", "");
        write("third_party/protobuf/rules/pb.rules", copyRule("pb"));
        task("third_party/protobuf", "utf8_range", "pb", {});
        task("third_party/protobuf", "protobuf", "pb", {"utf8_range"});
        task("third_party/protobuf", "protoc", "pb", {"protobuf"});
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The jolt.workspace of the workspace in dir ("" for the root), whose
    // include list is on line 3.
    void workspace(const std::string& dir, const std::string& include) {
        write(dir.empty() ? "jolt.workspace" : dir + "/jolt.workspace",
              "workspace {\n  default_config = linux-amd64-gcc\n  include        = [" + include + "]\n  rules          = \"rules\"\n}\n" + config);
    }
    // A task in <dir>/<name>/jolt.build that copies its data.txt with the
    // family's rule and requires reqs.
    void task(const std::string& dir, const std::string& name, const std::string& family, const std::vector<std::string>& reqs) {
        std::string d = dir.empty() ? name : dir + "/" + name;
        std::string list;
        for (const auto& r : reqs) list += (list.empty() ? "" : ", ") + r;
        write(d + "/jolt.build", "task " + name + " {\n  use rule." + family + (reqs.empty() ? ".copy" : ".join") + " { src = \"data.txt\" }\n" +
                                     (reqs.empty() ? std::string() : "  requires = [" + list + "]\n") + "}\n");
        write(d + "/data.txt", name + "\n");
    }

    SessionOptions options(std::vector<std::string> requests, bool jobs, const std::string& cwd = {}) {
        printed.clear();
        SessionOptions o;
        o.cwd = cwd.empty() ? ws : cwd;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return o;
    }
    SessionResult evaluate(std::vector<std::string> requests) { return RunSession(options(std::move(requests), false)); }
    SessionResult build(std::vector<std::string> requests, const std::string& cwd = {}) { return RunSession(options(std::move(requests), true, cwd)); }
    ListResult list() { return ListTasks(options({}, false)); }
    // Builds need the sandbox, the configuration's toolchain and the test
    // program as host jolttest.
    static std::optional<std::string> cantBuild() {
        if (auto why = jolt::sandbox::Unavailable()) return *why;
        if (!jolt::testing::OnPath("g++")) return std::string("no g++ for the configuration's toolchain");
        jolt::testing::HelperOnPath();
        return std::nullopt;
    }

    template <typename R>
    static std::string errors(const R& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool has(const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); }
    static std::string joined(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) s += x + "\n";
        return s;
    }
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static std::string instances(const SessionResult& r) {
        std::string s;
        for (const auto& i : r.instances) s += i.name + "\n";
        return s;
    }
    // The names of the jobs whose commands ran.
    static std::vector<std::string> ran(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& j : r.jobs) {
            if (j.kind == "job") out.push_back(j.name);
        }
        return out;
    }
    static bool ranTask(const SessionResult& r, const std::string& task) {
        for (const auto& n : ran(r)) {
            if (n.starts_with(task + "@")) return true;
        }
        return false;
    }
};

}  // namespace

TEST_F(NamespaceTest, DSL030_S01_ANamespacePrefixesTheIncludedTasks) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "third_party.protobuf" })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(has(l.tasks, "third_party.protobuf.protobuf")) << joined(l.tasks);
    EXPECT_TRUE(has(l.tasks, "third_party.protobuf.protoc")) << joined(l.tasks);
    EXPECT_TRUE(has(l.tasks, "third_party.protobuf.utf8_range")) << joined(l.tasks);
    EXPECT_FALSE(has(l.tasks, "protoc")) << joined(l.tasks);
    // Completion offers the same names (CLI-001).
    auto c = LoadCompletionData(options({}, false));
    std::vector<std::string> completed;
    for (const auto& t : c.tasks) completed.push_back(t.name);
    EXPECT_EQ(completed, l.tasks);
}

TEST_F(NamespaceTest, DSL030_S02_TheIncludedRecipesKeepTheirOwnNames) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "third_party.protobuf" })");
    auto e = evaluate({"third_party.protobuf.protoc"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    const InstanceInfo* protoc = instance(e, "third_party.protobuf.protoc@linux-amd64-gcc");
    ASSERT_NE(protoc, nullptr) << instances(e);
    EXPECT_EQ(protoc->deps, std::vector<std::string>{"third_party.protobuf.protobuf@linux-amd64-gcc"});
    const InstanceInfo* protobuf = instance(e, "third_party.protobuf.protobuf@linux-amd64-gcc");
    ASSERT_NE(protobuf, nullptr) << instances(e);
    EXPECT_EQ(protobuf->deps, std::vector<std::string>{"third_party.protobuf.utf8_range@linux-amd64-gcc"});
    // Requested by its name in its own workspace, it isn't found.
    auto own = evaluate({"protoc"});
    EXPECT_NE(own.exit_code, 0);
    EXPECT_NE(errors(own).find("there is no task named \"protoc\""), std::string::npos) << errors(own);

    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto r = build({"third_party.protobuf.protoc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranTask(r, "third_party.protobuf.protobuf")) << joined(ran(r));
    EXPECT_TRUE(ranTask(r, "third_party.protobuf.utf8_range")) << joined(ran(r));
    EXPECT_NE(printed.find("third_party.protobuf.utf8_range@linux-amd64-gcc"), std::string::npos) << printed;
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/third_party.protobuf.protoc/pkg/pkg.txt")), "protoc\n");
}

TEST_F(NamespaceTest, DSL030_S03_TheSameTaskNameInTwoNamespacesIsNoClash) {
    workspace("third_party/grpc", "");
    write("third_party/grpc/rules/grpc.rules", copyRule("grpc"));
    task("third_party/grpc", "utf8_range", "grpc", {});
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" }, { dir = "third_party/grpc", namespace = "grpc" })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(has(l.tasks, "grpc.utf8_range")) << joined(l.tasks);
    EXPECT_TRUE(has(l.tasks, "pb.utf8_range")) << joined(l.tasks);
    // Each workspace's recipes get their own.
    auto e = evaluate({"pb.protobuf"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    EXPECT_EQ(instance(e, "pb.protobuf@linux-amd64-gcc")->deps, std::vector<std::string>{"pb.utf8_range@linux-amd64-gcc"});
}

// Without a namespace, the same name in the root and an included workspace
// is still a clash (DSL-022 rule 5); with one, it isn't.
TEST_F(NamespaceTest, DSL030_ATaskOfTheRootAndANamespacedTaskOfTheSameNameDontClash) {
    task("", "protoc", "root", {});
    workspace("", R"({ dir = "third_party/protobuf" })");
    auto clash = list();
    EXPECT_NE(clash.exit_code, 0);
    EXPECT_NE(errors(clash).find("the task \"protoc\" is defined twice"), std::string::npos) << errors(clash);
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(has(l.tasks, "protoc")) << joined(l.tasks);
    EXPECT_TRUE(has(l.tasks, "pb.protoc")) << joined(l.tasks);
}

TEST_F(NamespaceTest, DSL030_S04_ANamespacedWorkspaceRequiresATaskItsIncluderProvides) {
    task("", "zlib", "root", {});
    task("third_party/protobuf", "protobuf", "pb", {"zlib"});
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" })");
    auto e = evaluate({"pb.protobuf"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    const InstanceInfo* protobuf = instance(e, "pb.protobuf@linux-amd64-gcc");
    ASSERT_NE(protobuf, nullptr) << instances(e);
    EXPECT_EQ(protobuf->deps, std::vector<std::string>{"zlib@linux-amd64-gcc"});
    // A name neither defines is DSL-007's error.
    task("third_party/protobuf", "protobuf", "pb", {"zstd"});
    auto missing = evaluate({"pb.protobuf"});
    EXPECT_NE(missing.exit_code, 0);
    EXPECT_NE(errors(missing).find("third_party/protobuf/protobuf/jolt.build:3:"), std::string::npos) << errors(missing);
    EXPECT_NE(errors(missing).find("there is no task named \"zstd\""), std::string::npos) << errors(missing);

    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    task("third_party/protobuf", "protobuf", "pb", {"zlib"});
    auto r = build({"pb.protobuf"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranTask(r, "zlib")) << joined(ran(r));
}

TEST_F(NamespaceTest, DSL030_S05_ANamespaceThatBreaksTheNamingRule) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "third-party" })");
    auto r = build({});
    EXPECT_EQ(r.exit_code, 2) << errors(r);
    EXPECT_NE(errors(r).find("jolt.workspace:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the namespace \"third-party\" breaks the naming rule in its part \"third-party\""), std::string::npos) << errors(r);
    // Also in an included jolt.workspace.
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" })");
    workspace("third_party/protobuf", R"({ dir = "absl", namespace = "absl.2" })");
    write("third_party/protobuf/absl/jolt.workspace", "workspace {\n}\n");
    auto nested = evaluate({"pb.protoc"});
    EXPECT_EQ(nested.exit_code, 2) << errors(nested);
    EXPECT_NE(errors(nested).find("third_party/protobuf/jolt.workspace:3:"), std::string::npos) << errors(nested);
    EXPECT_NE(errors(nested).find("in its part \"2\""), std::string::npos) << errors(nested);
}

TEST_F(NamespaceTest, DSL030_S06_TasksLimitsWhatTheIncludingWorkspaceSees) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(has(l.tasks, "pb.protoc")) << joined(l.tasks);
    EXPECT_FALSE(has(l.tasks, "pb.protobuf")) << joined(l.tasks);
    EXPECT_FALSE(has(l.tasks, "pb.utf8_range")) << joined(l.tasks);
    auto c = LoadCompletionData(options({}, false));
    std::vector<std::string> completed;
    for (const auto& t : c.tasks) completed.push_back(t.name);
    EXPECT_EQ(completed, l.tasks);
    // Requesting an unlisted one on the command line is an error.
    auto e = evaluate({"pb.utf8_range"});
    EXPECT_EQ(e.exit_code, 1);
    EXPECT_NE(errors(e).find("\"pb.utf8_range\""), std::string::npos) << errors(e);
    EXPECT_NE(errors(e).find("the include entry at jolt.workspace:3 doesn't list it"), std::string::npos) << errors(e);
}

TEST_F(NamespaceTest, DSL030_S07_AnUnlistedTaskIsStillBuiltAsADependency) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] })");
    auto e = evaluate({"pb.protoc"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    ASSERT_NE(instance(e, "pb.protobuf@linux-amd64-gcc"), nullptr) << instances(e);
    ASSERT_NE(instance(e, "pb.utf8_range@linux-amd64-gcc"), nullptr) << instances(e);

    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto r = build({"pb.protoc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranTask(r, "pb.protobuf")) << joined(ran(r));
    EXPECT_TRUE(ranTask(r, "pb.utf8_range")) << joined(ran(r));
}

TEST_F(NamespaceTest, DSL030_S08_RequiringAnUnlistedTaskIsAnError) {
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] })");
    task("", "app", "root", {"pb.protobuf"});
    auto r = build({"app"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("app/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"pb.protobuf\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the include entry at jolt.workspace:3 doesn't list it"), std::string::npos) << errors(r);
}

TEST_F(NamespaceTest, DSL030_S09_TasksNamingATaskThatDoesntExist) {
    workspace("", R"({ dir = "third_party/protobuf", tasks = ["protocc"] })");
    auto l = list();
    EXPECT_NE(l.exit_code, 0);
    EXPECT_NE(errors(l).find("jolt.workspace:3:"), std::string::npos) << errors(l);
    EXPECT_NE(errors(l).find("\"protocc\""), std::string::npos) << errors(l);
    EXPECT_NE(errors(l).find("third_party/protobuf"), std::string::npos) << errors(l);
}

// Rule 7: an abstract task can't be listed.
TEST_F(NamespaceTest, DSL030_TasksNamingAnAbstractTaskIsAnError) {
    write("third_party/protobuf/base/jolt.build", "abstract task base {\n  use rule.pb.copy { src = \"data.txt\" }\n}\n");
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc", "base"] })");
    auto l = list();
    EXPECT_NE(l.exit_code, 0);
    EXPECT_NE(errors(l).find("jolt.workspace:3:"), std::string::npos) << errors(l);
    EXPECT_NE(errors(l).find("\"base\""), std::string::npos) << errors(l);
    EXPECT_NE(errors(l).find("abstract"), std::string::npos) << errors(l);
}

TEST_F(NamespaceTest, DSL030_S10_ANamespaceDoesntChangeFingerprints) {
    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto alone = build({"protoc"}, Join(ws, "third_party/protobuf"));
    ASSERT_EQ(alone.exit_code, 0) << errors(alone) << printed;
    ASSERT_FALSE(ran(alone).empty());
    const InstanceInfo* before = instance(alone, "protoc@linux-amd64-gcc");
    ASSERT_NE(before, nullptr);

    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" })");
    auto r = build({"pb.protoc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r).empty()) << joined(ran(r));
    const InstanceInfo* after = instance(r, "pb.protoc@linux-amd64-gcc");
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->fingerprints, before->fingerprints);
}

TEST_F(NamespaceTest, DSL030_S11_NestedNamespacesCompose) {
    workspace("third_party/protobuf", R"({ dir = "absl", namespace = "absl" })");
    workspace("third_party/protobuf/absl", "");
    write("third_party/protobuf/absl/rules/absl.rules", copyRule("absl"));
    task("third_party/protobuf/absl", "base", "absl", {});
    // protobuf names it as its own workspace does.
    task("third_party/protobuf", "protobuf", "pb", {"utf8_range", "absl.base"});
    workspace("", R"({ dir = "third_party/protobuf", namespace = "third_party.protobuf" })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_TRUE(has(l.tasks, "third_party.protobuf.absl.base")) << joined(l.tasks);
    auto e = evaluate({"third_party.protobuf.protobuf"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    EXPECT_EQ(instance(e, "third_party.protobuf.protobuf@linux-amd64-gcc")->deps,
              (std::vector<std::string>{"third_party.protobuf.utf8_range@linux-amd64-gcc", "third_party.protobuf.absl.base@linux-amd64-gcc"}));
}

// Rule 6: an unlisted task never clashes with a task of another workspace;
// each workspace's recipes get their own.
TEST_F(NamespaceTest, DSL030_AnUnlistedTaskNeverClashes) {
    task("", "utf8_range", "root", {});
    task("", "app", "root", {"protoc", "utf8_range"});
    workspace("", R"({ dir = "third_party/protobuf", tasks = ["protoc"] })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_EQ(l.tasks, (std::vector<std::string>{"app", "protoc", "utf8_range"}));
    auto e = evaluate({"app"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    EXPECT_EQ(instance(e, "app@linux-amd64-gcc")->deps, (std::vector<std::string>{"protoc@linux-amd64-gcc", "utf8_range@linux-amd64-gcc"}));
    const InstanceInfo* protobuf = instance(e, "protobuf@linux-amd64-gcc");
    ASSERT_NE(protobuf, nullptr) << instances(e);
    // Named with its workspace's directory, apart from the root's.
    EXPECT_EQ(protobuf->deps, std::vector<std::string>{"utf8_range in third_party/protobuf@linux-amd64-gcc"});
}

// A list restricts what is outside the included workspace: a workspace it
// includes names its unlisted tasks.
TEST_F(NamespaceTest, DSL030_TheIncludedWorkspacesOwnIncludesSeeItsUnlistedTasks) {
    workspace("third_party/protobuf", R"({ dir = "absl", namespace = "absl" })");
    workspace("third_party/protobuf/absl", "");
    write("third_party/protobuf/absl/rules/absl.rules", copyRule("absl"));
    // absl requires utf8_range, a task of its includer that the root doesn't see.
    task("third_party/protobuf/absl", "base", "absl", {"utf8_range"});
    task("third_party/protobuf", "protoc", "pb", {"protobuf", "absl.base"});
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc", "absl.base"] })");
    auto l = list();
    ASSERT_EQ(l.exit_code, 0) << errors(l);
    EXPECT_EQ(l.tasks, (std::vector<std::string>{"pb.absl.base", "pb.protoc"}));
    auto e = evaluate({"pb.protoc"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    EXPECT_EQ(instance(e, "pb.absl.base@linux-amd64-gcc")->deps, std::vector<std::string>{"pb.utf8_range@linux-amd64-gcc"});
}

// Rule 6: an unlisted task whose full name is also the name of another
// workspace's task is named <name> in <dir> wherever a task instance or job
// is named: in the job lines, the instances and jolt inspect.
TEST_F(NamespaceTest, DSL030_S12_AHiddenTaskWithTheNameOfAnotherWorkspacesTaskIsNamedWithItsDirectory) {
    task("", "utf8_range", "root", {});
    workspace("", R"({ dir = "third_party/protobuf", tasks = ["protoc"] })");
    auto e = evaluate({"protoc"});
    ASSERT_EQ(e.exit_code, 0) << errors(e);
    ASSERT_NE(instance(e, "utf8_range in third_party/protobuf@linux-amd64-gcc"), nullptr) << instances(e);
    EXPECT_EQ(instance(e, "utf8_range@linux-amd64-gcc"), nullptr) << instances(e);
    // jolt inspect names it so among a listed task's dependencies.
    workspace("", R"({ dir = "third_party/protobuf", tasks = ["protoc", "protobuf"] })");
    auto i = InspectTask(options({}, true), "protobuf", InspectLevel::instance);
    ASSERT_EQ(i.exit_code, 0) << errors(i);
    ASSERT_TRUE(i.inspection.has_value());
    ASSERT_EQ(i.inspection->deps.size(), 1u);
    EXPECT_EQ(i.inspection->deps[0].instance, "utf8_range in third_party/protobuf@linux-amd64-gcc");
    workspace("", R"({ dir = "third_party/protobuf", tasks = ["protoc"] })");

    if (auto why = cantBuild()) GTEST_SKIP() << *why;
    auto r = build({"protoc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranTask(r, "utf8_range in third_party/protobuf")) << joined(ran(r));
    EXPECT_NE(printed.find("utf8_range in third_party/protobuf@linux-amd64-gcc"), std::string::npos) << printed;
    // No job of the root's utf8_range.
    EXPECT_FALSE(ranTask(r, "utf8_range")) << joined(ran(r));
}

// Rule 4: a name that a hidden task of the workspace has stops the lookup
// with rule 7's error; the includer's task of that name isn't used.
TEST_F(NamespaceTest, DSL030_S13_AHiddenTaskStopsTheLookupInsteadOfFallingBackToTheIncludersTask) {
    task("", "crc", "root", {});
    write("third_party/protobuf/jolt.workspace", "workspace {\n  include        = [{ dir = \"lib\", tasks = [\"core\"] }]\n"
                                                 "  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n" + std::string(config));
    workspace("third_party/protobuf/lib", "");
    write("third_party/protobuf/lib/rules/lib.rules", copyRule("lib"));
    task("third_party/protobuf/lib", "core", "lib", {});
    task("third_party/protobuf/lib", "crc", "lib", {});
    task("third_party/protobuf", "protobuf", "pb", {"crc"});
    workspace("", R"({ dir = "third_party/protobuf", namespace = "pb" })");
    auto r = build({"pb.protobuf"});
    EXPECT_EQ(r.exit_code, 1) << errors(r);
    EXPECT_NE(errors(r).find("\"crc\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the include entry at third_party/protobuf/jolt.workspace:2 doesn't list it"), std::string::npos) << errors(r);
    EXPECT_TRUE(ran(r).empty()) << joined(ran(r));
}

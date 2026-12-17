// End-to-end tests of overrides (DSL-028): override task <task> { ... } in a
// jolt.build amends a task of a workspace that the override's workspace
// includes, for the whole build.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using jolt::dsl::DeclaredJob;
using namespace jolt::testing;

namespace {

const char* const sha132 = "b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1";
const char* const sha131 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23";

class OverrideTest : public ::testing::Test {
protected:
    std::string ws, cache;

    // The Background of DSL-028.feature: the workspace app includes
    // third_party/joltpkgs, whose zlib.src downloads zlib-1.3.2; app
    // requires zlib and libpng, which requires zlib.
    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "override-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "app");
        cache = Join(base, "cache");
        rootWorkspace("[\"third_party/joltpkgs\"]");
        joltpkgs("third_party/joltpkgs");
        app("");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    // The package collection, in the directory dir.
    void joltpkgs(const std::string& dir) {
        write(dir + "/jolt.workspace", "workspace { default_config = linux-amd64-gcc }\n" + config());
        write(dir + "/pkgs/zlib/jolt.build", std::string(R"(task zlib.src {
  use rule.http.get
  http.url    = "https://example.org/zlib-1.3.2.tar.gz"
  http.sha256 = ")") + sha132 + R"("
  http.strip  = 1
}

task zlib {
  requires = [zlib.src]
  use rule.cmake
  cmake.srcdir = zlib.src.download.dir
  cmake.libs   = ["z"]
}
)");
        write(dir + "/pkgs/libpng/jolt.build", "task libpng {\n  requires = [zlib]\n}\n");
    }
    // The workspace app includes lib, which includes the package collection.
    void throughLib(const std::string& libBuild) {
        RemoveAll(Join(ws, "third_party"));
        rootWorkspace("[\"lib\"]");
        write("lib/jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [\"third_party/joltpkgs\"]\n}\n" + config());
        joltpkgs("lib/third_party/joltpkgs");
        write("lib/jolt.build", libBuild);
    }

    static std::string config() { return "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n"; }
    void rootWorkspace(const std::string& include) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = " + include + "\n}\n" + config());
    }
    // The workspace root's jolt.build: the task app, then more.
    void app(const std::string& more) { write("jolt.build", "task app {\n  requires = [zlib, libpng]\n}\n" + more); }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult evaluate(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = false;
        o.print = [](const std::string&) {};
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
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
    static const DeclaredJob* job(const InstanceInfo* i, const std::string& kind) {
        if (!i) return nullptr;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) return &j;
        }
        return nullptr;
    }
    // The url zlib.src's download job fetches.
    static std::string url(const SessionResult& r) {
        const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
        return j ? j->fields.at("url").Plain() : std::string();
    }
    static std::vector<std::string> strings(const jolt::dsl::Value& v) {
        std::vector<std::string> out;
        for (const auto& item : v.items) out.push_back(item.Plain());
        return out;
    }
    // Expects a failed build whose errors name each of what.
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
};

}  // namespace

TEST_F(OverrideTest, DSL028_S01_AnOverrideChangesAnIncludedTasksValuesForTheWholeBuild) {
    app(std::string("\noverride task zlib.src {\n  http.url    = \"https://example.org/zlib-1.3.1.tar.gz\"\n  http.sha256 = \"") + sha131 + "\"\n}\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(url(r), "https://example.org/zlib-1.3.1.tar.gz");
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->fields.at("sha256").Plain(), sha131);
    // Its own value, which the override doesn't change, stays.
    EXPECT_EQ(j->fields.at("strip").i, 1);
    // One zlib.src and one zlib, which app and libpng both require.
    std::size_t downloads = 0;
    for (const auto& i : r.instances) downloads += i.task == "zlib.src" ? 1 : 0;
    EXPECT_EQ(downloads, 1u);
    for (const char* n : {"app@linux-amd64-gcc", "libpng@linux-amd64-gcc"}) {
        const InstanceInfo* i = instance(r, n);
        ASSERT_TRUE(i) << n;
        EXPECT_NE(std::find(i->deps.begin(), i->deps.end(), "zlib@linux-amd64-gcc"), i->deps.end()) << n;
    }
    // zlib.src requested on its own is the amended task too.
    auto own = evaluate({"zlib.src"});
    ASSERT_EQ(own.exit_code, 0) << errors(own);
    EXPECT_EQ(url(own), "https://example.org/zlib-1.3.1.tar.gz");
}

TEST_F(OverrideTest, DSL028_S02_PlusAssignInAnOverrideAppendsToTheTasksValue) {
    // The task's own options, which += appends to.
    write("third_party/joltpkgs/pkgs/zlib/jolt.build", std::string(R"(task zlib.src {
  use rule.http.get
  http.url    = "https://example.org/zlib-1.3.2.tar.gz"
  http.sha256 = ")") + sha132 + R"("
}

task zlib {
  requires = [zlib.src]
  use rule.cmake
  cmake.srcdir  = zlib.src.download.dir
  cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
}
)");
    app("\noverride task zlib { cmake.options += [\"ZLIB_COMPAT=ON\"] }\n");
    auto r = evaluate({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(strings(configure->fields.at("options")), (std::vector<std::string>{"ZLIB_BUILD_EXAMPLES=OFF", "ZLIB_COMPAT=ON"}));
}

TEST_F(OverrideTest, DSL028_S03_TheRootWorkspacesOverrideAppliesAfterAnIntermediateWorkspaces) {
    throughLib("override task zlib.src {\n  http.url = \"https://example.org/zlib-1.3.0.tar.gz\"\n}\n");
    app("\noverride task zlib.src {\n  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"\n}\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(url(r), "https://example.org/zlib-1.3.1.tar.gz");
    // Without the root's, the intermediate workspace's applies.
    app("");
    r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(url(r), "https://example.org/zlib-1.3.0.tar.gz");
}

TEST_F(OverrideTest, DSL028_TheOverridesApplyInOrderOfDistanceAndEachBuildsOnTheLast) {
    throughLib("override task zlib { cmake.options += [\"FROM_LIB=1\"] }\n");
    app("\noverride task zlib { cmake.options += [\"FROM_APP=1\"] }\n");
    auto r = evaluate({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(strings(configure->fields.at("options")), (std::vector<std::string>{"FROM_LIB=1", "FROM_APP=1"}));
}

TEST_F(OverrideTest, DSL028_S04_ATaskOfTheOverridesOwnWorkspaceCantBeOverridden) {
    app("override task app {\n  requires = [zlib]\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:4:1:", "\"app\"", "change the task itself"});
}

TEST_F(OverrideTest, DSL028_S05_OverridingATaskThatDoesntExistIsAnError) {
    write("jolt.build", "override task zlib.sources {\n  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"\n}\n\ntask app {\n  requires = [zlib, libpng]\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:1:1:", "\"zlib.sources\""});
}

TEST_F(OverrideTest, DSL028_S06_TwoOverridesOfOneTaskInOneWorkspaceAreAnError) {
    write("jolt.build", "override task zlib.src {\n  http.strip = 0\n}\n\ntask app {\n  requires = [zlib, libpng]\n}\n");
    write("deps/jolt.build", "# The downloads.\n\noverride task zlib.src {\n  http.strip = 2\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"\"zlib.src\"", "jolt.build line 1", "deps/jolt.build line 3"});
}

TEST_F(OverrideTest, DSL028_OverridesOfOneTaskInTwoWorkspacesArentTwoOverrides) {
    throughLib("override task zlib.src { http.strip = 2 }\n");
    app("\noverride task zlib.src { http.strip = 3 }\n");
    auto r = evaluate({"zlib.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->fields.at("strip").i, 3);
}

TEST_F(OverrideTest, DSL028_S07_AnOverrideCantAddARuleToATask) {
    app("override task zlib {\n  use rule.cxx.library\n}\n");
    // Line 4 of jolt.build is the override's, line 5 its use line.
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:5:3:", "use rule.cxx.library"});
}

TEST_F(OverrideTest, DSL028_S08_AnOverridesAssignmentAtAnAddressTheTasksRulesDontDeclareIsAnError) {
    app("override task zlib.src {\n  http.sha265 = \"9a93b2b7\"\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:5:3:", "http.sha265"});
}

TEST_F(OverrideTest, DSL028_S09_ATaskOfAWorkspaceTheOverridesWorkspaceDoesntIncludeCantBeOverridden) {
    rootWorkspace("[\"lib\", \"third_party/joltpkgs\"]");
    write("lib/jolt.workspace", "workspace { default_config = linux-amd64-gcc }\n" + config());
    write("lib/jolt.build", "override task zlib.src {\n  http.strip = 2\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"lib/jolt.build:1:1:", "\"zlib.src\""});
}

TEST_F(OverrideTest, DSL028_S10_OverrideMustNameTheKindOfDefinitionItAmends) {
    write("jolt.build", "override zlib.src {\n  http.strip = 2\n}\n\ntask app {\n  requires = [zlib, libpng]\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:1:1:", "zlib.src", "override task is what there is"});
}

TEST_F(OverrideTest, DSL028_RequiresInAnOverrideReplacesOrAddsToTheTasksDependencies) {
    write("jolt.build", "task app {\n  requires = [zlib, libpng]\n}\n\ntask extra.root {\n}\n\noverride task libpng { requires += [extra.root] }\n");
    auto r = evaluate({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* png = instance(r, "libpng@linux-amd64-gcc");
    ASSERT_TRUE(png);
    EXPECT_EQ(png->deps, (std::vector<std::string>{"zlib@linux-amd64-gcc", "extra.root@linux-amd64-gcc"}));
    write("jolt.build", "task app {\n  requires = [zlib, libpng]\n}\n\ntask extra.root {\n}\n\noverride task libpng { requires = [extra.root] }\n");
    r = evaluate({"libpng"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    png = instance(r, "libpng@linux-amd64-gcc");
    ASSERT_TRUE(png);
    EXPECT_EQ(png->deps, (std::vector<std::string>{"extra.root@linux-amd64-gcc"}));
}

TEST_F(OverrideTest, DSL028_UsePresetInAnOverrideNamesTheOverridesWorkspacesPresetsWhereItStands) {
    // The included workspace's preset of the same name isn't the one used.
    write("third_party/joltpkgs/pkgs/jolt.build", "preset mirror {\n  http.url = \"https://included.example/zlib.tar.gz\"\n}\n");
    app("\npreset mirror {\n  http.url   = \"https://mirror.example/zlib-1.3.2.tar.gz\"\n  http.strip = 4\n}\n\n"
        "override task zlib.src {\n  use preset.mirror\n  http.strip = 5\n}\n");
    auto r = evaluate({"zlib.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    // The preset applies after the task's own values, and the override's
    // value after it.
    EXPECT_EQ(j->fields.at("url").Plain(), "https://mirror.example/zlib-1.3.2.tar.gz");
    EXPECT_EQ(j->fields.at("strip").i, 5);
}

TEST_F(OverrideTest, DSL028_AUseBlockInAnOverrideAppliesAfterTheTasksOwnUseBlock) {
    write("third_party/joltpkgs/pkgs/zlib/jolt.build", std::string(R"(task zlib.src {
  use rule.http.get {
    url    = "https://example.org/zlib-1.3.2.tar.gz"
    sha256 = ")") + sha132 + R"("
    strip  = 1
  }
}
)");
    app("\noverride task zlib.src {\n  use rule.http.get { strip = 2 }\n}\n");
    auto r = evaluate({"zlib.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->fields.at("strip").i, 2);
    EXPECT_EQ(j->fields.at("url").Plain(), "https://example.org/zlib-1.3.2.tar.gz");
    // A param its rule doesn't declare is an error naming it, as in the
    // task's own use block.
    app("\noverride task zlib.src {\n  use rule.http.get { stirp = 2 }\n}\n");
    r = evaluate({"zlib.src"});
    failsNaming(r, {"jolt.build:6:", "stirp"});
}

TEST_F(OverrideTest, DSL028_AUseBlockForARuleTheTaskUsesMoreThanOnceIsAnError) {
    write("third_party/joltpkgs/pkgs/zlib/jolt.build", std::string("task zlib.src {\n  use rule.http.get {\n    url    = \"https://example.org/zlib-1.3.2.tar.gz\"\n"
                                                               "    sha256 = \"") +
                                                       sha132 +
                                                       "\"\n  }\n  use rule.http.get {\n    url    = \"https://example.org/zlib-1.3.2.tar.gz.sig\"\n"
                                                       "    sha256 = \"" +
                                                       sha131 + "\"\n  }\n}\n");
    app("\noverride task zlib.src {\n  use rule.http.get { strip = 2 }\n}\n");
    auto r = evaluate({"zlib.src"});
    failsNaming(r, {"jolt.build:6:3:", "use rule.http.get", "third_party/joltpkgs/pkgs/zlib/jolt.build line 2", "line 6"});
}

TEST_F(OverrideTest, DSL028_ATaskThatInheritsFromTheOverriddenTaskInheritsTheAmendedTask) {
    write("third_party/joltpkgs/pkgs/zlibng/jolt.build", "task zlibng.src : zlib.src {\n}\n");
    app("\noverride task zlib.src {\n  http.url = \"https://example.org/zlib-1.3.1.tar.gz\"\n}\n");
    auto r = evaluate({"zlibng.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlibng.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->fields.at("url").Plain(), "https://example.org/zlib-1.3.1.tar.gz");
}

TEST_F(OverrideTest, DSL028_ARelativePathInAnOverrideIsRelativeToTheOverridesRecipeDirectory) {
    write("deps/zlib/CMakeLists.txt", "project(zlib C)\n");
    write("deps/jolt.build", "override task zlib {\n  cmake.srcdir = \"zlib\"\n}\n");
    auto r = evaluate({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(configure->fields.at("srcdir").text, "deps/zlib");
}

TEST_F(OverrideTest, DSL028_AStatementAnOverrideCantHoldIsAnError) {
    for (const char* stmt : {"param debug: bool = false", "env = [\"CC\"]", "export headers { incpaths = [\"include\"] }",
                                     "file \"*.c\" { cmake.options = [] }", "local = true"}) {
        app(std::string("\noverride task zlib {\n  ") + stmt + "\n}\n");
        auto r = evaluate({"app"});
        failsNaming(r, {"jolt.build:6:3:", "the override of the task \"zlib\" can't hold"});
    }
}

TEST_F(OverrideTest, DSL028_S11_ASwitchInAnOverrideSetsAValuePerConfiguration) {
    app("\noverride task zlib {\n  switch config.os {\n    case \"linux\" { cmake.options += [\"ZLIB_LINUX=ON\"] }\n  }\n}\n");
    auto r = evaluate({"zlib@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(strings(configure->fields.at("options")), (std::vector<std::string>{"ZLIB_LINUX=ON"}));
    // A case that doesn't apply changes nothing.
    app("\noverride task zlib {\n  switch config.os {\n    case \"windows\" { cmake.options += [\"ZLIB_WINDOWS=ON\"] }\n  }\n}\n");
    r = evaluate({"zlib@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_TRUE(strings(configure->fields.at("options")).empty());
}

TEST_F(OverrideTest, DSL028_S13_AUseLineWithoutABlockInAnOverrideIsAnError) {
    app("override task zlib.src {\n  use rule.http.get\n}\n");
    auto r = evaluate({"app"});
    failsNaming(r, {"jolt.build:5:3:", "\"use rule.http.get\""});
}

TEST_F(OverrideTest, DSL028_AUseBlockAmendsTheOneUseLineThatAppliesInTheConfiguration) {
    // Two use lines of rule.http.get, one of them in a case that doesn't
    // apply on linux: the override's use block amends the other.
    write("third_party/joltpkgs/pkgs/zlib/jolt.build",
          std::string("task zlib.src {\n  use rule.http.get {\n    url    = \"https://example.org/zlib-1.3.2.tar.gz\"\n    sha256 = \"") + sha132 +
              "\"\n  }\n  switch config.os {\n    case \"windows\" {\n      use rule.http.get {\n"
              "        url    = \"https://example.org/zlib-1.3.2.zip\"\n        sha256 = \"" +
              sha131 + "\"\n      }\n    }\n  }\n}\n");
    app("\noverride task zlib.src {\n  use rule.http.get { strip = 2 }\n}\n");
    auto r = evaluate({"zlib.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->fields.at("strip").i, 2);
    EXPECT_EQ(j->fields.at("url").Plain(), "https://example.org/zlib-1.3.2.tar.gz");
}

TEST_F(OverrideTest, DSL028_AResourcesBlockInAnOverrideAppliesAfterTheTasksFieldByField) {
    write("third_party/joltpkgs/pkgs/zlib/jolt.build",
          std::string("task zlib.src {\n  use rule.http.get\n  http.url    = \"https://example.org/zlib-1.3.2.tar.gz\"\n  http.sha256 = \"") + sha132 +
              "\"\n  resources {\n    cpus    = 2\n    timeout = 90 s\n  }\n}\n");
    app("\noverride task zlib.src {\n  resources { cpus = 4 }\n}\n");
    auto r = evaluate({"zlib.src"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
    ASSERT_TRUE(j);
    EXPECT_EQ(j->resources.cpus, 4);
    EXPECT_EQ(j->resources.timeout, 90);
}

// With a configuration's presets (DSL-027): they apply before everything
// the task gets, the task's own body after them, and its overrides last.
TEST_F(OverrideTest, DSL028_DSL027_AnOverrideAppliesAfterTheConfigurationsPresetsAndTheTasksBody) {
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  include        = [\"third_party/joltpkgs\"]\n}\n"
                            "config linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n  use preset.deep\n}\n");
    const std::string preset = "\npreset deep {\n  http.strip = 7\n}\n";
    auto strip = [this]() -> std::int64_t {
        auto r = evaluate({"zlib.src"});
        EXPECT_EQ(r.exit_code, 0) << errors(r);
        const DeclaredJob* j = job(instance(r, "zlib.src@linux-amd64-gcc"), "http");
        return j ? j->fields.at("strip").i : -1;
    };
    // The task's own http.strip = 1 replaces the preset's.
    app(preset);
    EXPECT_EQ(strip(), 1);
    // The override's replaces both.
    app(preset + "\noverride task zlib.src { http.strip = 3 }\n");
    EXPECT_EQ(strip(), 3);
    // Without the task's own value, the preset's applies.
    write("third_party/joltpkgs/pkgs/zlib/jolt.build", std::string("task zlib.src {\n  use rule.http.get\n  http.url    = \"https://example.org/zlib-1.3.2.tar.gz\"\n"
                                                                   "  http.sha256 = \"") +
                                                           sha132 + "\"\n}\n");
    app(preset);
    EXPECT_EQ(strip(), 7);
}

TEST_F(OverrideTest, DSL028_S14_AnOverrideMayNameAValueWithLet) {
    app("\noverride task zlib {\n  let opts = [\"ZLIB_COMPAT=ON\"]\n  cmake.options += opts\n}\n");
    auto r = evaluate({"zlib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(strings(configure->fields.at("options")), std::vector<std::string>{"ZLIB_COMPAT=ON"});
}

TEST_F(OverrideTest, DSL028_S15_AnOverrideOfAnAbstractTaskReachesEveryTaskDerivedFromIt) {
    const std::string zlib = "third_party/joltpkgs/pkgs/zlib/jolt.build";
    write(zlib, ReadFile(Join(ws, zlib)) + R"(
abstract task zlib.common {
  use rule.cmake
  cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
}

task zlib.static : zlib.common {
  cmake.srcdir = zlib.src.download.dir
  requires     = [zlib.src]
}
)");
    app("\noverride task zlib.common { cmake.options += [\"ZLIB_COMPAT=ON\"] }\n");
    auto r = evaluate({"zlib.static"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const DeclaredJob* configure = job(instance(r, "zlib.static@linux-amd64-gcc"), "cmake.configure");
    ASSERT_TRUE(configure);
    EXPECT_EQ(strings(configure->fields.at("options")), (std::vector<std::string>{"ZLIB_BUILD_EXAMPLES=OFF", "ZLIB_COMPAT=ON"}));
}

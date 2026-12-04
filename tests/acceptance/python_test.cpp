// End-to-end tests of a job's run written in Python, python [...] and
// python { ... } (DSL-025), through the build session on real workspaces
// with the machine's python3.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class PythonTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("python3")) GTEST_SKIP() << "no python3 on PATH";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "python-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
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
        // The task "app" uses rule.gen.version with version = "1.2".
        write("app/jolt.build", "task app {\n  use rule.gen.version { version = \"1.2\" }\n}\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // rules/gen.rules: rule gen.version with param version: string and a
    // job with outputs = ["gen/version.h"] whose run is run.
    void genRule(const std::string& run, const std::string& more = {}) {
        write("rules/gen.rules", "rule gen.version {\n  param version: string\n\n  job {\n" + more + "    outputs = [\"gen/version.h\"]\n    run     = " + run +
                                     "\n  }\n  export gen { files = outputs(\".h\") }\n}\n");
    }
    SessionResult run(const std::string& task = "app") {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = {task};
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string versionH() const {
        std::string p = Join(ws, ".jolt/out/linux-amd64-gcc/app/gen/gen/version.h");
        return IsRegular(p) ? ReadFile(p) : std::string("(no ") + p + ")";
    }
    static std::vector<std::string> fingerprints(const SessionResult& r, const std::string& instance = "app@linux-amd64-gcc") {
        for (const auto& i : r.instances) {
            if (i.name == instance) return i.fingerprints;
        }
        return {};
    }
    // The logs of the build's jobs and the build (ENGINE-006).
    std::string logs() const {
        std::string s;
        for (const auto& rel : WalkTree(Join(ws, ".jolt/log"))) {
            if (IsRegular(Join(ws, ".jolt/log", rel))) s += ReadFile(Join(ws, ".jolt/log", rel));
        }
        return s;
    }
};

}  // namespace

TEST_F(PythonTest, DSL025_S01_AnInlinePythonBlockReadsTheRulesParamsAndWritesAnOutput) {
    genRule(R"(python { (out / "gen/version.h").write_text(f'#define VERSION "{version}"\n') })");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(versionH(), "#define VERSION \"1.2\"\n");
}

TEST_F(PythonTest, DSL025_S02_AScriptFileGetsItsArgumentsAndTheSameGlobals) {
    genRule(R"(python ["gen_version.py", "--upper"])");
    write("rules/gen_version.py", R"(import sys

import jolt

assert jolt.params.version == version and jolt.out == out, (jolt.params, jolt.out)
assert sys.argv[0].endswith("gen_version.py"), sys.argv
(out / "gen/version.h").write_text(version + " " + sys.argv[1] + "\n")
)");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "1.2 --upper\n");
    // The script is an input: changing it runs the job again.
    auto before = fingerprints(r);
    write("rules/gen_version.py", "import sys\n(out / \"gen/version.h\").write_text(version.upper() + sys.argv[1] + \"\\n\")\n");
    r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_NE(fingerprints(r), before);
    EXPECT_EQ(versionH(), "1.2--upper\n");
}

TEST_F(PythonTest, DSL025_S03_BracesInsidePythonStringsAndDictsDontEndTheBlock) {
    // The scenario's code, with the f-string's single "}" doubled: as
    // written, f"{d['a']}}" is a SyntaxError in Python.
    write("rules/gen.rules", R"(rule gen.version {
  param version: string

  job {
    run     = python { d = {"a": "{"}; print(f"{d['a']}}}"); (out / "gen/version.h").write_text(f"{d['a']}}}" + version) }
    outputs = ["gen/version.h"]
  }
  export gen { files = outputs(".h") }
}
)");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "{}1.2");
}

TEST_F(PythonTest, DSL025_S04_DependenciesArtifactsAreAttributesOfDeps) {
    // lib's headers artifact, whose incpaths are paths (DSL-009).
    write("rules/lib.rules", "rule lib.headers {\n  export headers { incpaths: list<path> = [] }\n}\n");
    write("lib/jolt.build", "task lib {\n  use rule.lib.headers\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("lib/include/lib.h", "");
    write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.gen.version { version = \"1.2\" }\n}\n");
    genRule(R"(python { (out / "gen/version.h").write_text(str(deps.headers.incpaths[0].name)) })");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "include");
}

TEST_F(PythonTest, DSL025_S05_ChangingTheInlineCodeOrAValueRunsTheJobAgain) {
    genRule("python {\n      # A comment.\n      (out / \"gen/version.h\").write_text(version)\n    }");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    auto first = fingerprints(r);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(versionH(), "1.2");
    // Unchanged, it doesn't run again.
    r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(fingerprints(r), first);
    // version changed to "1.3".
    write("app/jolt.build", "task app {\n  use rule.gen.version { version = \"1.3\" }\n}\n");
    r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto second = fingerprints(r);
    EXPECT_NE(second, first);
    EXPECT_EQ(versionH(), "1.3");
    // Only a comment in the Python block changes.
    genRule("python {\n      # Another comment.\n      (out / \"gen/version.h\").write_text(version)\n    }");
    r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(fingerprints(r), second);
    EXPECT_NE(fingerprints(r), first);
}

TEST_F(PythonTest, DSL025_S06_APythonExceptionFailsTheJobWithItsTraceback) {
    genRule(R"(python { raise RuntimeError("no template") })");
    auto r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string l = logs();
    EXPECT_NE(l.find("Traceback (most recent call last)"), std::string::npos) << l;
    EXPECT_NE(l.find("RuntimeError: no template"), std::string::npos) << l;
    // The traceback names the block and its line, not Jolt's bootstrap.
    EXPECT_NE(l.find("<python block of rule.gen.version>\", line 1"), std::string::npos) << l;
    EXPECT_EQ(l.find("jolt-python.py\", line"), std::string::npos) << l;
}

TEST_F(PythonTest, DSL025_S07_AnUnclosedPythonBlockIsAnEvaluationError) {
    // Line 7 starts python { and the block is never closed: the braces
    // after it are Python's, in a dict and a string.
    write("rules/gen.rules", R"(rule gen.version {
  param version: string

  job {
    outputs = ["gen/version.h"]

    run     = python {
        d = {"v": version}
        (out / "gen/version.h").write_text("}" + d["v"])
)");
    auto r = run();
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("rules/gen.rules:7:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("python block"), std::string::npos) << errors(r);
}

TEST_F(PythonTest, DSL025_ValuesArePythonValues) {
    // string, bool, int, size, duration, path, list and map (rule 4), and
    // the job's inputs, outputs, out, cpus, config and task (rule 3).
    write("rules/gen.rules", R"(rule gen.version {
  param version: string
  param debug: bool = true
  param level: int = 3
  param limit: size = 2 KiB
  param wait: duration = 2 min
  param tpl: path = "tpl.txt"
  param names: list<string> = ["a", "b"]
  param opts: map<string, int> = { x = 1 }

  job {
    inputs  = [tpl]
    outputs = ["gen/version.h", "gen/dir/"]
    run     = python {
        import pathlib
        import jolt
        checks = [
            version == "1.2", debug is True, level == 3, limit == 2048,
            isinstance(wait, float) and wait == 120.0,
            isinstance(tpl, pathlib.Path) and tpl.read_text() == "tpl",
            names == ["a", "b"], type(opts) is dict and opts == {"x": 1},
            inputs == [tpl], outputs == [out / "gen/version.h", out / "gen/dir"],
            isinstance(out, pathlib.Path) and out.is_dir(),
            isinstance(cpus, int) and cpus >= 1,
            config.os == "linux" and jolt.config["os"] == "linux",
            task == "app@linux-amd64-gcc" and jolt.task == task,
            jolt.params.level == 3 and jolt.cpus == cpus and jolt.inputs == inputs and jolt.deps == deps,
        ]
        assert all(checks), checks
        (out / "gen/dir").mkdir()
        (out / "gen/version.h").write_text("ok")
    }
  }
  export gen { files = outputs(".h") }
}
)");
    write("rules/tpl.txt", "tpl");
    write("app/jolt.build", "task app {\n  use rule.gen.version { version = config.os == \"linux\" ? \"1.2\" : \"0\" }\n}\n");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "ok");
}

TEST_F(PythonTest, DSL025_AModuleTheScriptImportsMustBeAnInput) {
    // The script's directory and those of input .py files are on sys.path
    // (rule 5): a module beside the script is found when it is an input.
    write("rules/helper.py", "def text(v):\n    return 'v' + v\n");
    write("rules/lib/more.py", "SUFFIX = '!'\n");
    write("rules/gen_version.py", "import helper\nimport more\n(out / 'gen/version.h').write_text(helper.text(version) + more.SUFFIX)\n");
    genRule(R"(python ["gen_version.py"])", "    inputs  = [\"helper.py\", \"lib/more.py\"]\n");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "v1.2!");
    // Not an input, it isn't readable, as nothing else of the workspace is
    // (SANDBOX-001).
    genRule(R"(python ["gen_version.py"])", "    inputs  = [\"lib/more.py\"]\n");
    r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(logs().find("No module named 'helper'"), std::string::npos) << logs();
}

TEST_F(PythonTest, DSL025_ANonZeroExitFailsTheJob) {
    genRule(R"(python { import sys; print("leaving"); sys.exit(3) })");
    auto r = run();
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(logs().find("leaving"), std::string::npos) << logs();
}

TEST_F(PythonTest, DSL025_TheWorkspacesPython3IsUsedWhenItDefinesIt) {
    // python3 is granted without use host.python3 (rule 3); a workspace's
    // own definition of python3 is the one it runs, with its dirs.
    write("rules/hosts.rules", "host python3 {\n  dirs = [\"../lib/python3*\"]\n}\n");
    genRule(R"(python { (out / "gen/version.h").write_text(version) })");
    auto r = run();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed << logs();
    EXPECT_EQ(versionH(), "1.2");
}

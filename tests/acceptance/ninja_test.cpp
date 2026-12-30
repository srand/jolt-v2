// End-to-end tests of rule.ninja (NINJA-001): a handwritten build.ninja,
// hello, built as one job per edge or as one opaque ninja job. They need
// ninja and the gcc toolchain's gcc on the machine.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// hello/build.ninja of the Background: main.c and util.c compiled with cc
// and linked into hello.
std::string helloNinja(const std::string& extra = "", const std::string& compileExtra = "") {
    return "rule cc\n  command = gcc -c $in -o $out" + std::string(compileExtra.empty() ? "" : " " + compileExtra) +
           "\n  description = CC $out\n" + (compileExtra.empty() ? std::string() : "  deps = gcc\n  depfile = $out.d\n") +
           "rule link\n  command = gcc $in -o $out\n  description = LINK $out\n"
           "build main.o: cc main.c\nbuild util.o: cc util.c\nbuild hello: link main.o util.o\n" +
           extra;
}

const std::string inst = "hello@linux-amd64-gcc";

class NinjaTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        for (const char* p : {"ninja", "gcc"}) {
            if (!jolt::testing::OnPath(p)) GTEST_SKIP() << p << " isn't on PATH";
        }
        if (!HasShell()) GTEST_SKIP() << "there is no /bin/sh";
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "ninja-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "home/a/ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        jolt::testing::HelperOnPath();  // host jolttest
        write("jolt.workspace", OnThisOs(workspaceText));
        write("build/rules/hosts.rules", "host jolttest\n");
        write("hello/jolt.build", "task hello {\n  use rule.ninja\n}\n");
        write("hello/build.ninja", helloNinja());
        write("hello/main.c", "int util(void);\nint main(void) { return util(); }\n");
        write("hello/util.c", "int util(void) { return 0; }\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), rel == "jolt.workspace" ? OfThisMachine(text) : text); }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }

    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool ran(const SessionResult& r, const std::string& name) {
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name == name) return true;
        }
        return false;
    }
    static std::size_t ranOfKind(const SessionResult& r, const std::string& instance, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.name.starts_with(instance + " " + kind + " ")) ++n;
        }
        return n;
    }
    static std::string edge(const std::string& label, const std::string& instance = inst) { return instance + " ninja.edge " + label; }
};

}  // namespace

TEST_F(NinjaTest, NINJA001_S01_EachEdgeIsAJob) {
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    for (const char* label : {"main.o", "util.o", "hello"}) EXPECT_TRUE(ran(r, edge(label))) << label << "\n" << printed;
    EXPECT_EQ(ranOfKind(r, inst, "ninja.edge"), 3u) << printed;
    // The files artifact lists hello, the default target.
    EXPECT_TRUE(IsRegular(out("hello/files/build/hello"))) << printed;
    EXPECT_FALSE(Exists(out("hello/files/build/main.o")));
    // Nothing is written into the workspace (rule 3).
    EXPECT_FALSE(Exists(Join(ws, "hello/main.o")));
    EXPECT_FALSE(Exists(Join(ws, "hello/hello")));
    // A second build runs no edge.
    auto again = run({"hello"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, inst, "ninja.edge"), 0u) << printed;
}

TEST_F(NinjaTest, NINJA001_S02_AChangedSourceRebuildsOnlyItsEdges) {
    ASSERT_EQ(run({"hello"}).exit_code, 0) << printed;
    write("hello/util.c", "int util(void) { return 0 * 2; }\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("util.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("hello"))) << printed;
    EXPECT_FALSE(ran(r, edge("main.o"))) << printed;
}

TEST_F(NinjaTest, NINJA001_S03_AHeaderChangeRerunsTheCompilesThatReadIt) {
    write("hello/build.ninja", helloNinja("", "-MD -MF $out.d"));
    write("hello/util.h", "#define ANSWER 0\n");
    write("hello/main.c", "#include \"util.h\"\nint util(void);\nint main(void) { return util() + ANSWER; }\n");
    ASSERT_EQ(run({"hello"}).exit_code, 0) << printed;
    write("hello/util.h", "#define ANSWER (0 * 1)\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("main.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("hello"))) << printed;
    EXPECT_FALSE(ran(r, edge("util.o"))) << printed;
}

TEST_F(NinjaTest, NINJA001_S04_ABuildFileAnotherJobGenerates) {
    // The generator writes out/build.ninja for the sources of src/, which
    // it names by their paths, with the test program.
    write("build/rules/gen.rules", R"(rule gen {
  param srcdir: path
  use host.jolttest
  job {
    outputs = ["out/build.ninja"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/out/build.ninja", "rule cc\n  command = gcc -c $in -o $out\nrule link\n  command = gcc $in -o $out\nbuild main.o: cc ${srcdir}/main.c\nbuild util.o: cc ${srcdir}/util.c\nbuild gen: link main.o util.o\n"]
  }
  provide file = outputs("build.ninja")[0]
}
)");
    write("gen/jolt.build", "task gen {\n  g = use rule.gen { srcdir = \"src\" }\n  use rule.ninja { file = g.file }\n}\n");
    write("gen/src/main.c", "int util(void);\nint main(void) { return util(); }\n");
    write("gen/src/util.c", "int util(void) { return 0; }\n");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string g = "gen@linux-amd64-gcc";
    for (const char* label : {"main.o", "util.o", "gen"}) EXPECT_TRUE(ran(r, edge(label, g))) << label << "\n" << printed;
    EXPECT_TRUE(IsRegular(out("gen/files/build/gen"))) << printed;
}

TEST_F(NinjaTest, NINJA001_S05_TheOpaqueModeRunsNinjaOnce) {
    write("hello/jolt.build", "task hello {\n  use rule.ninja\n  ninja.opaque = true\n}\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ranOfKind(r, inst, "ninja"), 1u) << printed;
    EXPECT_EQ(ranOfKind(r, inst, "ninja.edge"), 0u) << printed;
    EXPECT_TRUE(IsRegular(out("hello/files/build/hello"))) << printed;
    EXPECT_FALSE(Exists(Join(ws, "hello/hello")));
}

TEST_F(NinjaTest, NINJA001_S06_AProgramThatIsntGranted) {
    write("hello/build.ninja", helloNinja("rule gen\n  command = python3 gen.py > $out\nbuild version.h: gen gen.py\ndefault hello version.h\n"));
    write("hello/gen.py", "print('#define VERSION 1')\n");
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(edge("version.h")), std::string::npos) << e << printed;
    EXPECT_NE(printed.find("python3"), std::string::npos) << printed;
}

TEST_F(NinjaTest, NINJA001_S07_AnAbsolutePathOutsideWhatTheJobsMayRead) {
    write("hello/build.ninja", helloNinja("", "") + "build vendor.o: link /opt/vendor/lib/libv.a\n");
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"vendor.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("/opt/vendor/lib/libv.a"), std::string::npos) << e;
}

TEST_F(NinjaTest, NINJA001_S08_AnOutputThatOverwritesASourceFile) {
    write("hello/build.ninja", helloNinja("rule copy\n  command = cp $in $out\nbuild util.c: copy main.c\n"));
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"util.c\""), std::string::npos) << e;
}

TEST_F(NinjaTest, NINJA001_S09_AMissingInputThatNoEdgeMakes) {
    write("hello/build.ninja", helloNinja("build extra.o: cc missing.c\ndefault hello extra.o\n"));
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"extra.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("missing.c"), std::string::npos) << e;
}

TEST_F(NinjaTest, NINJA001_S10_ATypedArtifactFromTheOutputs) {
    write("hello/jolt.build", "task hello {\n  r = use rule.ninja\n  export bin { program = r.out / \"hello\" }\n}\n");
    write("hello/main.c", "#include <stdio.h>\nint util(void);\nint main(int argc, char** argv) {\n  FILE* f = fopen(argv[1], \"w\");\n"
                          "  fputs(\"hello ran\\n\", f);\n  fclose(f);\n  return util();\n}\n");
    write("build/rules/run.rules", "rule run.program {\n  param program: path = deps.bin.program\n  job {\n"
                                   "    inputs  = [program]\n    outputs = [\"ran.txt\"]\n    run     = [program, \"${out}/ran.txt\"]\n  }\n"
                                   "  export out { files = outputs(\"\") }\n}\n");
    write("run/jolt.build", "task run {\n  requires = [hello]\n  use rule.run.program\n}\n");
    auto r = run({"run"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("hello"))) << printed;
    ASSERT_TRUE(IsRegular(out("run/out/ran.txt"))) << printed;
    EXPECT_EQ(ReadFile(out("run/out/ran.txt")), "hello ran\n");
}

// The import job's errors: a target that isn't in the file (rule 14), and
// a file that can't be parsed (rule 11).
TEST_F(NinjaTest, NINJA001_ATargetThatIsntInTheFileFailsTheImport) {
    write("hello/jolt.build", "task hello {\n  use rule.ninja\n  ninja.targets = [\"nope\"]\n}\n");
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"nope\""), std::string::npos) << e;
    EXPECT_NE(e.find("hello/build.ninja"), std::string::npos) << e;
}

TEST_F(NinjaTest, NINJA001_WithOpaqueATargetThatIsntInTheFileIsAnEvaluationError) {
    write("hello/jolt.build", "task hello {\n  use rule.ninja\n  ninja.opaque  = true\n  ninja.targets = [\"nope\"]\n}\n");
    auto r = run({"hello"});
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("\"nope\""), std::string::npos) << e << printed;
    EXPECT_NE(e.find("hello/build.ninja"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, inst, "ninja"), 0u);
}

TEST_F(NinjaTest, NINJA001_AFileThatCantBeParsedFailsTheImport) {
    write("hello/build.ninja", "build main.o cc main.c\n");
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("build.ninja:1"), std::string::npos) << e;
}

// Only the targets' edges are imported, and the files artifact lists the
// outputs a phony target stands for (rule 12); ninja.env reaches the jobs,
// with CC (rules 2 and 4).
TEST_F(NinjaTest, NINJA001_APhonyTargetStandsForItsOutputsAndEnvReachesTheJobs) {
    write("hello/build.ninja", helloNinja("rule env\n  command = echo \"$$GREETING $$CC\" > $out\nbuild env.txt: env\nbuild both: phony hello env.txt\n"));
    write("hello/jolt.build", "task hello {\n  use rule.ninja {\n    targets = [\"both\"]\n    env     = { \"GREETING\" = \"hi\" }\n  }\n}\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("hello/files/build/hello"))) << printed;
    ASSERT_TRUE(IsRegular(out("hello/files/build/env.txt"))) << printed;
    std::string env = ReadFile(out("hello/files/build/env.txt"));
    EXPECT_TRUE(env.starts_with("hi /")) << env;
}

// ../ inputs are read where the build directory is (rule 6).
TEST_F(NinjaTest, NINJA001_AnInputOutsideTheBuildDirectoryIsReadFromTheWorkspace) {
    write("common/util.c", "int util(void) { return 0; }\n");
    write("hello/build.ninja",
          "rule cc\n  command = gcc -c $in -o $out\nrule link\n  command = gcc $in -o $out\n"
          "build main.o: cc main.c\nbuild util.o: cc ../common/util.c\nbuild hello: link main.o util.o\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("hello/files/build/hello"))) << printed;
}

// A compile's header reached through ../, which no edge names, counts by
// content (rule 9): changing it runs the compile again. An edge that reads
// ../common/util.c makes the workspace the tree the build file reaches.
TEST_F(NinjaTest, NINJA001_AHeaderReachedThroughDotDotRerunsTheCompile) {
    write("hello/build.ninja", "rule cc\n  command = gcc -MD -MF $out.d -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                               "rule link\n  command = gcc $in -o $out\n"
                               "build main.o: cc main.c\nbuild util.o: cc ../common/util.c\nbuild hello: link main.o util.o\n");
    write("common/util.c", "int util(void) { return 0; }\n");
    write("common/c.h", "#define ANSWER 0\n");
    write("hello/main.c", "#include \"../common/c.h\"\nint util(void);\nint main(void) { return util() + ANSWER; }\n");
    auto first = run({"hello"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    auto again = run({"hello"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, inst, "ninja.edge"), 0u) << printed;
    write("common/c.h", "#define ANSWER (0 * 1)\n");
    auto r = run({"hello"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("main.o"))) << printed;
    EXPECT_TRUE(ran(r, edge("hello"))) << printed;
    EXPECT_FALSE(ran(r, edge("util.o"))) << printed;
}

// A header outside the tree the build file's relative paths reach (rule
// 9), here the build directory hello/, as no edge leaves it, isn't readable
// in the job, and isn't counted: changing it runs nothing again.
TEST_F(NinjaTest, NINJA001_AHeaderOutsideTheReachedTreeIsntReadableOrCounted) {
    write("hello/build.ninja", helloNinja("", "-MD -MF $out.d"));
    write("common/c.h", "#define ANSWER 1\n");
    write("hello/main.c", "#if __has_include(\"../common/c.h\")\n#include \"../common/c.h\"\n#else\n#define ANSWER 0\n#endif\n"
                          "int util(void);\nint main(void) { return util() + ANSWER; }\n");
    auto first = run({"hello"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // It wasn't read: hello exits with 0.
    EXPECT_TRUE(jolt::ident::Output({out("hello/files/build/hello")}).has_value()) << printed;
    write("common/c.h", "#define ANSWER 2\n");
    auto again = run({"hello"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, inst, "ninja.edge"), 0u) << printed;
    // Included without the guard, the compile fails.
    write("hello/main.c", "#include \"../common/c.h\"\nint util(void);\nint main(void) { return util() + ANSWER; }\n");
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find(edge("main.o")), std::string::npos) << errors(r) << printed;
}

// A build file that names the workspace's files by their absolute paths,
// as a generator writes them (rule 6): /<ws>/lib/a.c compiled with
// -I/<ws>/lib/include. Those paths extend the tree its compiles' headers
// are in (rule 9), so the header beside the source is read, and a change
// to it reruns the compile.
TEST_F(NinjaTest, NINJA001_AbsoluteWorkspacePathsExtendTheTree) {
    write("proj/jolt.build", "task abs {\n  use rule.ninja\n}\n");
    write("proj/build.ninja", "rule cc\n  command = gcc -MD -MF $out.d -I" + Join(ws, "lib/include") + " -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                              "rule link\n  command = gcc $in -o $out\nbuild a.o: cc " + Join(ws, "lib/a.c") + "\nbuild abs: link a.o\n");
    write("lib/a.c", "#include \"x.h\"\nint main(void) { return ANSWER; }\n");
    write("lib/include/x.h", "#define ANSWER 0\n");
    const std::string abs = "abs@linux-amd64-gcc";
    auto r = run({"abs"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(jolt::ident::Output({out("abs/files/build/abs")}).has_value()) << printed;
    auto again = run({"abs"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, abs, "ninja.edge"), 0u) << printed;
    write("lib/include/x.h", "#define ANSWER 3\n");
    auto changed = run({"abs"});
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << printed;
    EXPECT_TRUE(ran(changed, edge("a.o", abs))) << printed;
    EXPECT_FALSE(jolt::ident::Output({out("abs/files/build/abs")}).has_value()) << printed;  // exits with 3
}

// The common layout: build/build.ninja compiles ../src/a.c, which includes
// a.h beside it (rule 6), and a change to a.h reruns the compile (rule 9).
TEST_F(NinjaTest, NINJA001_ABuildDirectoryBesideItsSources) {
    write("build/jolt.build", "task app {\n  use rule.ninja\n}\n");
    write("build/build.ninja", "rule cc\n  command = gcc -MD -MF $out.d -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                               "rule link\n  command = gcc $in -o $out\nbuild a.o: cc ../src/a.c\nbuild app: link a.o\n");
    write("src/a.c", "#include \"a.h\"\nint main(void) { return ANSWER; }\n");
    write("src/a.h", "#define ANSWER 0\n");
    const std::string app = "app@linux-amd64-gcc";
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("app/files/build/app"))) << printed;
    auto again = run({"app"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, app, "ninja.edge"), 0u) << printed;
    write("src/a.h", "#define ANSWER (0 * 1)\n");
    auto changed = run({"app"});
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << printed;
    EXPECT_TRUE(ran(changed, edge("a.o", app))) << printed;
    EXPECT_TRUE(ran(changed, edge("app", app))) << printed;
}

// ../../ from a build directory two levels down, as an input and as a
// header its depfile lists.
TEST_F(NinjaTest, NINJA001_TwoLevelsUpFromTheBuildDirectory) {
    write("x/y/jolt.build", "task two {\n  use rule.ninja\n}\n");
    write("x/y/build.ninja", "rule cc\n  command = gcc -MD -MF $out.d -c $in -o $out\n  deps = gcc\n  depfile = $out.d\n"
                             "rule link\n  command = gcc $in -o $out\nbuild main.o: cc main.c\nbuild l.o: cc ../../lib/l.c\nbuild two: link main.o l.o\n");
    write("x/y/main.c", "#include \"../../lib/l.h\"\nint main(void) { return l() + EXTRA; }\n");
    write("lib/l.h", "#define EXTRA 0\nint l(void);\n");
    write("lib/l.c", "int l(void) { return 0; }\n");
    const std::string two = "two@linux-amd64-gcc";
    auto r = run({"two"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("two/files/build/two"))) << printed;
    write("lib/l.h", "#define EXTRA (0 * 1)\nint l(void);\n");
    auto header = run({"two"});
    ASSERT_EQ(header.exit_code, 0) << errors(header) << printed;
    EXPECT_TRUE(ran(header, edge("main.o", two))) << printed;
    EXPECT_FALSE(ran(header, edge("l.o", two))) << printed;  // l.c doesn't include it
    write("lib/l.c", "int l(void) { return 0 * 2; }\n");
    auto source = run({"two"});
    ASSERT_EQ(source.exit_code, 0) << errors(source) << printed;
    EXPECT_TRUE(ran(source, edge("l.o", two))) << printed;
    EXPECT_FALSE(ran(source, edge("main.o", two))) << printed;
}

// A ../ input that leaves the workspace fails the import (rule 6).
TEST_F(NinjaTest, NINJA001_ADotDotInputOutsideTheWorkspaceFailsTheImport) {
    write("hello/build.ninja", helloNinja("build x.o: cc ../../x.c\ndefault hello x.o\n"));
    auto r = run({"hello"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find(inst + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"x.o\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"../../x.c\""), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, inst, "ninja.edge"), 0u) << printed;
}

// A generated build.ninja that names a header of a dependency's artifact by
// the absolute path where its generator saw it staged (rule 6): the compile
// reads it from that artifact, waits for its producer, and runs again when
// it changes.
TEST_F(NinjaTest, NINJA001_AFileOfADependencysStagedArtifact) {
    auto hdrRules = [&](const std::string& value) {
        write("build/rules/hdr.rules", "rule hdr {\n  use host.jolttest\n  job {\n    outputs = [\"include/v.h\"]\n"
                                       "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/include/v.h\", \"#define V " +
                                           value + "\\n\"]\n  }\n  provide hdr = outputs(\"v.h\")[0]\n}\n");
    };
    hdrRules("0");
    write("dep/jolt.build", "task dep {\n  h = use rule.hdr\n  export vh { hdr = h.hdr }\n}\n");
    write("build/rules/gen.rules", R"(rule gen {
  param srcdir: path
  param hdr: path = deps.vh.hdr
  use host.jolttest
  job {
    outputs = ["out/build.ninja"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/out/build.ninja", "rule cc\n  command = gcc -include ${hdr} -c $in -o $out\nrule link\n  command = gcc $in -o $out\nbuild main.o: cc ${srcdir}/main.c | ${hdr}\nbuild gen: link main.o\n"]
  }
  provide file = outputs("build.ninja")[0]
}
)");
    write("gen/jolt.build", "task gen {\n  requires = [dep]\n  g = use rule.gen { srcdir = \"src\" }\n  use rule.ninja { file = g.file }\n}\n");
    write("gen/src/main.c", "int main(void) { return V; }\n");
    const std::string g = "gen@linux-amd64-gcc";
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("main.o", g))) << printed;
    EXPECT_TRUE(IsRegular(out("gen/files/build/gen"))) << printed;
    auto again = run({"gen"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, g, "ninja.edge"), 0u) << printed;
    hdrRules("(0 * 1)");
    auto changed = run({"gen"});
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << printed;
    EXPECT_TRUE(ran(changed, edge("main.o", g))) << printed;
}

// A generated build.ninja whose compile reads the root of a dependency's
// laid-out tree artifact (DSL-037 rule 9), the directory where its
// generator saw it staged (rule 6): the edge gets the artifact's files.
TEST_F(NinjaTest, DSL037_AnEdgeReadsTheRootOfADependencysLaidOutArtifact) {
    write("dep/jolt.build", "task dep {\n  use rule.tree {\n    files = { \"include/v.h\" = \"v.h\" }\n  }\n}\n");
    write("dep/v.h", "#define V 0\n");
    write("build/rules/gen.rules", R"(rule gen {
  param srcdir: path
  param d: path = deps.tree.dir
  use host.jolttest
  job {
    outputs = ["out/build.ninja"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/out/build.ninja", "rule cc\n  command = gcc -I ${d}/include -c $in -o $out\nrule link\n  command = gcc $in -o $out\nbuild main.o: cc ${srcdir}/main.c | ${d}\nbuild gen: link main.o\n"]
  }
  provide file = outputs("build.ninja")[0]
}
)");
    write("gen/jolt.build", "task gen {\n  requires = [dep]\n  g = use rule.gen { srcdir = \"src\" }\n  use rule.ninja { file = g.file }\n}\n");
    write("gen/src/main.c", "#include \"v.h\"\nint main(void) { return V; }\n");
    const std::string g = "gen@linux-amd64-gcc";
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("main.o", g))) << printed;
    EXPECT_TRUE(IsRegular(out("gen/files/build/gen"))) << printed;
}

// With opaque = true, the import job is shown as a job (rule 13), and a
// target that isn't in a build file another job generates fails it, as
// the file can only be read once it exists (rule 14).
TEST_F(NinjaTest, NINJA001_TheOpaqueImportJobIsShownAndFailsForAnUnknownTargetOfAGeneratedFile) {
    write("hello/jolt.build", "task hello {\n  use rule.ninja\n  ninja.opaque = true\n}\n");
    auto shown = run({"hello"});
    ASSERT_EQ(shown.exit_code, 0) << errors(shown) << printed;
    bool importShown = false;
    for (const auto& j : shown.jobs) {
        if (j.kind == "job" && j.name.starts_with(inst + " ninja.import")) importShown = true;
    }
    EXPECT_TRUE(importShown) << printed;
    write("build/rules/gen.rules", R"(rule gen {
  use host.jolttest
  job {
    outputs = ["out/build.ninja"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/out/build.ninja", "rule cc\n  command = gcc -c $in -o $out\nbuild main.o: cc main.c\n"]
  }
  provide file = outputs("build.ninja")[0]
}
)");
    write("gen/jolt.build", "task gen {\n  g = use rule.gen\n  use rule.ninja {\n    file    = g.file\n    opaque  = true\n    targets = [\"nope\"]\n  }\n}\n");
    auto r = run({"gen"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    const std::string g = "gen@linux-amd64-gcc";
    EXPECT_NE(e.find(g + " ninja.import"), std::string::npos) << e << printed;
    EXPECT_NE(e.find("\"nope\""), std::string::npos) << e;
    EXPECT_NE(e.find("out/build.ninja"), std::string::npos) << e;
    EXPECT_EQ(ranOfKind(r, g, "ninja"), 0u) << printed;
}

// deps = msvc (rule 9): clang-cl's /showIncludes output names the headers
// a compile read, which count by content, and its lines aren't shown. The
// CRT and SDK headers are xwin's (shell.nix's JOLT_TEST_XWIN), copied into
// win/sdk beside the build directory win/build, whose edges compile
// ../main.c and ../util.c: the tree they reach, win/, holds the SDK. Its
// options are written as cl takes them, /c, /Fo and /showIncludes, which
// aren't absolute paths on a deps = msvc edge (rule 6).
TEST_F(NinjaTest, NINJA001_AnEdgeWithDepsMsvc) {
    if (!jolt::testing::OnPath("clang-cl")) GTEST_SKIP() << "clang-cl isn't on PATH: run the tests in nix-shell (shell.nix)";
    const std::string xwin(gopp::os::Getenv("JOLT_TEST_XWIN").view());
    if (xwin.empty()) GTEST_SKIP() << "JOLT_TEST_XWIN isn't set: run the tests in nix-shell (shell.nix)";
    auto copyTree = [](const std::string& from, const std::string& to) {
        MkdirAll(to);
        for (const auto& rel : WalkTree(from)) {
            const std::string src = Join(from, rel), dst = Join(to, rel);
            if (IsDir(src)) {
                MkdirAll(dst);
                continue;
            }
            ASSERT_TRUE(CopyFile(src, dst)) << src;
            Chmod(dst, 0644);
        }
    };
    auto crts = ReadDirNames(Join(xwin, "VC/Tools/MSVC"));
    auto sdks = ReadDirNames(Join(xwin, "Windows Kits/10/Include"));
    ASSERT_EQ(crts.size(), 1u);
    ASSERT_EQ(sdks.size(), 1u);
    copyTree(Join(xwin, "VC/Tools/MSVC", crts[0], "include"), Join(ws, "win/sdk/crt"));
    copyTree(Join(xwin, "Windows Kits/10/Include", sdks[0], "ucrt"), Join(ws, "win/sdk/ucrt"));
    write("build/rules/hosts.rules", "host jolttest\nhost clang-cl\n");
    write("win/build/jolt.build", "task win {\n  use rule.ninja {\n    use host.clang-cl\n  }\n}\n");
    write("win/build/build.ninja", "rule cl\n  command = clang-cl /nologo /showIncludes /imsvc ../sdk/crt /imsvc ../sdk/ucrt /c $in /Fo$out\n"
                                   "  deps = msvc\n  description = CL $out\n"
                                   "build main.obj: cl ../main.c\nbuild util.obj: cl ../util.c\nbuild all: phony main.obj util.obj\ndefault all\n");
    write("win/main.c", "#include <stdio.h>\n#include \"util.h\"\nint main(void) { printf(\"%d\\n\", ANSWER); return 0; }\n");
    write("win/util.h", "#define ANSWER 1\n");
    write("win/util.c", "int util(void) { return 0; }\n");
    MakeTreeWritable(Join(ws, "win/sdk"));
    const std::string win = "win@linux-amd64-gcc";
    auto r = run({"win"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran(r, edge("main.obj", win))) << printed;
    EXPECT_EQ(printed.find("Note: including file"), std::string::npos) << printed;
    auto again = run({"win"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(ranOfKind(again, win, "ninja.edge"), 0u) << printed;
    write("win/util.h", "#define ANSWER (1 * 1)\n");
    auto header = run({"win"});
    ASSERT_EQ(header.exit_code, 0) << errors(header) << printed;
    EXPECT_TRUE(ran(header, edge("main.obj", win))) << printed;
    EXPECT_FALSE(ran(header, edge("util.obj", win))) << printed;
    // A header of the SDK, beside the build directory, counts too.
    write("win/sdk/ucrt/stdio.h", ReadFile(Join(ws, "win/sdk/ucrt/stdio.h")) + "\n/* changed */\n");
    auto sdk = run({"win"});
    ASSERT_EQ(sdk.exit_code, 0) << errors(sdk) << printed;
    EXPECT_TRUE(ran(sdk, edge("main.obj", win))) << printed;
    EXPECT_FALSE(ran(sdk, edge("util.obj", win))) << printed;
}

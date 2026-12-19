// End-to-end tests of rule.cmake.template (CMAKE-004): CMake configure_file
// templates expanded by Jolt itself, compiled by rule.cxx.library in the
// same task, and compared with the files cmake -P writes.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// CMAKE-004's Background.
const char* configIn = R"(#define CALC_VERSION "@CALC_VERSION@"
#cmakedefine HAVE_UNISTD_H
#cmakedefine HAVE_WINDOWS_H
#cmakedefine CALC_NAME "@CALC_NAME@"
#cmakedefine01 HAVE_THREADS
)";

const char* calcValues = R"({
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "1",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    })";

std::string calcBuild(const std::string& templates = "[\"config.h.in\"]", const std::string& values = calcValues, const std::string& extra = "",
                      const std::string& include = "") {
    // In canonical format (DSL-017): extra sets template_dir, whose name
    // the others are aligned with.
    const std::string pad = extra.empty() ? "" : "   ";
    return R"(task calc {
  cfg = use rule.cmake.template {
    templates )" +
           pad + "= " + templates + R"(
    values    )" +
           pad + "= " + values + "\n" + extra + R"(  }
  use rule.cxx.library {
    sources     = ["calc.c"]
    incpaths   += cfg.incpaths
    candidates += cfg.headers
  }
}
)" + include;
}

const char* calcC = R"(#include "config.h"
const char* calc_version(void) { return CALC_VERSION; }
int calc_threads(void) { return HAVE_THREADS; }
)";

const char* expected = R"(#define CALC_VERSION "1.2.3"
#define HAVE_UNISTD_H
/* #undef HAVE_WINDOWS_H */
#define CALC_NAME "calc"
#define HAVE_THREADS 1
)";

class CMakeTemplateTest : public ::testing::Test {
protected:
    std::string ws, cache, printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "cmaketpl-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config linux-amd64-clang {
  os        = "linux"
  arch      = "amd64"
  toolchain = "clang"
}
config windows-amd64-msvc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "msvc"
}
)");
        write("calc/jolt.build", calcBuild());
        write("calc/config.h.in", configIn);
        write("calc/calc.c", calcC);
    }
    void TearDown() override {
        if (ws.empty()) return;
        MakeTreeWritable(Dir(ws));
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    SessionResult run(std::vector<std::string> requests, bool jobs = true) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = jobs;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const SessionResult& r, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind == kind) out.push_back(&j);
            }
        }
        return out;
    }
    // The paths of the local cache's artifact files whose path ends with
    // suffix.
    std::vector<std::string> inCache(const std::string& suffix) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(cache)) {
            if (rel.ends_with("/files/" + suffix) && IsRegular(Join(cache, rel))) out.push_back(Join(cache, rel));
        }
        return out;
    }
    // The one expanded file in the cache whose path ends with suffix.
    std::string expanded(const std::string& suffix) {
        auto files = inCache(suffix);
        EXPECT_EQ(files.size(), 1u) << suffix;
        return files.empty() ? std::string() : ReadFile(files.front());
    }
    bool ran(const std::string& job, const std::string& config = "linux-amd64-gcc") const {
        return printed.find("succeeded calc@" + config + " " + job + " (") != std::string::npos;
    }
};

}  // namespace

// S01, rules 1, 3, 4, 6, 7 and 11.
TEST_F(CMakeTemplateTest, CMAKE004_S01_ReferencesAndDefinesAreExpanded) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto t = jobs(r, "cmake.template");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0]->outputs, std::vector<std::string>{"config.h"});
    // Jolt performs it: no command and no host program.
    EXPECT_TRUE(t[0]->run.empty());
    EXPECT_TRUE(t[0]->hosts.empty());
    EXPECT_TRUE(ran("cmake.template config.h")) << printed;
    EXPECT_EQ(expanded("config.h"), expected);
}

// S02, rule 10.
TEST_F(CMakeTemplateTest, CMAKE004_S02_TheTasksCompileIncludesTheExpandedHeader) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto t = jobs(r, "cmake.template");
    ASSERT_EQ(t.size(), 1u);
    auto compiles = jobs(r, "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    // It reads config.h, a candidate of the template's job, which it waits for.
    const auto& in = compiles[0]->inputs;
    EXPECT_TRUE(std::any_of(in.begin(), in.end(), [&](const jolt::dsl::Value& v) { return v.producer == t[0]->id && v.text == "config.h"; }))
        << "the compile doesn't read config.h of " << t[0]->id;
    EXPECT_TRUE(ran("cxx.compile calc.c.o")) << printed;
    EXPECT_LT(printed.find("succeeded calc@linux-amd64-gcc cmake.template config.h"), printed.find("succeeded calc@linux-amd64-gcc cxx.compile calc.c.o"))
        << printed;
}

// S03, rules 6, 7 and 8.
TEST_F(CMakeTemplateTest, CMAKE004_S03_AFalseValueUndefinesAndGivesZero) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "OFF",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "no",
    })"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string h = expanded("config.h");
    EXPECT_NE(h.find("\n/* #undef HAVE_UNISTD_H */\n"), std::string::npos) << h;
    EXPECT_NE(h.find("\n#define HAVE_THREADS 0\n"), std::string::npos) << h;
}

// S04, rule 8.
TEST_F(CMakeTemplateTest, CMAKE004_S04_AValueEndingInNotFoundIsFalse) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "UNISTD-NOTFOUND",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    })"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string h = expanded("config.h");
    EXPECT_NE(h.find("\n/* #undef HAVE_UNISTD_H */\n"), std::string::npos) << h;
}

// S05, rule 8.
TEST_F(CMakeTemplateTest, CMAKE004_S05_AnyValueThatIsntOffIsTrue) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "0.0",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    })"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string h = expanded("config.h");
    EXPECT_NE(h.find("\n#define HAVE_UNISTD_H\n"), std::string::npos) << h;
}

// S06, rule 5.
TEST_F(CMakeTemplateTest, CMAKE004_S06_AReferenceWithoutAValueFailsTheJob) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "HAVE_UNISTD_H" = "1",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    })"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("calc@linux-amd64-gcc cmake.template config.h: config.h.in:1: no value for CALC_VERSION"), std::string::npos) << e;
    EXPECT_NE(printed.find("failed calc@linux-amd64-gcc cmake.template config.h ("), std::string::npos) << printed;
    // The compile doesn't run, and the job writes no output.
    EXPECT_FALSE(ran("cxx.compile calc.c.o")) << printed;
    EXPECT_EQ(printed.find("calc@linux-amd64-gcc cxx.compile calc.c.o ("), std::string::npos) << printed;
    EXPECT_TRUE(inCache("config.h").empty());
}

// S07, rules 4 and 9.
TEST_F(CMakeTemplateTest, CMAKE004_S07_DollarReferencesAreKeptSoAShellScriptCanBeATemplate) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\", \"run.sh.in\"]"));
    WriteFile(Join(ws, "calc/run.sh.in"), "echo ${HOME} @CALC_VERSION@\n", 0777);
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cmake.template run.sh")) << printed;
    auto files = inCache("run.sh");
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(ReadFile(files[0]), "echo ${HOME} 1.2.3\n");
    EXPECT_TRUE(IsExecutable(files[0]));
    EXPECT_FALSE(IsExecutable(inCache("config.h").at(0)));
}

// S08, rule 9: the same bytes as cmake -P's configure_file, for the
// Background's template and one that tries the edges of CMake's reading
// and writing of lines and of #cmakedefine names. Templates that hold a
// NUL byte are outside the equivalence (rule 9): none is tried here.
TEST_F(CMakeTemplateTest, CMAKE004_S08_TheExpandedFileIsTheOneCMakeWrites) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto cmake = OnPath("cmake");
    if (!cmake) GTEST_SKIP() << "cmake isn't on PATH";
    const std::string edges = std::string("#  \tcmakedefine\tCALC_NAME \"@CALC_NAME@\" #  \tcmakedefine x\r\n") +
                              "/* #cmakedefine01 HAVE_THREADS */ user@example.com @@ @@CALC_NAME@ x@CALC_NAME@CALC_NAME@\n" +
                              "${CALC_NAME} $ENV{HOME} $CACHE{X} \\@CALC_NAME\\@ \\n \"q\" \\\"\n" + "#cmakedefine HAVE_WINDOWS_H @CALC_NAME@\n" +
                              "#cmakedefine01 HAVE_WINDOWS_H\n" +
                              // Empty names, as CMake's regular expression allows (rules 6, 7).
                              "#cmakedefine \n" + "#cmakedefine @CALC_NAME@\n" + "# cmakedefine\t ;HAVE_UNISTD_H # cmakedefine HAVE_UNISTD_H\n" +
                              "#cmakedefine01 \n" + "#cmakedefine01 -x @CALC_NAME@\n" + "#cmakedefine01 #cmakedefine01 HAVE_THREADS\n" + "a\rb\r\r\n\n\t\n" + "\xff\xfe latin1 \xe5\xe4\xf6 utf8 \xc3\xa5\n" + "last line\r";
    write("calc/edges.h.in", edges);
    write("calc/jolt.build", calcBuild("[\"config.h.in\", \"edges.h.in\"]"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string dir = Join(ws, "cmake");
    MkdirAll(dir);
    std::string script = R"(set(CALC_VERSION "1.2.3")
set(HAVE_UNISTD_H "1")
set(CALC_NAME "calc")
set(HAVE_THREADS "ON")
)";
    for (const char* name : {"config.h", "edges.h"}) {
        script += std::format("configure_file(\"{}\" \"{}\" @ONLY)\n", Join(ws, "calc", std::string(name) + ".in"), Join(dir, name));
    }
    WriteFile(Join(dir, "script.cmake"), script);
    std::string failed;
    jolt::ident::OutputOptions o;
    o.dir = dir;
    o.failed_output = &failed;
    ASSERT_TRUE(jolt::ident::Output({*cmake, "-P", Join(dir, "script.cmake")}, o)) << failed;
    EXPECT_EQ(ReadFile(Join(dir, "config.h")), expected);
    for (const char* name : {"config.h", "edges.h"}) EXPECT_EQ(expanded(name), ReadFile(Join(dir, name))) << name;
}

// S09, rule 3.
TEST_F(CMakeTemplateTest, CMAKE004_S09_ATemplateWithoutInOrCMakeIsAnEvaluationError) {
    write("calc/jolt.build", calcBuild("[\"config.h\"]"));
    write("calc/config.h", configIn);
    auto r = run({"calc@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"calc\"", "\"config.h\"", "templates", "calc/jolt.build:3:", "must end in .in or .cmake"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// S10, rule 3.
TEST_F(CMakeTemplateTest, CMAKE004_S10_ACMakeSuffixIsDroppedToo) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/version.h.cmake", "#define V \"@CALC_VERSION@\"\n");
    write("calc/jolt.build", calcBuild("[\"config.h.in\", \"version.h.cmake\"]"));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto t = jobs(r, "cmake.template");
    ASSERT_EQ(t.size(), 2u);
    EXPECT_EQ(t[0]->outputs, std::vector<std::string>{"config.h"});
    EXPECT_EQ(t[1]->outputs, std::vector<std::string>{"version.h"});
    EXPECT_TRUE(ran("cmake.template config.h")) << printed;
    EXPECT_TRUE(ran("cmake.template version.h")) << printed;
    EXPECT_EQ(expanded("version.h"), "#define V \"1.2.3\"\n");
}

// S11, rules 2, 3 and 10.
TEST_F(CMakeTemplateTest, CMAKE004_S11_TemplateDirPlacesTheExpandedFilesBelowADirectory) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", calcValues, "    template_dir = \"calc\"\n"));
    write("calc/calc.c", std::string("#include \"calc/config.h\"\n") + (calcC + std::string(calcC).find('\n') + 1));
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto t = jobs(r, "cmake.template");
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0]->outputs, std::vector<std::string>{"calc/config.h"});
    EXPECT_TRUE(ran("cmake.template calc/config.h")) << printed;
    EXPECT_EQ(expanded("calc/config.h"), expected);
    EXPECT_TRUE(ran("cxx.compile calc.c.o")) << printed;
    // An invalid template_dir is an evaluation error at its assignment (rule 2).
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", calcValues, "    template_dir = \"../calc\"\n"));
    r = run({"calc@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"calc\"", "template_dir", "\"../calc\"", "calc/jolt.build:10:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// S12, rule 3.
TEST_F(CMakeTemplateTest, CMAKE004_S12_TwoTemplatesWithTheSameOutputAreAnEvaluationError) {
    write("calc/jolt.build", calcBuild("[\"config.h.in\", \"sub/config.h.in\"]"));
    write("calc/sub/config.h.in", configIn);
    auto r = run({"calc@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    const std::string e = errors(r);
    for (const char* s : {"\"calc\"", "\"config.h\"", "\"config.h.in\"", "\"sub/config.h.in\"", "calc/jolt.build:3:"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// Rule 2: empty templates, and a key of values that isn't a name.
TEST_F(CMakeTemplateTest, CMAKE004_Rule2_EmptyTemplatesAndBadKeysAreEvaluationErrors) {
    write("calc/jolt.build", calcBuild("[]"));
    auto r = run({"calc@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    for (const char* s : {"\"calc\"", "templates", "is empty", "calc/jolt.build:3:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "CALC VERSION" = "1.2.3",
    })"));
    r = run({"calc@linux-amd64-gcc"}, false);
    ASSERT_NE(r.exit_code, 0) << printed;
    e = errors(r);
    for (const char* s : {"\"calc\"", "values", "\"CALC VERSION\"", "calc/jolt.build:4:"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// S13, rule 12.
TEST_F(CMakeTemplateTest, CMAKE004_S13_ChangingAValueRunsTheJobAgain) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // Nothing changed: found in the cache.
    r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran("cmake.template config.h")) << printed;
    write("calc/jolt.build", calcBuild("[\"config.h.in\"]", R"({
      "CALC_VERSION" = "1.2.4",
      "HAVE_UNISTD_H" = "1",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    })"));
    r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cmake.template config.h")) << printed;
    bool found = false;
    for (const auto& f : inCache("config.h")) found = found || ReadFile(f).starts_with("#define CALC_VERSION \"1.2.4\"\n");
    EXPECT_TRUE(found);
    // The template's executable flag counts too.
    Chmod(Join(ws, "calc/config.h.in"), 0755);
    r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cmake.template config.h")) << printed;
}

// A task with rule.cmake.template alone, which needs no toolchain, as the
// machine has neither clang nor msvc for the compile of the Background,
// and publishes the expanded header with an export block that reads the
// result (CMAKE-004 rule 10).
const char* calcTemplateOnly = R"(task calc {
  cfg = use rule.cmake.template {
    templates = ["config.h.in"]
    values    = {
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "1",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    }
  }
  export headers {
    files = cfg.headers
  }
}
)";

// S14, rule 12 and IDENT-INV-001.
TEST_F(CMakeTemplateTest, CMAKE004_S14_TheSameTemplateAndValuesAreFoundInTheCacheInAnotherConfiguration) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcTemplateOnly);
    auto r = run({"calc@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cmake.template config.h")) << printed;
    r = run({"calc@linux-amd64-clang"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran("cmake.template config.h", "linux-amd64-clang")) << printed;
    EXPECT_EQ(inCache("config.h").size(), 1u);
}

// S15, rules 1 and 11.
TEST_F(CMakeTemplateTest, CMAKE004_S15_TheTemplateWorksWhereRuleCMakeDoesnt) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", calcTemplateOnly);
    auto r = run({"calc@windows-amd64-msvc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto t = jobs(r, "cmake.template");
    ASSERT_EQ(t.size(), 1u);
    // It runs no cmake, nor any other program.
    EXPECT_TRUE(t[0]->run.empty());
    EXPECT_TRUE(t[0]->hosts.empty());
    EXPECT_TRUE(ran("cmake.template config.h", "windows-amd64-msvc")) << printed;
    EXPECT_EQ(expanded("config.h"), expected);
}

// Rule 10: use cfg passes the result on to rule.cxx.library, which compiles
// the expanded sources and exports the expanded headers in its headers
// artifact, which a task that requires it includes through the directory
// the task exports, as for rule.cxx.embed (CXX-014).
TEST_F(CMakeTemplateTest, CMAKE004_Rule10_UseResultCompilesTheSourcesAndExportsTheHeaders) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("calc/jolt.build", R"(task calc {
  cfg = use rule.cmake.template {
    templates = ["config.h.in", "version.c.in"]
    values    = {
      "CALC_VERSION" = "1.2.3",
      "HAVE_UNISTD_H" = "1",
      "CALC_NAME" = "calc",
      "HAVE_THREADS" = "ON",
    }
  }
  use rule.cxx.library {
    sources = ["calc.c"]
    use cfg
  }
  export headers {
    incpaths += cfg.incpaths
  }
}
)");
    write("calc/version.c.in", "#include \"config.h\"\nconst char* calc_built = \"@CALC_NAME@ \" CALC_VERSION;\n");
    write("app/jolt.build", "task app {\n  requires    = [calc]\n  cxx.sources = [\"app.c\"]\n  use rule.cxx.library\n}\n");
    write("app/app.c", "#include \"config.h\"\nint app_threads(void) { return HAVE_THREADS; }\n");
    auto r = run({"calc@linux-amd64-gcc", "app@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran("cmake.template version.c")) << printed;
    // The expanded source's compile.
    auto compiles = jobs(r, "cxx.compile");
    EXPECT_TRUE(std::any_of(compiles.begin(), compiles.end(), [](const jolt::dsl::DeclaredJob* j) {
        auto s = j->fields.find("source");
        return s != j->fields.end() && s->second.text == "version.c" && !s->second.producer.empty();
    })) << printed;
    EXPECT_NE(printed.find("succeeded app@linux-amd64-gcc cxx.compile app.c.o ("), std::string::npos) << printed;
}

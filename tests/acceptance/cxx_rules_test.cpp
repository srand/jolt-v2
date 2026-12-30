// End-to-end tests of the builtin rules rule.cxx.library and
// rule.cxx.executable (CXX-002, CXX-003), and of typed export fields
// (DSL-009).
#include "builtin/builtin.hpp"
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "acceptance/compose.hpp"
#include "acceptance/elf.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <map>
#include <cstdlib>
#include <sstream>
#include <tuple>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

std::string readFile(const std::string& p) {
    return ReadFile(p);
}

class CxxRulesTest : public WorkspaceTest {
protected:
    void SetUp() override {
        makeWorkspace("cxxrules-");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  export headers {
    incpaths = ["include"]
    defines  = ["LIB_API=1"]
  }
}
)");
        write("lib/include/lib/lib.h", "#pragma once\nint a();\nint b();\n");
        write("lib/src/a.cpp", "#include \"lib/lib.h\"\nint a() { return 1; }\n");
        write("lib/src/b.cpp", "#include \"lib/lib.h\"\nint b() { return 2; }\n");

        // base <- util (libs pthread) <- app
        write("base/jolt.build", R"(task base {
  use rule.cxx.library
  cxx.sources = ["base.cpp"]
  cxx.headers = ["base.h"]
  export headers { incpaths = ["."] }
}
)");
        write("base/base.h", "#pragma once\nint base();\n");
        write("base/base.cpp", "#include \"base.h\"\nint base() { return 40; }\n");
        write("util/jolt.build", R"(task util {
  use rule.cxx.library
  requires    = [base]
  cxx.sources = ["util.cpp"]
  cxx.headers = ["util.h"]
  cxx.libs    = ["pthread"]
  export headers { incpaths = ["."] }
}
)");
        write("util/util.h", "#pragma once\nint util();\n");
        write("util/util.cpp", "#include \"util.h\"\n#include \"base.h\"\nint util() { return base() + 2; }\n");
        write("app/jolt.build", R"(task app {
  use rule.cxx.executable
  requires    = [util]
  cxx.sources = ["main.cpp"]
}
)");
        write("app/main.cpp", "#include <cstdio>\n#include \"util.h\"\nint main() { std::printf(\"%d\\n\", util()); }\n");
    }

    // Its output, run without LD_LIBRARY_PATH, so that it finds its
    // libraries by itself.
    static std::string runProgram(const std::string& p) {
        jolt::ident::OutputOptions o;
        o.unset = {"LD_LIBRARY_PATH"};
        return jolt::ident::Output({p}, o).value_or("");
    }
    static std::string joined(const std::vector<std::string>& v) {
        std::string s;
        for (const auto& x : v) s += (s.empty() ? "" : "\n") + x;
        return s;
    }
    static std::vector<const jolt::dsl::DeclaredJob*> jobs(const InstanceInfo* i, const std::string& kind) {
        std::vector<const jolt::dsl::DeclaredJob*> out;
        if (!i) return out;
        for (const auto& j : i->jobs) {
            if (j.kind == kind) out.push_back(&j);
        }
        return out;
    }
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) {
            if (!s.empty()) s += " ";
            for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
        }
        return s;
    }
};

}  // namespace

TEST(CxxRules, TheBuiltinRulesAreInCanonicalFormat) {
    for (const auto& [name, text] : jolt::builtin::RuleFiles()) {
        auto r = jolt::dsl::Parse(jolt::dsl::SourceFile{name, text, jolt::dsl::FileKind::rules});
        ASSERT_FALSE(r.error) << r.error->String();
        auto f = jolt::dsl::Format(*r.file);
        ASSERT_TRUE(std::holds_alternative<std::string>(f));
        EXPECT_EQ(std::get<std::string>(f), text) << name;
    }
}

TEST_F(CxxRulesTest, CXX002_S01_AStaticLibraryIsBuiltWithGcc) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile").size(), 2u);
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a")));
}

TEST_F(CxxRulesTest, CXX002_S02_ASharedLibraryIsBuiltWhenSharedIsTrue) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  cxx.shared  = true
  export headers {
    incpaths = ["include"]
    defines  = ["LIB_API=1"]
  }
}
)");
    auto r = run({"lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto* lib = instance(r, "lib@linux-amd64-gcc");
    // On macOS all code is position-independent.
    for (const auto* c : jobs(lib, "cxx.compile")) EXPECT_EQ(args(*c).find(" -fPIC ") == std::string::npos, OnMacOS) << args(*c);
    std::string so = Join(ws, ".jolt/out/linux-amd64-gcc/lib/shared/" + SharedName("liblib"));
    ASSERT_TRUE(IsRegular(so));
    if (OnMacOS) {
        EXPECT_EQ(joined(jolt::testing::MachOStrings(readFile(so), 0xd)), "@rpath/liblib.dylib");  // LC_ID_DYLIB
        return;
    }
    std::string soname = joined(jolt::testing::DynamicStrings(readFile(so), 14));  // DT_SONAME
    EXPECT_EQ(soname, "liblib.so");
}

TEST_F(CxxRulesTest, CXX002_S04_DependentsGetTheExportedIncludePathsAndDefines) {
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_NE(args(*compiles[0]).find("-I<lib/include>"), std::string::npos) << args(*compiles[0]);
    EXPECT_NE(args(*compiles[0]).find("-DLIB_API=1"), std::string::npos) << args(*compiles[0]);
}

TEST_F(CxxRulesTest, CXX002_S05_TheLibrarysOwnCompilesSeeItsExportedIncludePaths) {
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto* c : jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile")) {
        EXPECT_NE(args(*c).find("-I<lib/include>"), std::string::npos) << args(*c);
    }
}

TEST_F(CxxRulesTest, CXX002_S07_ASourceWithAnUnknownExtensionIsAnError) {
    write("lib/src/notes.txt", "");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"src/a.cpp\", \"src/notes.txt\"]\n}\n");
    auto r = run({"lib"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/src/notes.txt"), std::string::npos) << errors(r);
}

TEST_F(CxxRulesTest, CXX002_CSourcesGetCStdAndCflags) {
    write("lib/src/c.c", "int c(void) { return 3; }\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources  = glob("src/*.c*")
  cxx.cflags   = ["-DIS_C"]
  cxx.cxxflags = ["-DIS_CXX"]
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const auto* c : jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile")) {
        bool isC = args(*c).find("c.c") != std::string::npos;
        EXPECT_NE(args(*c).find(isC ? "-x c -std=c17" : "-x c++ -std=c++20"), std::string::npos) << args(*c);
        EXPECT_NE(args(*c).find(isC ? "-DIS_C" : "-DIS_CXX"), std::string::npos) << args(*c);
        // Each language's list only for its own sources (CXX-002 rule 5).
        EXPECT_EQ(args(*c).find(isC ? "-DIS_CXX" : "-DIS_C "), std::string::npos) << args(*c);
    }
}

// DSL-008 (rule on builtin rules): rule.cxx.executable provides its program,
// so that a later use line of the same task reads it through a path param:
// that job waits for the link and reads the program.
TEST_F(CxxRulesTest, DSL008_CxxExecutableProvidesItsProgramToALaterRule) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("build/rules/copy.rules", R"(host jolttest

rule copy.file {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["copy"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/copy"]
  }
  export copied {
    file: path = outputs("copy")[0]
  }
}
)");
    write("app/jolt.build", R"(task app {
  requires = [util]
  exe = use rule.cxx.executable {
    sources = ["main.cpp"]
  }
  use rule.copy.file { file = exe.program }
}
)");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto link = DeclaredJobs(r, "app@linux-amd64-gcc", "cxx.link"), copy = DeclaredJobs(r, "app@linux-amd64-gcc", "job");
    ASSERT_EQ(link.size(), 1u);
    ASSERT_EQ(copy.size(), 1u);
    EXPECT_TRUE(ReadsOutputOf(*copy[0], *link[0]));
    EXPECT_TRUE(RanBefore(r, "app@linux-amd64-gcc cxx.link", "app@linux-amd64-gcc job")) << printed;
    const std::string program = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app"));
    ASSERT_FALSE(program.empty()) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/copied/copy")), program);
}

// DSL-008-S51, cxx.library: rule.cxx.library provides library, the files of
// its archive artifact, or with cxx.shared = true of its shared artifact
// (CXX-002); a later use line of the same task reads out.library through a
// path param, waits for the job that makes the library, and reads it.
// A dependency's headers artifact that holds the task's own headers beside
// headers a job of the task generates, as examples/protobuf's greeting:
// the dependent's compile reads both where the artifact is staged, the
// workspace headers not hidden by a view of the generating job's artifact
// (SANDBOX-001 rule 16, CXX-001, CXX-002 rule 6).
TEST_F(CxxRulesTest, SANDBOX001_AHeadersArtifactWithWorkspaceAndGeneratedHeadersIsStagedWhole) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("build/rules/gen.rules", R"(host jolttest

rule gen.header {
  param file: path
  use host.jolttest
  job {
    inputs  = [file]
    outputs = ["gen.h"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", file, "${out}/gen.h"]
  }
  provide headers += outputs(".h")
}
)");
    write("mixed/jolt.build", R"(task mixed {
  g = use rule.gen.header
  gen.file = "gen.h.in"
  use rule.cxx.library { use g }
  cxx.sources = ["mixed.cpp"]
  cxx.headers = ["include/mixed/mixed.h"]
  export headers {
    incpaths = ["include"]
  }
}
)");
    write("mixed/gen.h.in", "#define MIXED_GEN 1\n");
    write("mixed/include/mixed/mixed.h", "int mixed();\n");
    write("mixed/mixed.cpp", "#include \"mixed/mixed.h\"\nint mixed() { return 7; }\n");
    write("user/jolt.build", "task user {\n  use rule.cxx.executable\n  requires    = [mixed]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("user/main.cpp", "#include <cstdio>\n#include <mixed/mixed.h>\nint main() { std::printf(\"%d\\n\", mixed()); }\n");
    auto r = run({"user"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/user/bin/user")), "7\n");
}

TEST_F(CxxRulesTest, DSL008_S51_CxxLibraryFeedsALaterRuleOfTheSameTask) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    HelperOnPath();  // host jolttest
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("build/rules/read.rules", std::string("host jolttest\n\n") + readRules);
    write("pkg/a.cpp", "int a() { return 1; }\n");
    const std::string inst = "pkg@linux-amd64-gcc";
    for (const auto& [shared, kind, file] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"false", "cxx.archive", "libpkg.a"}, {"true", "cxx.link", OnMacOS ? "libpkg.dylib" : "libpkg.so"}}) {
        SCOPED_TRACE(shared);
        write("pkg/jolt.build", "task pkg {\n  out = use rule.cxx.library {\n    sources = [\"a.cpp\"]\n    shared  = " + shared +
                                    "\n  }\n  use rule.test.copy { file = out.library[0] }\n}\n");
        auto r = run({"pkg"}, true);
        ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
        auto make = DeclaredJobs(r, inst, kind), copy = DeclaredJobs(r, inst, "job");
        ASSERT_EQ(make.size(), 1u);
        ASSERT_EQ(copy.size(), 1u);
        EXPECT_TRUE(ReadsOutputOf(*copy[0], *make[0]));
        EXPECT_TRUE(RanBefore(r, inst + " " + kind, inst + " job")) << printed;
        const std::string library = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/pkg", shared == "true" ? "shared" : "archive", file));
        ASSERT_FALSE(library.empty()) << printed;
        EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/pkg/copied/copy")), library);
    }
}

TEST_F(CxxRulesTest, DSL008_S14_AUseBlockSetsARulesPrefixedParamsByTheirShortNames) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library {
    sources  = ["a.cpp"]
    defines += ["LIB"]
  }
  cxx.defines = ["API"]
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_EQ(compiles[0]->fields.at("source").text, "lib/a.cpp");
    std::vector<std::string> defines;
    for (const auto& d : compiles[0]->fields.at("defines").items) defines.push_back(d.Plain());
    EXPECT_EQ(defines, (std::vector<std::string>{"API", "LIB"}));
}

TEST_F(CxxRulesTest, DSL008_S15_AShortNameOutsideAUseBlockIsAnUnknownName) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  sources = [\"a.cpp\"]\n}\n");
    auto r = run({"lib"}, false);
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("lib/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("no rule used by the task \"lib\" declares \"sources\""), std::string::npos) << errors(r);
}

// The std and defines of the compile of lib/a.cpp, for inherit (DSL-008).
namespace {
struct Compiled {
    std::string std;
    std::vector<std::string> defines;
};
}  // namespace

static Compiled compiledWith(const std::vector<const jolt::dsl::DeclaredJob*>& compiles) {
    Compiled c;
    if (compiles.size() != 1u) return c;
    c.std = compiles[0]->fields.at("std").Plain();
    for (const auto& d : compiles[0]->fields.at("defines").items) c.defines.push_back(d.Plain());
    return c;
}

TEST_F(CxxRulesTest, DSL008_S20_InheritNoneMakesAUseBlockSeeNoTaskScopeValues) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", R"(task lib {
  cxx.std = "c++26"
  use rule.cxx.library {
    inherit none
    sources = ["a.cpp"]
  }
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    EXPECT_EQ(compiledWith(compiles).std, "c++20");
}

TEST_F(CxxRulesTest, DSL008_S21_InheritWithAListLetsOnlyThoseValuesThrough) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", R"(task lib {
  cxx.std     = "c++26"
  cxx.defines = ["API"]
  use rule.cxx.library {
    inherit [std]
    sources = ["a.cpp"]
  }
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto c = compiledWith(jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile"));
    EXPECT_EQ(c.std, "c++26");
    EXPECT_EQ(c.defines, std::vector<std::string>{});
}

// inherit [] inherits nothing, as inherit none does (DSL-008).
TEST_F(CxxRulesTest, DSL008_InheritAnEmptyListIsInheritNone) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", R"(task lib {
  cxx.std     = "c++26"
  cxx.defines = ["API"]
  use rule.cxx.library {
    inherit []
    sources = ["a.cpp"]
  }
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto c = compiledWith(jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile"));
    EXPECT_EQ(c.std, "c++20");
    EXPECT_EQ(c.defines, std::vector<std::string>{});
}

TEST_F(CxxRulesTest, DSL008_S22_InheritNamingAParamTheRuleDoesntDeclareIsAnError) {
    write("lib/a.cpp", "int a() { return 1; }\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library {
    inherit [stdd]
    sources = ["a.cpp"]
  }
}
)");
    auto r = run({"lib"}, false);
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"stdd\""), std::string::npos) << e;
    EXPECT_NE(e.find("rule.cxx.library"), std::string::npos) << e;
}

TEST_F(CxxRulesTest, CXX003_S01_StaticLibrariesAreLinkedInDependencyOrder) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    std::string a = args(*links[0]);
    auto main = a.find("main.cpp.o"), util = a.find("libutil.a"), base = a.find("libbase.a"), pthread = a.find("-lpthread");
    EXPECT_LT(main, util) << a;
    EXPECT_LT(util, base) << a;
    EXPECT_LT(base, pthread) << a;
    EXPECT_NE(pthread, std::string::npos) << a;
    // The bin artifact's program is the executable, which runs.
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

TEST_F(CxxRulesTest, CXX003_TheExecutableIsTheProgramOfItsBinArtifact) {
    write("build/rules/run.rules", R"(rule run {
  tool app = task app
  job {
    outputs = ["out.txt"]
    run     = ["${app}"]
  }
}
)");
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    write("check/jolt.build", "task check {\n  use rule.run\n}\n");
    auto r = run({"check"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
}

TEST_F(CxxRulesTest, DSL009_S05_ATasksExportValuesTakeTheTypeTheRuleDeclares) {
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    // Its own compiles got the path, not the string "include".
    auto compiles = jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile");
    ASSERT_FALSE(compiles.empty());
    EXPECT_NE(args(*compiles[0]).find("-I<lib/include>"), std::string::npos) << args(*compiles[0]);
    EXPECT_EQ(args(*compiles[0]).find("-Iinclude"), std::string::npos) << args(*compiles[0]);
}

TEST_F(CxxRulesTest, DSL009_S06_ARuleReadsItsOwnTasksArtifact) {
    write("build/rules/own.rules", R"(rule own {
  export headers { incpaths: list<path> = [] }
  job {
    outputs = ["x"]
    run     = ["echo"] + exports.headers.incpaths
  }
}
)");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("own/jolt.build", "task own {\n  use rule.own\n  export headers { incpaths = [\"inc\"] }\n}\n");
    auto r = run({"own"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* i = instance(r, "own@linux-amd64-gcc");
    ASSERT_TRUE(i && !i->jobs.empty());
    EXPECT_EQ(args(i->jobs[0]), "echo <own/inc>");
}

TEST_F(CxxRulesTest, DSL009_AFieldTypeInATasksExportIsAnError) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = []\n  export headers { incpaths: list<path> = [\"include\"] }\n}\n");
    auto r = run({"lib"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:4:"), std::string::npos) << errors(r);
}

namespace {

// util is a shared library that requires the shared library net, which
// requires the shared library zip.
void sharedChain(const std::function<void(const std::string&, const std::string&)>& write) {
    write("util/jolt.build", R"(task util {
  use rule.cxx.library
  requires    = [net]
  cxx.sources = ["util.cpp"]
  cxx.headers = ["util.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    write("util/util.cpp", "#include \"util.h\"\n#include \"net.h\"\nint util() { return net() + 2; }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  requires    = [zip]
  cxx.sources = ["net.cpp"]
  cxx.headers = ["net.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    write("net/net.h", "#pragma once\nint net();\n");
    write("net/net.cpp", "#include \"net.h\"\n#include \"zip.h\"\nint net() { return zip() + 30; }\n");
    write("zip/jolt.build", R"(task zip {
  use rule.cxx.library
  cxx.sources = ["zip.cpp"]
  cxx.headers = ["zip.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    write("zip/zip.h", "#pragma once\nint zip();\n");
    write("zip/zip.cpp", "#include \"zip.h\"\nint zip() { return 10; }\n");
}

std::vector<std::string> filesIn(const std::string& dir) {
    std::vector<std::string> out = ReadDirNames(dir);
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

// CXX-003 rule 4 as DSL-037 rule 11 amends it: the shared libraries are in
// the lib artifact, flat, and the executable finds them through its rpath
// $ORIGIN/../lib; a shared library finds those it needs through $ORIGIN.
TEST_F(CxxRulesTest, CXX003_S02_SharedLibrariesArePlacedInTheLibArtifact) {
    JOLT_SKIP_LINUX_WORKSPACE();
    sharedChain([this](const std::string& r, const std::string& t) { write(r, t); });
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = Join(ws, ".jolt/out/linux-amd64-gcc/app/bin"), lib = Join(ws, ".jolt/out/linux-amd64-gcc/app/lib");
    EXPECT_EQ(filesIn(bin), (std::vector<std::string>{"app"}));
    EXPECT_EQ(filesIn(lib), (std::vector<std::string>{SharedName("libnet"), SharedName("libutil"), SharedName("libzip")}));
    if (OnMacOS) {
        auto has = [](const std::string& f, const std::string& path) {
            const auto all = jolt::testing::MachOStrings(readFile(f), 0x8000001c);  // LC_RPATH
            return std::find(all.begin(), all.end(), path) != all.end();
        };
        EXPECT_TRUE(has(Join(bin, "app"), "@loader_path/../lib"));
        EXPECT_TRUE(has(Join(lib, "libutil.dylib"), "@loader_path"));
        return;
    }
    auto runpathOf = [](const std::string& elf) {
        return joined(jolt::testing::DynamicStrings(elf, 29)) + joined(jolt::testing::DynamicStrings(elf, 15));  // DT_RUNPATH, DT_RPATH
    };
    // First; a toolchain's linker may add its own directories after it.
    const std::string app = runpathOf(readFile(Join(bin, "app")));
    EXPECT_TRUE(app == "$ORIGIN/../lib" || app.starts_with("$ORIGIN/../lib:")) << app;
    const std::string util = runpathOf(readFile(Join(lib, "libutil.so")));
    EXPECT_TRUE(util == "$ORIGIN" || util.starts_with("$ORIGIN:")) << util;
}

TEST_F(CxxRulesTest, CXX003_S03_TheExecutableRunsFromJoltOutWithoutSettings) {
    JOLT_SKIP_LINUX_WORKSPACE();
    sharedChain([this](const std::string& r, const std::string& t) { write(r, t); });
    // libutility.so, not libutil.so, which musl's dynamic loader takes for
    // part of libc and never loads.
    write("util/jolt.build", R"(task util {
  use rule.cxx.library
  requires    = [net]
  cxx.name    = "utility"
  cxx.sources = ["util.cpp"]
  cxx.headers = ["util.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string bin = Join(ws, ".jolt/out/linux-amd64-gcc/app/bin"), lib = Join(ws, ".jolt/out/linux-amd64-gcc/app/lib");
    EXPECT_TRUE(Exists(Join(lib, SharedName("libutility")))) << joined(filesIn(lib));
    EXPECT_EQ(runProgram(Join(bin, "app")), "42\n");
}

namespace {

// Copies the files of from into to (not below), as `cp from/* to/`.
void copyContents(const std::string& from, const std::string& to) {
    MkdirAll(to);
    for (const auto& n : ReadDirNames(from)) ASSERT_TRUE(CopyFile(Join(from, n), Join(to, n))) << n;
}

}  // namespace

TEST_F(CxxRulesTest, DSL037_S16_ACxxProgramsSharedLibrariesAreALibArtifactThatCanBeCopiedApart) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("core/jolt.build", R"(task core {
  use rule.cxx.library
  cxx.sources = ["core.cpp"]
  cxx.headers = ["core.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    write("core/core.h", "#pragma once\nint core();\n");
    write("core/core.cpp", "#include \"core.h\"\nint core() { return 42; }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [core]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include \"core.h\"\nint main() { std::printf(\"%d\\n\", core()); }\n");
    auto r = run({"app@linux-amd64-gcc"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string root = Join(Dir(ws), "root");
    copyContents(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin"), Join(root, "usr/bin"));
    copyContents(Join(ws, ".jolt/out/linux-amd64-gcc/app/lib"), Join(root, "usr/lib"));
    EXPECT_EQ(ReadDirNames(Join(root, "usr/bin")), (std::vector<std::string>{"app"}));
    EXPECT_EQ(ReadDirNames(Join(root, "usr/lib")), (std::vector<std::string>{SharedName("libcore")}));
    EXPECT_EQ(runProgram(Join(root, "usr/bin/app")), "42\n");
}

TEST_F(CxxRulesTest, DSL037_S17_AProgramWithoutSharedLibrariesHasAnEmptyLibArtifact) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config windows-amd64-gcc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
    // tool requires only static libraries; pkg reads tool.lib.files.
    write("app/jolt.build", R"(task tool {
  use rule.cxx.executable
  requires    = [util]
  cxx.sources = ["main.cpp"]
}

task pkg {
  requires = [tool]
  use rule.tree
  tree.files = "lib" / tool.lib.files
}
)");
    // Both configurations evaluate: tool.lib.files reads, empty, so the
    // tree job places nothing; the tree takes it as a layout (DSL-039).
    for (const char* cfg : {"linux-amd64-gcc", "windows-amd64-gcc"}) {
        auto r = run({std::string("pkg@") + cfg}, false);
        ASSERT_EQ(r.exit_code, 0) << cfg << ": " << errors(r) << printed;
        auto trees = jobs(instance(r, std::string("pkg@") + cfg), "tree");
        ASSERT_EQ(trees.size(), 1u) << cfg;
        EXPECT_TRUE(trees[0]->inputs.empty()) << cfg;
    }
    // Built for linux, the empty lib artifact is an empty directory.
    auto r = run({"tool@linux-amd64-gcc"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsDir(Join(ws, ".jolt/out/linux-amd64-gcc/tool/lib"))) << printed;
    EXPECT_TRUE(ReadDirNames(Join(ws, ".jolt/out/linux-amd64-gcc/tool/lib")).empty());
    r = run({"pkg@linux-amd64-gcc"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
}

// DSL-039 rule 5: rule.tree's files as a layout places a dependency's
// shared libraries under lib/, and its program as bin/tool.
TEST_F(CxxRulesTest, DSL039_S01_ATreePlacesADependencysSharedLibrariesUnderLib) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("core/jolt.build", R"(task core {
  use rule.cxx.library
  cxx.sources = ["core.cpp"]
  cxx.headers = ["core.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    write("core/core.h", "#pragma once\nint core();\n");
    write("core/core.cpp", "#include \"core.h\"\nint core() { return 42; }\n");
    write("app/jolt.build", R"(task tool {
  use rule.cxx.executable
  requires    = [core]
  cxx.sources = ["main.cpp"]
}

task pkg {
  requires = [tool]
  use rule.tree {
    files = "lib" / tool.lib.files + tool.bin.program as "bin/tool"
  }
}
)");
    write("app/main.cpp", "#include <cstdio>\n#include \"core.h\"\nint main() { std::printf(\"%d\\n\", core()); }\n");
    auto r = run({"pkg@linux-amd64-gcc"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string tree = Join(ws, ".jolt/out/linux-amd64-gcc/pkg/tree");
    EXPECT_EQ(filesIn(tree), (std::vector<std::string>{"bin", "lib"}));
    EXPECT_EQ(filesIn(Join(tree, "bin")), (std::vector<std::string>{"tool"}));
    EXPECT_EQ(filesIn(Join(tree, "lib")), (std::vector<std::string>{SharedName("libcore")}));
    // The tree runs as laid out: bin/tool finds lib/libcore.so through its
    // rpath $ORIGIN/../lib (DSL-037 rule 11).
    EXPECT_EQ(runProgram(Join(tree, "bin/tool")), "42\n");
}

TEST_F(CxxRulesTest, CXX002_S09_ASharedLibraryNamesWhatItNeedsAtRunTime) {
    keepConfigs();
    sharedChain([this](const std::string& r, const std::string& t) { write(r, t); });
    // app links only libutil.so, and gets libnet.so and libzip.so through
    // util's runtime.
    auto r = run({"app"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    std::string a = args(*links[0]);
    EXPECT_NE(a.find(" <libutil.so>"), std::string::npos) << a;
    EXPECT_EQ(a.find(" <libnet.so>"), std::string::npos) << a;
    EXPECT_EQ(a.find(" <libzip.so>"), std::string::npos) << a;
}

TEST_F(CxxRulesTest, CXX002_S08_ASharedLibraryHidesItsStaticDependencies) {
    JOLT_SKIP_LINUX_WORKSPACE();
    // Not libutil.so, which musl's dynamic loader takes for part of libc and
    // never loads.
    write("util/jolt.build", R"(task util {
  use rule.cxx.library
  requires    = [base]
  cxx.name    = "utility"
  cxx.sources = ["util.cpp"]
  cxx.headers = ["util.h"]
  cxx.shared  = true
  export headers { incpaths = ["."] }
}
)");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_NE(args(*links[0]).find(SharedName("libutility")), std::string::npos) << args(*links[0]);
    EXPECT_EQ(args(*links[0]).find("libbase.a"), std::string::npos) << args(*links[0]);
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

namespace {

// A library whose source embeds __FILE__ and is compiled with debug info.
void fileLib(const std::function<void(const std::string&, const std::string&)>& write) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n}\n");
    write("lib/a.cpp", "const char* where() { return __FILE__; }\n");
}

}  // namespace

TEST_F(CxxRulesTest, CXX001_S01_DebugInfoAndFileUseTheFixedWorkspacePath) {
    JOLT_SKIP_LINUX_WORKSPACE();
    fileLib([this](const std::string& r, const std::string& t) { write(r, t); });
    auto r = run({"lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string archive = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a"));
    EXPECT_NE(archive.find("/jolt/ws/lib/a.cpp"), std::string::npos);
    EXPECT_EQ(archive.find(ws), std::string::npos) << "the real workspace path is embedded";
    EXPECT_EQ(archive.find(cache), std::string::npos) << "the real job directories are embedded";
    std::string info = jolt::testing::DebugSections(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a")));
    EXPECT_NE(info.find("/jolt/ws/lib"), std::string::npos) << "DW_AT_comp_dir or DW_AT_name";
}

TEST_F(CxxRulesTest, CXX001_S02_TwoCheckoutsAtDifferentPathsBuildByteIdenticalArtifacts) {
    JOLT_SKIP_LINUX_WORKSPACE();
    fileLib([this](const std::string& r, const std::string& t) { write(r, t); });
    auto first = run({"lib"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    std::string a = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a"));
    // The same files at another path, with another, empty cache.
    std::string other = Join(Dir(ws), "elsewhere", "checkout");
    MkdirAll(other);
    for (const char* f : {"jolt.workspace", "lib/jolt.build", "lib/a.cpp"}) {
        MkdirAll(Dir(Join(other, f)));
        CopyFile(Join(ws, f), Join(other, f));
    }
    SessionOptions o;
    o.cwd = other;
    o.requests = {"lib"};
    o.cache_dir = Join(Dir(ws), "cache2");
    o.run_jobs = true;
    auto second = RunSession(o);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    EXPECT_EQ(a, readFile(Join(other, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a")));
    ASSERT_FALSE(instance(first, "lib@linux-amd64-gcc")->fingerprints.empty());
    EXPECT_EQ(instance(first, "lib@linux-amd64-gcc")->fingerprints, instance(second, "lib@linux-amd64-gcc")->fingerprints);
}

TEST_F(CxxRulesTest, CXX001_AJobStartsInItsRecipesDirectory) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("build/rules/where.rules", R"(host sh

rule where {
  use host.sh
  job {
    outputs = ["pwd.txt"]
    run     = ["${host.sh}", "-c", "pwd > ${out}/pwd.txt"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("deep/down/jolt.build", "task where {\n  use rule.where\n}\n");
    auto r = run({"where"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/where/out/pwd.txt")), Join(ws, "deep/down") + "\n");
}

TEST_F(CxxRulesTest, CXX001_S03_DependencyPathsAreMappedToo) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/include/lib/lib.h", "#pragma once\ninline int twice(int x) { return 2 * x; }\nint a();\nint b();\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include \"lib/lib.h\"\nint main() { return twice(a()) - 2; }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // On macOS a program's debug information stays in its objects.
    std::string info = jolt::testing::DebugSections(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")));
    if (!OnMacOS) {
        EXPECT_NE(info.find("/jolt/deps/linux-amd64-gcc/lib/headers/include"), std::string::npos) << "in the debug information";
    }
    std::string bytes = readFile(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app"));
    EXPECT_EQ(bytes.find(ws), std::string::npos) << "the real workspace path is embedded";
    const auto at = bytes.find(cache);
    EXPECT_EQ(at, std::string::npos) << "the real job directories are embedded: " << bytes.substr(std::min(at, bytes.size()), 300).c_str();
}

namespace {

const char* rulesWorkspace = "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";

// net uses zlib, a system library; app requires net.
void zlibNet(const std::function<void(const std::string&, const std::string&)>& write, const std::string& libs = "[\"z\"]") {
    write("jolt.workspace", rulesWorkspace);
    write("build/rules/system.rules", "syslib zlib { libs = " + libs + " }\n");
    write("net/jolt.build", R"(task net {
  use rule.cxx.library
  requires    = [syslib.zlib]
  cxx.sources = ["net.cpp"]
  cxx.headers = ["net.h"]
  export headers { incpaths = ["."] }
}
)");
    write("net/net.h", "#pragma once\nconst char* net();\n");
    write("net/net.cpp", "#include \"net.h\"\n#include <zlib.h>\nconst char* net() { return zlibVersion(); }\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [net]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include \"net.h\"\nint main() { std::printf(\"%s\\n\", net()[0] ? \"zlib\" : \"none\"); }\n");
}

}  // namespace

TEST_F(CxxRulesTest, DSL018_S01_AnExecutableLinksASystemLibraryThroughAStaticLibrary) {
    JOLT_SKIP_LINUX_WORKSPACE();
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); });
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    std::string a = args(*links[0]);
    EXPECT_LT(a.find("libnet.a"), a.find("-lz")) << a;
    EXPECT_NE(a.find("-lz"), std::string::npos) << a;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "zlib\n");
}

TEST_F(CxxRulesTest, DSL018_S02_OnlyTheLinkIsFingerprintedByTheSystemLibrary) {
    JOLT_SKIP_LINUX_WORKSPACE();
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); });
    auto with = run({"app"}, true);
    ASSERT_EQ(with.exit_code, 0) << errors(with) << printed;
    // The same task with another system library that resolves to another file.
    write("build/rules/system.rules", "syslib zlib { libs = [\"z\", \"m\"] }\n");
    auto other = run({"app"}, true);
    ASSERT_EQ(other.exit_code, 0) << errors(other) << printed;
    // The compiles keep their fingerprints and aren't executed; the link relinks.
    EXPECT_EQ(instance(with, "net@linux-amd64-gcc")->fingerprints, instance(other, "net@linux-amd64-gcc")->fingerprints);
    auto fpsWith = instance(with, "app@linux-amd64-gcc")->fingerprints;
    auto fpsOther = instance(other, "app@linux-amd64-gcc")->fingerprints;
    ASSERT_EQ(fpsWith.size(), 2u);
    ASSERT_EQ(fpsOther.size(), 2u);
    EXPECT_EQ(fpsWith[0], fpsOther[0]) << "the compile of main.cpp";
    EXPECT_NE(fpsWith[1], fpsOther[1]) << "the link";
    EXPECT_EQ(printed.find("cxx.compile"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded app@linux-amd64-gcc cxx.link"), std::string::npos) << printed;
}

// SANDBOX-001 rule 3: the names of the C library need no declaration.
TEST_F(CxxRulesTest, SANDBOX001_S38_AProgramLinksTheNamesOfTheStandardCLibrary) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n  cxx.ldflags = [\"-lm\", \"-lpthread\", \"-lc\"]\n}\n");
    write("app/main.cpp", "#include <cmath>\n#include <cstdio>\nint main(int argc, char**) { std::printf(\"%.0f\\n\", std::sqrt(argc * 9.0)); }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "3\n");
}

TEST_F(CxxRulesTest, DSL018_S03_RequiringAnUndefinedSystemLibraryIsAnError) {
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); });
    write("net/jolt.build", "task net {\n  use rule.cxx.library\n  requires    = [syslib.libfoo]\n  cxx.sources = [\"net.cpp\"]\n}\n");
    auto r = run({"net"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("syslib.libfoo"), std::string::npos) << errors(r);
}

TEST_F(CxxRulesTest, DSL018_S04_ALibraryThatIsntInstalledFailsTheLink) {
    JOLT_SKIP_LINUX_WORKSPACE();
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); }, "[\"z\", \"nosuchlib\"]");
    auto r = run({"app"}, true);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("app@linux-amd64-gcc cxx.link app: the system library \"zlib\" needs libnosuchlib, which isn't installed on "),
              std::string::npos)
        << errors(r);
}

TEST_F(CxxRulesTest, DSL018_S05_TwoDefinitionsOfOneSystemLibraryAreAnError) {
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); });
    write("build/rules/more.rules", "syslib zlib { libs = [\"z\"] }\n");
    auto r = run({"net"}, false);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("defined twice: at build/rules/"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("system.rules line 1"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("more.rules line 1"), std::string::npos) << errors(r);
}

TEST_F(CxxRulesTest, CXX003_AnExecutableOfADottedTaskNameIsItsProgram) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task my.app {\n  use rule.cxx.executable\n  requires    = [util]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    auto r = run({"my.app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/my.app/bin/my.app")), "42\n");
}

TEST_F(CxxRulesTest, DSL004_S06_ADottedTaskNameIsRequiredAndBuiltByItsFullName) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", "task jolt.lib {\n  use rule.cxx.library\n  cxx.sources = glob(\"src/*.cpp\")\n  cxx.headers = glob(\"include/**/*.h\")\n  export headers { incpaths = [\"include\"] }\n}\n");
    write("app/jolt.build", "task jolt.cli {\n  use rule.cxx.executable\n  requires    = [jolt.lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include \"lib/lib.h\"\nint main() { return a() - 1; }\n");
    auto r = run({"jolt.cli"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(instance(r, "jolt.cli@linux-amd64-gcc"), nullptr);
    EXPECT_NE(instance(r, "jolt.lib@linux-amd64-gcc"), nullptr);
}

TEST_F(CxxRulesTest, CXX003_S06_AnExecutableCanBeNamedApartFromItsTask) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task jolt.cli {\n  use rule.cxx.executable\n  requires    = [util]\n  cxx.sources = [\"main.cpp\"]\n  cxx.name    = \"jolt\"\n}\n");
    auto r = run({"jolt.cli"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/jolt.cli/bin/jolt")), "42\n");
}

TEST_F(CxxRulesTest, CXX002_S10_ALibraryCanBeNamedApartFromItsTask) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", "task jolt.lib {\n  use rule.cxx.library\n  cxx.sources  = glob(\"src/*.cpp\")\n  cxx.headers  = glob(\"include/**/*.h\")\n  cxx.incpaths = [\"include\"]\n  cxx.name     = \"jolt\"\n}\n");
    auto r = run({"jolt.lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/jolt.lib/archive/libjolt.a")));
}

// CXX-002-S11: on Windows, with gcc and clang (MinGW), a shared library's
// result library is [<name>.dll, <name>.lib], the files of its shared
// artifact, in that order, as a task that requires it sees them in
// deps.shared.files. Evaluated only: no Windows toolchain runs here; msvc's
// are in tests/cxx/msvc_primitives_test.cpp.
TEST_F(CxxRulesTest, CXX002_S11_OnWindowsASharedLibrarysResultIsItsDllAndItsImportLibrary) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
config windows-amd64-gcc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "gcc"
}
config windows-arm64-clang {
  os        = "windows"
  arch      = "arm64"
  toolchain = "clang"
}
)");
    write("build/rules/list.rules", R"(rule test.list {
  param files: list<path> = deps.shared.files
  job {
    inputs  = files
    outputs = ["list"]
    run     = ["list"] + files
  }
}
)");
    write("lib/jolt.build", "task lib {\n  out = use rule.cxx.library {\n    sources = glob(\"src/*.cpp\")\n    shared  = true\n  }\n"
                            "  use rule.test.list { files = out.library }\n}\n");
    write("user/jolt.build", "task user {\n  requires = [lib]\n  use rule.test.list\n}\n");
    for (const std::string config : {"windows-amd64-gcc", "windows-arm64-clang"}) {
        SCOPED_TRACE(config);
        auto r = run({"lib@" + config, "user@" + config}, false);
        ASSERT_EQ(r.exit_code, 0) << errors(r);
        const std::vector<std::string> want{"lib.dll", "lib.lib"};
        auto links = jobs(instance(r, "lib@" + config), "cxx.link");
        ASSERT_EQ(links.size(), 1u);
        EXPECT_EQ(links[0]->outputs, want);
        for (const std::string task : {"lib", "user"}) {
            auto lists = jobs(instance(r, task + "@" + config), "job");
            ASSERT_EQ(lists.size(), 1u) << task;
            std::vector<std::string> got;
            for (const auto& in : lists[0]->inputs) got.push_back(in.text);
            EXPECT_EQ(got, want) << task;
        }
        EXPECT_TRUE(ReadsOutputOf(*jobs(instance(r, "lib@" + config), "job").at(0), *links[0]));
    }
}

namespace {

// Whether g++ on PATH is a Nix toolchain, as in nix-shell (CXX-005).
bool nixToolchain() {
    std::string p(gopp::os::Getenv("PATH").view());
    for (std::size_t k = 0; k <= p.size();) {
        std::size_t colon = p.find(':', k);
        if (colon == std::string::npos) colon = p.size();
        std::string cand = Join(std::string(p.substr(k, colon - k)), "g++");
        if (colon > k && Exists(cand)) return cand.starts_with("/nix/store/");
        k = colon + 1;
    }
    return false;
}

}  // namespace

TEST_F(CxxRulesTest, CXX005_S01_CompilesAndLinksUseTheNixToolchainAndLibraries) {
    if (!nixToolchain()) GTEST_SKIP() << "g++ on PATH isn't a Nix toolchain (run in nix-shell)";
    zlibNet([this](const std::string& r, const std::string& t) { write(r, t); });
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "zlib\n");
}

TEST_F(CxxRulesTest, CXX005_S02_JobsCantReadOtherStorePaths) {
    if (!nixToolchain()) GTEST_SKIP() << "g++ on PATH isn't a Nix toolchain (run in nix-shell)";
    // nix-store itself is in the store, but not in the toolchain's closures.
    write("build/rules/peek.rules", R"(host sh

rule peek {
  use host.sh
  job {
    outputs = ["seen.txt"]
    run     = ["${host.sh}", "-c", "for d in /nix/store/*-nix-2*; do [ -e \"$d\" ] && echo \"$d\"; done > ${out}/seen.txt; true"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    write("peek/jolt.build", "task peek {\n  use rule.peek\n}\n");
    auto r = run({"peek"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/peek/out/seen.txt")), "");
}

TEST_F(CxxRulesTest, ENGINE010_S01_OnlyTheNamedCompileRuns) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"lib@linux-amd64-gcc:src/a.cpp.o"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib@linux-amd64-gcc cxx.compile src/a.cpp.o"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("b.cpp.o"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("cxx.archive"), std::string::npos) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/lib")));
}

TEST_F(CxxRulesTest, ENGINE010_S04_AnOutputNoJobDeclaresIsAnError) {
    auto r = run({"lib:src/nosuch.cpp.o"}, true);
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"lib@linux-amd64-gcc\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"src/nosuch.cpp.o\""), std::string::npos) << errors(r);
    EXPECT_EQ(WithoutClientWork(printed).find("succeeded"), std::string::npos) << printed;
}

// ---- A request whose output is a glob pattern (ENGINE-014)

namespace {

const std::string jl = "jolt.lib@linux-amd64-gcc";

}  // namespace

// The Background: jolt.lib's compiles declare src/dsl/parse.cpp.o,
// src/dsl/eval.cpp.o, src/dsl/sub/lex.cpp.o and src/cli/main.cpp.o.
class OutputPatternTest : public CxxRulesTest {
protected:
    void SetUp() override {
        JOLT_SKIP_LINUX_WORKSPACE();
        CxxRulesTest::SetUp();
        write("jl/jolt.build", R"(task jolt.lib {
  use rule.cxx.library
  cxx.sources = ["src/dsl/parse.cpp", "src/dsl/eval.cpp", "src/dsl/sub/lex.cpp", "src/cli/main.cpp"]
}
)");
        write("jl/src/dsl/parse.cpp", "int parse() { return 1; }\n");
        write("jl/src/dsl/eval.cpp", "int eval() { return 2; }\n");
        write("jl/src/dsl/sub/lex.cpp", "int lex() { return 3; }\n");
        write("jl/src/cli/main.cpp", "int cli() { return 4; }\n");
    }
    // The outputs of the compiles that were executed, sorted, each as many
    // times as it ran.
    static std::vector<std::string> compiled(const SessionResult& r) {
        std::vector<std::string> out;
        const std::string kind = jl + " cxx.compile ";
        for (const auto& j : r.jobs) {
            if (j.kind == "job" && j.state == State::succeeded && j.name.starts_with(kind)) out.push_back(j.name.substr(kind.size()));
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static std::size_t executed(const SessionResult& r, const std::string& kind) {
        std::size_t n = 0;
        for (const auto& j : r.jobs) n += j.kind == "job" && j.name.find(" " + kind) != std::string::npos ? 1 : 0;
        return n;
    }
    using V = std::vector<std::string>;
};

TEST_F(OutputPatternTest, ENGINE014_S01_StarNamesTheJobsOfOneDirectory) {
    auto r = run({"jolt.lib@linux-amd64-gcc:src/dsl/*"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), (V{"src/dsl/eval.cpp.o", "src/dsl/parse.cpp.o"})) << printed;
    EXPECT_EQ(executed(r, "cxx.archive"), 0u) << printed;
    EXPECT_NE(printed.find("succeeded " + jl + " cxx.compile src/dsl/parse.cpp.o"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded " + jl + " cxx.compile src/dsl/eval.cpp.o"), std::string::npos) << printed;
    // Nothing is placed in .jolt/out (rule 6).
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/jolt.lib")));
}

TEST_F(OutputPatternTest, ENGINE014_S02_StarDoesntMatchSlash) {
    auto r = run({"jolt.lib:src/*/*.o"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), (V{"src/cli/main.cpp.o", "src/dsl/eval.cpp.o", "src/dsl/parse.cpp.o"})) << printed;
}

TEST_F(OutputPatternTest, ENGINE014_S03_QuestionMarkMatchesOneCharacter) {
    auto r = run({"jolt.lib:src/dsl/????.cpp.o"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), (V{"src/dsl/eval.cpp.o"})) << printed;
    EXPECT_EQ(executed(r, "cxx."), 1u) << printed;
}

TEST_F(OutputPatternTest, ENGINE014_S04_APatternThatMatchesNothingIsAnError) {
    auto r = run({"jolt.lib:src/net/*"}, true);
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find("\"src/net/*\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"" + jl + "\""), std::string::npos) << errors(r);
    EXPECT_EQ(WithoutClientWork(printed).find("succeeded"), std::string::npos) << printed;
    EXPECT_TRUE(compiled(r).empty()) << printed;
}

TEST_F(OutputPatternTest, ENGINE014_S05_CachedJobsSaySoEachOfThem) {
    ASSERT_EQ(run({"jolt.lib:src/dsl/*"}, true).exit_code, 0) << printed;
    auto r = run({"jolt.lib:src/dsl/*"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(executed(r, "cxx."), 0u) << printed;
    EXPECT_NE(printed.find("found in the cache: " + jl + " cxx.compile src/dsl/parse.cpp.o"), std::string::npos) << printed;
    EXPECT_NE(printed.find("found in the cache: " + jl + " cxx.compile src/dsl/eval.cpp.o"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("lex.cpp.o"), std::string::npos) << printed;
}

TEST_F(OutputPatternTest, ENGINE014_S07_APatternAndAPlainOutputInOneBuild) {
    auto r = run({"jolt.lib:src/dsl/*", "jolt.lib:src/cli/main.cpp.o"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), (V{"src/cli/main.cpp.o", "src/dsl/eval.cpp.o", "src/dsl/parse.cpp.o"})) << printed;
    EXPECT_EQ(executed(r, "cxx.archive"), 0u) << printed;
    // Overlapping patterns name each job once too (rule 7).
    auto o = run({"jolt.lib:src/dsl/*", "jolt.lib:src/*/*.o", "jolt.lib:src/dsl/eval.cpp.o"}, true);
    ASSERT_EQ(o.exit_code, 0) << errors(o) << printed;
    EXPECT_EQ(executed(o, "cxx."), 0u) << printed;
    for (const std::string out : {"src/dsl/parse.cpp.o", "src/dsl/eval.cpp.o", "src/cli/main.cpp.o"}) {
        const std::string line = "found in the cache: " + jl + " cxx.compile " + out;
        const auto at = printed.find(line);
        EXPECT_NE(at, std::string::npos) << printed;
        EXPECT_EQ(printed.find(line, at + 1), std::string::npos) << line << "\n" << printed;
    }
}

TEST_F(OutputPatternTest, ENGINE014_S08_DoubleStarNamesTheJobsOfADirectoryAndItsSubdirectories) {
    auto r = run({"jolt.lib:src/dsl/**/*.o"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(compiled(r), (V{"src/dsl/eval.cpp.o", "src/dsl/parse.cpp.o", "src/dsl/sub/lex.cpp.o"})) << printed;
}

// ---- flags of every language, candidates and link groups (CXX-002 rules 5
// and 13, CXX-003 rule 3, CXX-004 rule 14)

namespace {

std::vector<std::string> plain(const jolt::dsl::Value& list) {
    std::vector<std::string> out;
    for (const auto& v : list.items) out.push_back(v.Plain());
    return out;
}

}  // namespace

TEST_F(CxxRulesTest, CXX002_S12_CxxFlagsReachEveryLanguageEachLanguagesListOnlyItsOwn) {
    write("lib/src/c.c", "int c(void) { return 3; }\n");
    write("lib/src/s.S", ".text\n");
    write("lib/src/gen.inc", "int gen(void) { return 4; }\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources  = ["src/a.cpp", "src/c.c", "src/s.S", "src/gen.inc"]
  cxx.flags    = ["-fno-common"]
  cxx.cflags   = ["-Wstrict-prototypes"]
  cxx.cxxflags = ["-fno-rtti"]
  cxx.asflags  = ["-Wa,--noexecstack"]
  file "src/gen.inc" { cxx.language = "c" }
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::map<std::string, std::vector<std::string>> flags;
    std::map<std::string, std::string> command;
    for (const auto* c : jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile")) {
        flags[c->fields.at("source").text] = plain(c->fields.at("flags"));
        command[c->fields.at("source").text] = args(*c);
    }
    using V = std::vector<std::string>;
    EXPECT_EQ(flags["lib/src/a.cpp"], (V{"-fno-common", "-fno-rtti"}));
    EXPECT_EQ(flags["lib/src/c.c"], (V{"-fno-common", "-Wstrict-prototypes"}));
    EXPECT_EQ(flags["lib/src/s.S"], (V{"-fno-common", "-Wa,--noexecstack"}));
    EXPECT_EQ(flags["lib/src/gen.inc"], (V{"-fno-common", "-Wstrict-prototypes"}));
    // In the commands, last before the source.
    EXPECT_NE(command["lib/src/s.S"].find(" -fno-common -Wa,--noexecstack -c <lib/src/s.S>"), std::string::npos) << command["lib/src/s.S"];
    EXPECT_NE(command["lib/src/gen.inc"].find(" -x c "), std::string::npos) << command["lib/src/gen.inc"];
}

TEST_F(CxxRulesTest, CXX002_S13_TheLanguagesFlagsComeAfterCxxFlagsAndBothAfterTheOtherSettings) {
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources  = ["src/a.cpp"]
  cxx.optimize = speed
  cxx.flags    = ["-O3"]
  cxx.cxxflags = ["-O1"]
  export headers { incpaths = ["include"] }
}
)");
    auto r = run({"lib"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto compiles = jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.compile");
    ASSERT_EQ(compiles.size(), 1u);
    std::string a = args(*compiles[0]);
    auto o2 = a.find(" -O2 "), o3 = a.find(" -O3 "), o1 = a.find(" -O1 ");
    ASSERT_NE(o1, std::string::npos) << a;
    EXPECT_LT(o2, o3) << a;
    EXPECT_LT(o3, o1) << a;
    // Only the source and the object after them.
    EXPECT_EQ(a.substr(o1), " -O1 -c <lib/src/a.cpp> -o <out>/src/a.cpp.o") << a;
}

TEST_F(CxxRulesTest, CXX002_S14_ACompileReadsAPrivateFileListedInCxxCandidatesWhichIsntExported) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("lib/src/detail.h", "#pragma once\nconstexpr int detail = 1;\n");
    write("lib/src/a.cpp", "#include \"lib/lib.h\"\n#include \"detail.h\"\nint a() { return detail; }\n");
    // Without it, the compile doesn't see the file.
    auto without = run({"lib"}, true);
    EXPECT_NE(without.exit_code, 0) << printed;
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources    = glob("src/*.cpp")
  cxx.headers    = glob("include/**/*.h")
  cxx.candidates = ["src/detail.h"]
  export headers {
    incpaths = ["include"]
    defines  = ["LIB_API=1"]
  }
}
)");
    auto r = run({"lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(printed.find("succeeded lib@linux-amd64-gcc cxx.compile src/a.cpp.o"), std::string::npos) << printed;
    // The headers artifact holds the task's headers, not its candidates.
    const std::string headers = Join(ws, ".jolt/out/linux-amd64-gcc/lib/headers");
    EXPECT_TRUE(IsRegular(Join(headers, "include/lib/lib.h"))) << printed;
    for (const auto& f : WalkTree(headers)) EXPECT_EQ(f.find("detail.h"), std::string::npos) << f;
}

TEST_F(CxxRulesTest, CXX002_S15_ADependentTasksCompilesDontSeeTheLibrarysCxxCandidates) {
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    write("lib/src/detail.h", "#pragma once\nconstexpr int detail = 1;\n");
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources    = glob("src/*.cpp")
  cxx.headers    = glob("include/**/*.h")
  cxx.candidates = ["src/detail.h"]
  export headers { incpaths = ["include"] }
}
)");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("app/main.cpp", "#include \"../lib/src/detail.h\"\nint main() { return detail; }\n");
    auto r = run({"app"}, true);
    EXPECT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r) + printed;
#if defined(__APPLE__)
    // Denied, not hidden (SANDBOX-001 rule 14).
    EXPECT_NE(e.find("../lib/src/detail.h: Operation not permitted"), std::string::npos) << e;
#else
    EXPECT_NE(e.find("../lib/src/detail.h: No such file or directory"), std::string::npos) << e;
#endif
}

TEST_F(CxxRulesTest, CXX002_S16_ASharedLibraryLinksItsDependenciesArchivesAndLibsInALinkGroupOnLinux) {
    if (OnMacOS) GTEST_SKIP() << "Apple's linker has no link groups (CXX-004 rule 14)";
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  requires    = [base]
  cxx.sources = glob("src/*.cpp")
  cxx.headers = glob("include/**/*.h")
  cxx.shared  = true
  cxx.libs    = ["m"]
  export headers { incpaths = ["include"] }
}
)");
    auto r = run({"lib"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto links = jobs(instance(r, "lib@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    std::string a = args(*links[0]);
    EXPECT_NE(a.find(" <src/a.cpp.o> <src/b.cpp.o> -Wl,--start-group <libbase.a> -lm -Wl,--end-group"), std::string::npos) << a;
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/shared/liblib.so")));
}

TEST_F(CxxRulesTest, CXX003_S07_OnLinuxTheDependenciesArchivesAndLibsAreLinkedInALinkGroup) {
    if (OnMacOS) GTEST_SKIP() << "Apple's linker has no link groups (CXX-004 rule 14)";
    JOLT_SKIP_LINUX_WORKSPACE();
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [util]\n  cxx.sources = [\"main.cpp\"]\n  cxx.ldflags = [\"-Wl,--gc-sections\"]\n}\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    auto links = jobs(instance(r, "app@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    std::string a = args(*links[0]);
    EXPECT_TRUE(a.ends_with(" <main.cpp.o> -Wl,--start-group <libutil.a> <libbase.a> -lpthread -Wl,--end-group -Wl,--gc-sections")) << a;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

TEST_F(CxxRulesTest, CXX003_S08_ArchivesThatNeedEachOtherLinkOnLinux) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("util/jolt.build", R"(task util {
  use rule.cxx.library
  requires    = [base]
  cxx.sources = ["init.cpp", "use.cpp"]
}
)");
    write("util/init.cpp", "int util_init() { return 2; }\n");
    write("util/use.cpp", "int base_init();\nint use() { return base_init(); }\n");
    write("base/jolt.build", "task base {\n  use rule.cxx.library\n  cxx.sources = [\"base.cpp\"]\n}\n");
    write("base/base.cpp", "int util_init();\nint base_init() { return 40 + util_init(); }\n");
    write("app/main.cpp", "#include <cstdio>\nint use();\nint main() { std::printf(\"%d\\n\", use()); }\n");
    auto r = run({"app"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-gcc/app/bin/app")), "42\n");
}

namespace {

const std::string groupConfigs = R"(workspace {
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
config windows-amd64-gcc {
  os        = "windows"
  arch      = "amd64"
  toolchain = "gcc"
}
config macos-arm64-clang {
  os        = "macos"
  arch      = "arm64"
  toolchain = "clang"
}
)";

}  // namespace

// Evaluated only: no macOS or Windows toolchain runs here. msvc's row
// ("lib.lib z.lib", no group) is checked with an msvc toolchain from a task
// (tests/acceptance/msvc_test.cpp).
TEST_F(CxxRulesTest, CXX004_S08_GccAndClangLinkADependencysArchivesAndLibsInALinkGroupExceptOnMacos) {
    keepConfigs();
    write("jolt.workspace", groupConfigs);
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = glob(\"src/*.cpp\")\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n  cxx.libs    = [\"z\"]\n}\n");
    for (const auto& [config, want] : std::vector<std::pair<std::string, std::string>>{
             {"linux-amd64-gcc", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"linux-amd64-clang", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"windows-amd64-gcc", " <main.cpp.o> -Wl,--start-group <liblib.a> -lz -Wl,--end-group"},
             {"macos-arm64-clang", " <main.cpp.o> <liblib.a> -lz"}}) {
        SCOPED_TRACE(config);
        auto r = run({"app@" + config}, false);
        ASSERT_EQ(r.exit_code, 0) << errors(r);
        auto links = jobs(instance(r, "app@" + config), "cxx.link");
        ASSERT_EQ(links.size(), 1u);
        EXPECT_TRUE(args(*links[0]).ends_with(want)) << args(*links[0]);
    }
}

TEST_F(CxxRulesTest, CXX004_S09_TheLinkGroupIsPassedWhicheverLinkerTheDriverRuns) {
    keepConfigs();
    write("jolt.workspace", groupConfigs);
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = glob(\"src/*.cpp\")\n  cxx.headers = glob(\"include/**/*.h\")\n"
                            "  export headers { incpaths = [\"include\"] }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n  cxx.ldflags = [\"-fuse-ld=lld\"]\n}\n");
    write("app/main.cpp", "#include <cstdio>\n#include \"lib/lib.h\"\nint main() { std::printf(\"%d\\n\", a() + b()); }\n");
    const std::string inst = "app@linux-amd64-clang";
    const std::string want = " -Wl,--start-group <liblib.a> -Wl,--end-group -fuse-ld=lld";
    auto evaluated = run({inst}, false);
    ASSERT_EQ(evaluated.exit_code, 0) << errors(evaluated);
    auto links = jobs(instance(evaluated, inst), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_TRUE(args(*links[0]).ends_with(want)) << args(*links[0]);
    // And the link succeeds, if clang and lld are on the machine.
    if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    if (!OnPath("clang++") || !OnPath("ld.lld")) GTEST_SKIP() << "clang++ or ld.lld isn't on PATH";
    auto r = run({inst}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt/out/linux-amd64-clang/app/bin/app")), "3\n");
}

TEST_F(CxxRulesTest, CXX004_S10_ALinkWithoutArchivesSharedLibrariesOrLibsHasNoLinkGroup) {
    write("solo/jolt.build", "task solo {\n  use rule.cxx.executable\n  cxx.sources = [\"main.cpp\"]\n}\n");
    write("solo/main.cpp", "int main() { return 0; }\n");
    auto r = run({"solo"}, false);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto links = jobs(instance(r, "solo@linux-amd64-gcc"), "cxx.link");
    ASSERT_EQ(links.size(), 1u);
    EXPECT_EQ(args(*links[0]).find("--start-group"), std::string::npos) << args(*links[0]);
    EXPECT_EQ(args(*links[0]).find("--end-group"), std::string::npos) << args(*links[0]);
}

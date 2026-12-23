// End-to-end tests of the C/C++ primitives (CXX-004): a static library and
// an executable built with cxx.compile, cxx.archive and cxx.link in the
// sandbox.
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// Rules over the primitives, as rule.cxx.library and rule.cxx.executable
// will be (CXX-002, CXX-003).
const char* rules = R"(rule clib {
  param sources: list<path>
  param headers: list<path> = []
  param incpaths: list<path> = []
  param defines: list<string> = []
  for each s in sources {
    job cxx.compile {
      source   = s
      std      = "c++20"
      warnings = error
      defines  = defines
      incpaths = incpaths
    }
  }
  job cxx.archive {
    objects = outputs(".o")
    output  = "liblib.a"
  }
  export headers {
    files    = headers
    incpaths = incpaths
  }
  export archive { files = outputs(".a") }
}

rule cexe {
  param sources: list<path>
  for each s in sources {
    job cxx.compile {
      source   = s
      incpaths = deps.headers.incpaths
    }
  }
  job cxx.link {
    objects  = outputs(".o")
    archives = deps.archive.files
    output   = "app"
  }
  export bin { program = outputs("app") }
}
)";

class CxxTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "cxx-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        write("build/rules/cxx.rules", rules);
        write("lib/jolt.build", R"(task lib {
  use rule.clib
  clib.sources  = ["src/net/util.cpp", "src/io/util.cpp"]
  clib.headers  = ["include/lib.h"]
  clib.incpaths = ["include"]
  clib.defines  = ["GREETING=\"hello\""]
}
)");
        write("lib/include/lib.h", "#pragma once\nconst char* net();\nconst char* io();\n");
        write("lib/src/net/util.cpp", "#include \"lib.h\"\nconst char* net() { return GREETING; }\n");
        write("lib/src/io/util.cpp", "#include \"lib.h\"\nconst char* io() { return \"world\"; }\n");
        write("app/jolt.build", "task app {\n  requires = [lib]\n  use rule.cexe\n  cexe.sources = [\"main.cpp\"]\n}\n");
        write("app/main.cpp", "#include <cstdio>\n#include \"lib.h\"\nint main() { std::printf(\"%s, %s\\n\", net(), io()); }\n");
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    static std::string read(const std::string& p) {
        return ReadFile(p);
    }
    static std::string runProgram(const std::string& p) { return jolt::ident::Output({p}).value_or(""); }
    SessionResult run(std::vector<std::string> requests, const std::string& cacheDir = {}) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cacheDir.empty() ? cache : cacheDir;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
};

}  // namespace

TEST_F(CxxTest, CXX004_AStaticLibraryAndAnExecutableBuildAndRun) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(runProgram(Join(ws, ".jolt", "out", "linux-amd64-gcc", "app", "bin", "app")), "hello, world\n");
}

TEST_F(CxxTest, CXX004_S03_ObjectsOfSameNamedSourcesDontCollide) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::string> objects;
    for (const auto& i : r.instances) {
        for (const auto& j : i.jobs) {
            if (j.kind == "cxx.compile") objects.insert(objects.end(), j.outputs.begin(), j.outputs.end());
        }
    }
    EXPECT_EQ(objects, (std::vector<std::string>{"src/net/util.cpp.o", "src/io/util.cpp.o"}));
    EXPECT_TRUE(IsRegular(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a")));
}

TEST_F(CxxTest, CXX004_S06_ArchivesAreDeterministic) {
    ASSERT_EQ(run({"lib"}).exit_code, 0);
    std::string first = read(Join(ws, ".jolt", "out", "linux-amd64-gcc", "lib", "archive", "liblib.a"));
    // Built again from scratch, with another cache, a second later.
    ASSERT_EQ(run({"lib"}, Join(Dir(ws), "cache2")).exit_code, 0) << printed;
    std::string second = read(Join(ws, ".jolt", "out", "linux-amd64-gcc", "lib", "archive", "liblib.a"));
    EXPECT_FALSE(first.empty());
    EXPECT_EQ(first, second);
}

TEST_F(CxxTest, CXX004_ACompilerErrorFailsTheJobAndShowsItsOutput) {
    write("lib/src/io/util.cpp", "#include \"lib.h\"\nconst char* io() { return 42; }\n");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(printed.find("failed lib@linux-amd64-gcc cxx.compile src/io/util.cpp.o"), std::string::npos) << printed;
    EXPECT_NE(printed.find("util.cpp:2:"), std::string::npos) << printed;
}

TEST_F(CxxTest, CXX004_AFieldThePrimitiveDoesntKnowIsAnError) {
    write("build/rules/bad.rules", "rule bad {\n  job cxx.compile {\n    source   = \"a.cpp\"\n    optimise = \"speed\"\n  }\n}\n");
    write("bad/jolt.build", "task bad {\n  use rule.bad\n}\n");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/bad.rules:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("cxx.compile has no field \"optimise\""), std::string::npos) << errors(r);
}

TEST_F(CxxTest, CXX004_AValueAFieldDoesntAllowIsAnError) {
    write("build/rules/bad.rules", "rule bad {\n  job cxx.compile {\n    source   = \"a.cpp\"\n    optimize = fast\n  }\n}\n");
    write("bad/jolt.build", "task bad {\n  use rule.bad\n}\n");
    write("bad/a.cpp", "");
    auto r = run({"bad"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/bad.rules:4:16"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("fast"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("off, debug, speed, size"), std::string::npos) << errors(r);
}

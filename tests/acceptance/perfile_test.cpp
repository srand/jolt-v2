// Values for specific source files (DSL-012).
#include "dsl/rules.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <map>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* netBuild = R"(task net {
  use rule.cxx.library
  cxx.sources = glob("src/**/*.cpp")
  cxx.defines = ["NET_STATIC"]

  file "src/fast_path.cpp" {
    cxx.defines += ["NET_FAST"]
    cxx.flags   += ["-O3"]
  }
  file "src/legacy/*.cpp" { cxx.defines += ["LEGACY_API"] }
}
)";

class PerFileTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "perfile-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        MkdirAll(Join(ws, "rules"));
        write("net/jolt.build", netBuild);
        for (const char* f : {"net/src/a.cpp", "net/src/fast_path.cpp", "net/src/legacy/old.cpp", "net/src/legacy/older.cpp"}) {
            write(f, std::string("int f_") + std::to_string(std::hash<std::string>{}(f) % 100000) + "() { return 0; }\n");
        }
    }
    void TearDown() override {
        RemoveAll(Dir(ws));
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    SessionResult run(std::vector<std::string> requests, bool jobs = false) {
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
    // The arguments of the compile of source, in the instance.
    static std::string compileArgs(const SessionResult& r, const std::string& instance, const std::string& source) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind != "cxx.compile" || j.inputs.empty() || !j.inputs[0].text.ends_with(source)) continue;
                std::string s;
                for (const auto& a : j.run) s += a.String() + " ";
                return s;
            }
        }
        return "(no compile of " + source + ")";
    }
    static std::string fingerprint(const SessionResult& r, const std::string& instance, const std::string& source) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size(); ++k) {
                const auto& j = i.jobs[k];
                if (j.kind == "cxx.compile" && j.inputs[0].text.ends_with(source) && k < i.fingerprints.size()) return i.fingerprints[k];
            }
        }
        return "";
    }
};

}  // namespace

TEST(DSL012, GlobPatternsMatchPathsPartByPart) {
    using jolt::dsl::GlobMatch;
    EXPECT_TRUE(GlobMatch("src/a.cpp", "src/a.cpp"));
    EXPECT_TRUE(GlobMatch("src/*.cpp", "src/a.cpp"));
    EXPECT_FALSE(GlobMatch("src/*.cpp", "src/x/a.cpp"));
    EXPECT_TRUE(GlobMatch("src/**/*.cpp", "src/x/y/a.cpp"));
    EXPECT_TRUE(GlobMatch("src/**/*.cpp", "src/a.cpp"));
    EXPECT_TRUE(GlobMatch("*.pb.cc", "a.pb.cc"));
    EXPECT_TRUE(GlobMatch("src/?.cpp", "src/a.cpp"));
    EXPECT_FALSE(GlobMatch("src/a.cpp", "src/b.cpp"));
}

TEST_F(PerFileTest, DSL012_S01_OnlyTheNamedFileGetsTheExtraValues) {
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string fast = compileArgs(r, "net@linux-amd64-gcc", "src/fast_path.cpp");
    EXPECT_NE(fast.find("\"-DNET_STATIC\" \"-DNET_FAST\""), std::string::npos) << fast;
    EXPECT_NE(fast.find("\"-O3\""), std::string::npos) << fast;
    std::string a = compileArgs(r, "net@linux-amd64-gcc", "src/a.cpp");
    EXPECT_NE(a.find("\"-DNET_STATIC\""), std::string::npos) << a;
    EXPECT_EQ(a.find("NET_FAST"), std::string::npos) << a;
    EXPECT_EQ(a.find("-O3"), std::string::npos) << a;
}

TEST_F(PerFileTest, DSL012_S02_AGlobPatternAppliesToEveryMatchingFile) {
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const char* f : {"src/legacy/old.cpp", "src/legacy/older.cpp"}) {
        std::string a = compileArgs(r, "net@linux-amd64-gcc", f);
        EXPECT_NE(a.find("\"-DNET_STATIC\" \"-DLEGACY_API\""), std::string::npos) << a;
    }
    EXPECT_EQ(compileArgs(r, "net@linux-amd64-gcc", "src/a.cpp").find("LEGACY_API"), std::string::npos);
}

TEST_F(PerFileTest, DSL012_S03_APerFileChangeOnlyChangesThatFilesFingerprint) {
    JOLT_SKIP_LINUX_WORKSPACE();
    auto first = run({"net"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    std::string text = netBuild;
    text.replace(text.find("[\"NET_FAST\"]"), 12, "[\"NET_FASTER\"]");
    write("net/jolt.build", text);
    auto second = run({"net"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_NE(fingerprint(first, "net@linux-amd64-gcc", "src/fast_path.cpp"), fingerprint(second, "net@linux-amd64-gcc", "src/fast_path.cpp"));
    EXPECT_FALSE(fingerprint(first, "net@linux-amd64-gcc", "src/a.cpp").empty());
    EXPECT_EQ(fingerprint(first, "net@linux-amd64-gcc", "src/a.cpp"), fingerprint(second, "net@linux-amd64-gcc", "src/a.cpp"));
}

TEST_F(PerFileTest, DSL012_S04_SeveralMatchingBlocksApplyInWrittenOrder) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "  file \"src/legacy/old.cpp\" { cxx.defines = [\"ONLY_OLD\"] }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = compileArgs(r, "net@linux-amd64-gcc", "src/legacy/old.cpp");
    EXPECT_NE(a.find("\"-DONLY_OLD\""), std::string::npos) << a;
    EXPECT_EQ(a.find("NET_STATIC"), std::string::npos) << a;
    EXPECT_EQ(a.find("LEGACY_API"), std::string::npos) << a;
}

TEST_F(PerFileTest, DSL012_S05_APatternThatMatchesNoSourceIsAnError) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "  file \"src/fastpath.cpp\" { cxx.defines += [\"X\"] }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:11:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"src/fastpath.cpp\""), std::string::npos) << errors(r);
}

TEST_F(PerFileTest, DSL012_S06_OnlyPerFileParamsCanBeSetPerFile) {
    write("rules/extra.rules", "rule extra {\n  param linkflags: list<string> = []\n}\n");
    std::string text = netBuild;
    text.replace(text.find("  use rule.cxx.library\n"), 23, "  use rule.cxx.library\n  use rule.extra\n");
    text.insert(text.rfind("}"), "  file \"src/a.cpp\" { extra.linkflags += [\"-s\"] }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:12:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"extra.linkflags\" can't vary per file"), std::string::npos) << errors(r);
}

TEST_F(PerFileTest, DSL012_S07_GeneratedFilesReceivedThroughAResultCanBeMatched) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["a.pb.cc"]
    run     = ["gen"]
  }
  provide sources += outputs(".pb.cc")
}
)");
    write("api/jolt.build", R"(task api {
  pb = use rule.gen
  use rule.cxx.library { sources = pb.sources }

  file "*.pb.cc" { cxx.flags += ["-Wno-unused"] }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(compileArgs(r, "api@linux-amd64-gcc", "a.pb.cc").find("\"-Wno-unused\""), std::string::npos)
        << compileArgs(r, "api@linux-amd64-gcc", "a.pb.cc");
}

// The arguments of the job of a rule for source, in the instance.
static std::string ruleJobArgs(const SessionResult& r, const std::string& instance, const std::string& rule, const std::string& source,
                               std::size_t nth = 0) {
    for (const auto& i : r.instances) {
        if (i.name != instance) continue;
        for (const auto& j : i.jobs) {
            if (j.rule != rule || j.inputs.empty() || !j.inputs[0].String().ends_with(source)) continue;
            if (nth-- > 0) continue;
            std::string s;
            for (const auto& a : j.run) s += a.String() + " ";
            return s;
        }
    }
    return "(no job of " + rule + " for " + source + ")";
}

// Generated files an earlier rule of the family provided into task scope
// (an unassigned use) can be matched too (DSL-012 rule 8, DSL-008).
TEST_F(PerFileTest, DSL012_GeneratedFilesProvidedIntoTaskScopeCanBeMatched) {
    write("rules/gen.rules", R"(rule gen.a {
  job {
    outputs = ["a.pb.cc", "b.pb.cc"]
    run     = ["gen"]
  }
  provide sources += outputs(".pb.cc")
}

rule gen.b {
  param sources: list<path> = []
  param flags: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.o"]
      run     = ["cc", s] + flags
    }
  }
}
)");
    write("api/jolt.build", R"(task api {
  use rule.gen.a
  use rule.gen.b

  file "a.pb.cc" { gen.flags += ["-Wno-unused"] }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = ruleJobArgs(r, "api@linux-amd64-gcc", "gen.b", "/a.pb.cc");
    EXPECT_NE(a.find("\"-Wno-unused\""), std::string::npos) << a;
    std::string b = ruleJobArgs(r, "api@linux-amd64-gcc", "gen.b", "/b.pb.cc");
    EXPECT_NE(b.find("\"cc\""), std::string::npos) << b;
    EXPECT_EQ(b.find("-Wno-unused"), std::string::npos) << b;
}

// A file block's read of a result field the result doesn't have is an
// error also when no job needs the file block's value (DSL-008 rule 18).
TEST_F(PerFileTest, DSL012_AFileBlockReadingAMissingResultFieldIsAnErrorEvenIfNoJobNeedsIt) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["gen/"]
    run     = ["gen"]
  }
  provide incpaths += outputs("gen/")
}

rule chk.one {
  param sources: list<path> = []
  param flags: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.one"]
      run     = ["one", s] + flags
    }
  }
}

rule chk.two {
  param sources: list<path> = []
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.two"]
      run     = ["two", s]
    }
  }
}
)");
    write("api/a.cpp", "");
    write("api/b.cpp", "");
    // b.cpp is a source of chk.two only, so no job needs chk.flags for it.
    write("api/jolt.build", R"(task api {
  pb = use rule.gen
  use rule.chk.one { sources = ["a.cpp"] }
  use rule.chk.two { sources = ["b.cpp"] }

  file "b.cpp" { chk.flags += pb.nosuch }
}
)");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:6:", "result \"pb\"", "no field \"nosuch\"", "\"incpaths\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// A per-file re-read in a nested for each reads the defaults of the rule's
// params, not the loop variables that shadow them, in every iteration
// (DSL-008, DSL-012).
TEST_F(PerFileTest, DSL012_APerFileReReadInANestedLoopReadsTheEarlierParamsNotLoopVariables) {
    write("rules/demo.rules", R"(rule demo.decl {
  param y: list<string> = [] per_file
  param z: list<string> = []
}

rule demo.r {
  param x: string = "P"
  param sources: list<path> = []
  param flags: list<string> = [x] per_file
  for each x in ["one", "two"] {
    for each s in sources {
      job {
        inputs  = [s]
        outputs = ["${x}-${s.stem}.o"]
        run     = ["cc", x, s] + flags
      }
    }
  }
}
)");
    write("t/a.cpp", "");
    write("t/jolt.build", R"(task t {
  use rule.demo.decl
  use rule.demo.r {
    sources = ["a.cpp"]
    flags   = demo.y + demo.z
  }

  file "a.cpp" { demo.y = ["Y"] }
}
)");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string one = ruleJobArgs(r, "t@linux-amd64-gcc", "demo.r", "/a.cpp", 0);
    std::string two = ruleJobArgs(r, "t@linux-amd64-gcc", "demo.r", "/a.cpp", 1);
    EXPECT_NE(one.find("\"cc\" \"one\""), std::string::npos) << one;
    EXPECT_NE(one.find("\"Y\" \"P\" "), std::string::npos) << one;
    EXPECT_NE(two.find("\"cc\" \"two\""), std::string::npos) << two;
    EXPECT_NE(two.find("\"Y\" \"P\" "), std::string::npos) << two;
}

// A file block reads a result, as a use block after the result's use line
// does (DSL-008, DSL-012).
TEST_F(PerFileTest, DSL012_AFileBlockReadsAResult) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["gen/", "gen/a.pb.cc"]
    run     = ["gen"]
  }
  provide sources += outputs(".pb.cc")
  provide incpaths += outputs("gen/")
}
)");
    write("api/jolt.build", R"(task api {
  pb = use rule.gen
  use rule.cxx.library { sources = pb.sources }

  file "gen/*.pb.cc" { cxx.incpaths += pb.incpaths }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(compileArgs(r, "api@linux-amd64-gcc", "a.pb.cc").find("\"-I${path:gen/}\""), std::string::npos)
        << compileArgs(r, "api@linux-amd64-gcc", "a.pb.cc");
}

// A file block whose value a rule needs before the result's use line has
// run reads the result before its use line (DSL-008).
TEST_F(PerFileTest, DSL012_AFileBlockReadingAResultForARuleBeforeItsUseLineIsAnError) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["gen/"]
    run     = ["gen"]
  }
  provide incpaths += outputs("gen/")
}
)");
    write("api/a.cpp", "");
    write("api/jolt.build", R"(task api {
  use rule.cxx.library { sources = ["a.cpp"] }
  pb = use rule.gen

  file "a.cpp" { cxx.incpaths += pb.incpaths }
}
)");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"pb\""), std::string::npos) << errors(r);
}

TEST_F(PerFileTest, DSL012_S10_AShortNameInAFileBlockIsAnError) {
    std::string text = netBuild;
    text.insert(text.rfind("}"), "  file \"src/a.cpp\" { defines += [\"X\"] }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:11:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"defines\""), std::string::npos) << errors(r);
}

// The arguments of rule.tidy.run's job for source.
static std::string tidyArgs(const SessionResult& r, const std::string& source) {
    for (const auto& i : r.instances) {
        if (i.name != "net@linux-amd64-gcc") continue;
        for (const auto& j : i.jobs) {
            if (j.rule != "tidy.run" || j.inputs.empty() || !j.inputs[0].text.ends_with(source)) continue;
            std::string s;
            for (const auto& a : j.run) s += a.String() + " ";
            return s;
        }
    }
    return "(no tidy job for " + source + ")";
}

TEST_F(PerFileTest, DSL012_S11_APerFileValueReachesARuleOfAnotherFamilyThatReadsItInItsUseBlock) {
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    std::string text = netBuild;
    text.replace(text.find("  use rule.cxx.library\n"), 23,
                 "  use rule.cxx.library\n  use rule.tidy.run {\n    sources = cxx.sources\n    defines = cxx.defines\n  }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string fast = tidyArgs(r, "src/fast_path.cpp");
    EXPECT_NE(fast.find("\"${path:net/src/fast_path.cpp}\" \"NET_STATIC\" \"NET_FAST\" "), std::string::npos) << fast;
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"${path:net/src/a.cpp}\" \"NET_STATIC\" "), std::string::npos) << a;
    EXPECT_EQ(a.find("NET_FAST"), std::string::npos) << a;
    // The compile still gets its own per-file values.
    EXPECT_NE(compileArgs(r, "net@linux-amd64-gcc", "src/fast_path.cpp").find("\"-DNET_STATIC\" \"-DNET_FAST\""), std::string::npos);
}

// A right side that is an expression is read again for each source with
// that source's per-file values (DSL-012, DSL-008).
TEST_F(PerFileTest, DSL012_AnExpressionInAUseBlockGetsEachSourcesPerFileValues) {
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    std::string text = netBuild;
    text.replace(text.find("  use rule.cxx.library\n"), 23,
                 "  use rule.cxx.library\n  use rule.tidy.run {\n    sources = cxx.sources\n    defines = cxx.defines + [\"CHECK\"]\n  }\n");
    write("net/jolt.build", text);
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string fast = tidyArgs(r, "src/fast_path.cpp");
    EXPECT_NE(fast.find("\"NET_STATIC\" \"NET_FAST\" \"CHECK\" "), std::string::npos) << fast;
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"NET_STATIC\" \"CHECK\" "), std::string::npos) << a;
}

// A file block matches the sources a rule receives in its use block too
// (DSL-012), and its value reaches the rule that reads it there.
TEST_F(PerFileTest, DSL012_AFileBlockMatchesSourcesARuleReceivesInItsUseBlock) {
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/jolt.build", R"(task net {
  use rule.tidy.run {
    sources = glob("src/*.cpp")
    defines = cxx.defines
  }
  cxx.defines = ["NET"]

  file "src/fast_path.cpp" { cxx.defines += ["NET_FAST"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_NE(tidyArgs(r, "src/fast_path.cpp").find("\"NET\" \"NET_FAST\" "), std::string::npos) << tidyArgs(r, "src/fast_path.cpp");
    EXPECT_EQ(tidyArgs(r, "src/a.cpp").find("NET_FAST"), std::string::npos) << tidyArgs(r, "src/a.cpp");
}

// An address the task sets only in a file block has a value for the
// matching sources only (DSL-008-S46, DSL-012).
TEST_F(PerFileTest, DSL008_S46_AnAddressSetOnlyInAFileBlockIsSetForThoseSources) {
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = ["TIDY"] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/jolt.build", R"(task net {
  use rule.tidy.run {
    sources = glob("src/*.cpp")
    defines = cxx.defines
  }

  file "src/fast_path.cpp" { cxx.defines += ["NET_FAST"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string fast = tidyArgs(r, "src/fast_path.cpp");
    EXPECT_NE(fast.find("\"${path:net/src/fast_path.cpp}\" \"NET_FAST\" "), std::string::npos) << fast;
    EXPECT_EQ(fast.find("TIDY"), std::string::npos) << fast;
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"${path:net/src/a.cpp}\" \"TIDY\" "), std::string::npos) << a;
}

// += of such an address appends to the default for those sources (DSL-008).
TEST_F(PerFileTest, DSL008_PlusEqualsOfAnAddressSetOnlyInAFileBlockAppendsToTheDefault) {
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = ["TIDY"] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/jolt.build", R"(task net {
  use rule.tidy.run {
    sources  = glob("src/*.cpp")
    defines += cxx.defines
  }

  file "src/fast_path.cpp" { cxx.defines += ["NET_FAST"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string fast = tidyArgs(r, "src/fast_path.cpp");
    EXPECT_NE(fast.find("\"TIDY\" \"NET_FAST\" "), std::string::npos) << fast;
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"${path:net/src/a.cpp}\" \"TIDY\" "), std::string::npos) << a;
    EXPECT_EQ(a.find("NET_FAST"), std::string::npos) << a;
}

namespace {

// rule.tidy.run, whose job runs, reading defines natively in its family or
// from cxx.defines.
std::string runnableTidy(bool fromCxx) {
    return std::string("host sh\n\nrule tidy.run {\n") +
           (fromCxx ? "  param sources: list<path> from cxx.sources\n  param defines: list<string> from cxx.defines\n"
                    : "  param sources: list<path>\n  param defines: list<string>\n") +
           R"(  use host.sh
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["${host.sh}", "-c", ": > ${out}/${s.stem}.tidy"] + defines
    }
  }
  export out { files = outputs(".tidy") }
}
)";
}

std::string tidyFingerprint(const SessionResult& r) {
    for (const auto& i : r.instances) {
        if (i.name != "lint@linux-amd64-gcc") continue;
        for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
            if (i.jobs[k].rule == "tidy.run") return i.fingerprints[k];
        }
    }
    return "";
}

}  // namespace

// A param declared from an address counts in the job's fingerprint by the
// value it gives the job (DSL-008 rules 7 and 16): the same as the param
// read at its family's own address with the same value, and a change of the
// value at the declared address changes it. Params of rules are
// fingerprinted by their values in the job's command and fields, not by
// address or name.
TEST_F(PerFileTest, DSL008_AParamFromAnAddressCountsInTheFingerprintAsThatAddresssValue) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lint/a.cpp", "int a() { return 0; }\n");
    write("rules/tidy.rules", runnableTidy(true));
    write("lint/jolt.build", "task lint {\n  use rule.tidy.run\n  cxx.sources = [\"a.cpp\"]\n  cxx.defines = [\"X\"]\n}\n");
    auto from = run({"lint"}, true);
    ASSERT_EQ(from.exit_code, 0) << errors(from) << printed;
    write("rules/tidy.rules", runnableTidy(false));
    write("lint/jolt.build", "task lint {\n  use rule.tidy.run\n  tidy.sources = [\"a.cpp\"]\n  tidy.defines = [\"X\"]\n}\n");
    auto native = run({"lint"}, true);
    ASSERT_EQ(native.exit_code, 0) << errors(native) << printed;
    ASSERT_FALSE(tidyFingerprint(from).empty());
    EXPECT_EQ(tidyFingerprint(from), tidyFingerprint(native));
    write("rules/tidy.rules", runnableTidy(true));
    write("lint/jolt.build", "task lint {\n  use rule.tidy.run\n  cxx.sources = [\"a.cpp\"]\n  cxx.defines = [\"Y\"]\n}\n");
    auto changed = run({"lint"}, true);
    ASSERT_EQ(changed.exit_code, 0) << errors(changed) << printed;
    EXPECT_NE(tidyFingerprint(from), tidyFingerprint(changed));
}

TEST_F(PerFileTest, DSL008_S50_AFileBlocksValueForAnUnsetAddressBuildsOnTheReceivingParamsDefault) {
    write("rules/r.rules", "rule r.lib {\n  param defs: list<string> = []\n}\n");
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = ["Z"] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/b.cpp", "");
    write("net/jolt.build", R"(task net {
  use rule.r.lib
  use rule.tidy.run {
    sources = ["src/a.cpp", "b.cpp"]
    defines = r.defs + ["T"]
  }

  file "b.cpp" { r.defs += ["A"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"${path:net/src/a.cpp}\" \"Z\" \"T\" "), std::string::npos) << a;
    std::string b = tidyArgs(r, "/b.cpp");
    EXPECT_NE(b.find("\"${path:net/b.cpp}\" \"Z\" \"A\" \"T\" "), std::string::npos) << b;
}

// The default a file block's value builds on is the receiving param's, of
// its type, for every source alike: with the address of type list<string>
// and the receiving param of type list<path>, the default "z.h" is the path
// rules/z.h for b.cpp as it is for a.cpp, not converted to the address's
// type (DSL-008 rule 11).
TEST_F(PerFileTest, DSL008_S50_TheDefaultKeepsTheReceivingParamsTypeWhenTheAddressHasAnother) {
    write("rules/r.rules", "rule r.lib {\n  param defs: list<string> = []\n}\n");
    write("rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path>
  param defines: list<path> = ["z.h"] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/b.cpp", "");
    write("net/jolt.build", R"(task net {
  use rule.r.lib
  use rule.tidy.run {
    sources = ["src/a.cpp", "b.cpp"]
    defines = r.defs + ["T"]
  }

  file "b.cpp" { r.defs += ["A"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = tidyArgs(r, "src/a.cpp");
    EXPECT_NE(a.find("\"${path:net/src/a.cpp}\" \"${path:rules/z.h}\" "), std::string::npos) << a;
    std::string b = tidyArgs(r, "/b.cpp");
    EXPECT_NE(b.find("\"${path:net/b.cpp}\" \"${path:rules/z.h}\" "), std::string::npos) << b;
}

// A file block's values are task-scope values for the matching file, and a
// use block treats them as it treats task scope (DSL-012 rule 11).
namespace {

std::string netWithUseBlock(const std::string& block) {
    return "task net {\n  use rule.cxx.library {\n" + block + "\n  }\n  cxx.sources = [\"src/a.cpp\", \"src/fast_path.cpp\"]\n\n  file \"src/a.cpp\" { cxx.defines += [\"X\"] }\n}\n";
}

}  // namespace

TEST_F(PerFileTest, DSL012_S12_AUseBlocksInheritNoneKeepsFileBlockValuesOut) {
    write("net/jolt.build", netWithUseBlock("    inherit none\n    sources = cxx.sources"));
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = compileArgs(r, "net@linux-amd64-gcc", "src/a.cpp");
    EXPECT_NE(a.find("src/a.cpp"), std::string::npos) << a;
    EXPECT_EQ(a.find("-DX"), std::string::npos) << a;
}

// An inherit list without the param keeps them out too.
TEST_F(PerFileTest, DSL012_AnInheritListWithoutTheParamKeepsFileBlockValuesOut) {
    write("net/jolt.build", netWithUseBlock("    inherit [sources]"));
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = compileArgs(r, "net@linux-amd64-gcc", "src/a.cpp");
    EXPECT_NE(a.find("src/a.cpp"), std::string::npos) << a;
    EXPECT_EQ(a.find("-DX"), std::string::npos) << a;
    // And with the param in the list, they reach it.
    write("net/jolt.build", netWithUseBlock("    inherit [sources, defines]"));
    auto with = run({"net"});
    ASSERT_EQ(with.exit_code, 0) << errors(with);
    EXPECT_NE(compileArgs(with, "net@linux-amd64-gcc", "src/a.cpp").find("\"-DX\""), std::string::npos);
}

TEST_F(PerFileTest, DSL012_S13_AUseBlocksAssignmentReplacesFileBlockValues) {
    write("net/jolt.build", netWithUseBlock("    defines = [\"Z\"]"));
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    for (const char* f : {"src/a.cpp", "src/fast_path.cpp"}) {
        std::string args = compileArgs(r, "net@linux-amd64-gcc", f);
        EXPECT_NE(args.find("\"-DZ\""), std::string::npos) << args;
        EXPECT_EQ(args.find("-DX"), std::string::npos) << args;
    }
}

TEST_F(PerFileTest, DSL012_S14_AUseBlocksPlusEqualsBuildsOnFileBlockValues) {
    write("net/jolt.build", netWithUseBlock("    defines += [\"Z\"]"));
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string a = compileArgs(r, "net@linux-amd64-gcc", "src/a.cpp");
    EXPECT_NE(a.find("\"-DX\" \"-DZ\""), std::string::npos) << a;
    std::string b = compileArgs(r, "net@linux-amd64-gcc", "src/fast_path.cpp");
    EXPECT_NE(b.find("\"-DZ\""), std::string::npos) << b;
    EXPECT_EQ(b.find("-DX"), std::string::npos) << b;
}

// DSL-012 rule 1, DSL-019 rule 7: an inherited file block's pattern is
// relative to the derived task's recipe directory; the values inside keep
// the base's file, so the include path is the base's.
TEST_F(PerFileTest, DSL012_S15_AnInheritedFileBlocksPatternMatchesTheDerivedTasksSources) {
    write("a/jolt.build", "abstract task base {\n  use rule.cxx.executable\n  file \"src/x.cpp\" { cxx.incpaths += [\"include\"] }\n}\n");
    write("b/jolt.build", "task d : base {\n  cxx.sources = [\"src/x.cpp\"]\n}\n");
    write("b/src/x.cpp", "int main() { return 0; }\n");
    auto r = run({"d"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::string args = compileArgs(r, "d@linux-amd64-gcc", "src/x.cpp");
    EXPECT_NE(args.find("a/include"), std::string::npos) << args;
    EXPECT_EQ(args.find("b/include"), std::string::npos) << args;
}

// DSL-012 rule 4: the builtin C/C++ rules declare flags, cflags, cxxflags,
// asflags and candidates per_file too (CXX-002), each reaching only the
// matching sources' compiles.
TEST_F(PerFileTest, DSL012_TheBuiltinCxxRulesDeclareTheirFlagListsAndCandidatesPerFile) {
    write("mix/jolt.build", R"(task mix {
  use rule.cxx.library
  cxx.sources = ["a.cpp", "b.cpp", "c.c", "s.S"]

  file "a.cpp" {
    cxx.cxxflags   += ["-fno-rtti"]
    cxx.candidates += ["data/a.bin"]
  }
  file "c.c" { cxx.cflags += ["-Wstrict-prototypes"] }
  file "s.S" {
    cxx.flags   += ["-g0"]
    cxx.asflags += ["-Wa,--noexecstack"]
  }
}
)");
    for (const char* f : {"mix/a.cpp", "mix/b.cpp", "mix/c.c", "mix/s.S", "mix/data/a.bin"}) write(f, "\n");
    auto r = run({"mix"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> got;  // flags, candidates by source
    for (const auto& i : r.instances) {
        if (i.name != "mix@linux-amd64-gcc") continue;
        for (const auto& j : i.jobs) {
            if (j.kind != "cxx.compile") continue;
            auto& [flags, candidates] = got[j.fields.at("source").text];
            for (const auto& v : j.fields.at("flags").items) flags.push_back(v.Plain());
            for (const auto& v : j.fields.at("candidates").items) candidates.push_back(v.text);
        }
    }
    using V = std::vector<std::string>;
    EXPECT_EQ(got["mix/a.cpp"].first, (V{"-fno-rtti"}));
    EXPECT_EQ(got["mix/a.cpp"].second, (V{"mix/data/a.bin"}));
    EXPECT_EQ(got["mix/b.cpp"].first, V{});
    EXPECT_EQ(got["mix/b.cpp"].second, V{});
    EXPECT_EQ(got["mix/c.c"].first, (V{"-Wstrict-prototypes"}));
    EXPECT_EQ(got["mix/s.S"].first, (V{"-g0", "-Wa,--noexecstack"}));
}

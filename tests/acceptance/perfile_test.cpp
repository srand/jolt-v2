// Values for specific source files (DSL-012).
#include "dsl/rules.hpp"
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace jolt::engine;
namespace fs = std::filesystem;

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
    fs::path ws, cache;
    std::string printed;

    void SetUp() override {
        const char* home = std::getenv("HOME");
        fs::path base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
                        ("perfile-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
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
        fs::create_directories(ws / "rules");
        write("net/jolt.build", netBuild);
        for (const char* f : {"net/src/a.cpp", "net/src/fast_path.cpp", "net/src/legacy/old.cpp", "net/src/legacy/older.cpp"}) {
            write(f, std::string("int f_") + std::to_string(std::hash<std::string>{}(f) % 100000) + "() { return 0; }\n");
        }
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(ws.parent_path(), ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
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
  provides sources += outputs(".pb.cc")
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

// A file block reads a result, as a use block after the result's use line
// does (DSL-008, DSL-012).
TEST_F(PerFileTest, DSL012_AFileBlockReadsAResult) {
    write("rules/gen.rules", R"(rule gen {
  job {
    outputs = ["gen/", "gen/a.pb.cc"]
    run     = ["gen"]
  }
  provides sources += outputs(".pb.cc")
  provides incpaths += outputs("gen/")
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
  provides incpaths += outputs("gen/")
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

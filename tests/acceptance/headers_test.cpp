// End-to-end tests of fingerprinting compiles by the headers they read
// (IDENT-002), with the local cache.
#include "engine/execute.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <sstream>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class HeadersTest : public ::testing::Test {
protected:
    std::string ws, cache;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "headers-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        write("rules/plain.rules", R"(host sh

rule plain {
  param files: list<path>
  use host.sh
  job {
    inputs  = files
    outputs = ["x.txt"]
    run     = ["${host.sh}", "-c", "read l < x.h; echo \"$l\" > ${out}/x.txt"]
  }
  export out { files = outputs(".txt") }
}
)");
        write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["x.h", "y.h"]
  export headers { incpaths = ["."] }
}
)");
        write("lib/x.h", "#pragma once\nconstexpr int x = 1;\n");
        write("lib/y.h", "#pragma once\nconstexpr int y = 2;\n");
        write("lib/a.cpp", "#include \"x.h\"\nint a() { return x; }\n");
        write("lib/b.cpp", "#include \"y.h\"\nint b() { return y; }\n");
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
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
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
    bool compiled(const std::string& instance, const std::string& object) const {
        return printed.find("succeeded " + instance + "@linux-amd64-gcc cxx.compile " + object + " ") != std::string::npos;
    }
    static std::string fingerprintOf(const SessionResult& r, const std::string& instance, const std::string& output) {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (std::size_t k = 0; k < i.jobs.size(); ++k) {
                if (!i.jobs[k].outputs.empty() && i.jobs[k].outputs[0] == output && k < i.fingerprints.size()) return i.fingerprints[k];
            }
        }
        return "";
    }
    // The number of include records in each records file of the cache.
    std::vector<std::size_t> recordCounts() {
        std::vector<std::size_t> out;
        std::string dir = Join(cache, "includes");
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            std::string name = Base(p);
            if (!IsRegular(p) || name.ends_with(".lock") || name.ends_with(".tmp")) continue;
            std::string text = read(p);
            std::size_t n = 0;
            for (std::size_t at = 0; (at = text.find("--\n", at)) != std::string::npos; at += 3) ++n;
            out.push_back(n);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

}  // namespace

TEST(IDENT002, ADependencyFileListsItsPrerequisites) {
    std::string f = Join(TempDir(), "jolt-deps-" + std::to_string(gopp::os::Getpid()) + ".d");
    WriteFile(f, "/out/a.o: /ws/a.cpp /ws/x.h \\\n /ws/dir\\ with\\ space/y.h\n/ws/x.h:\n");
    EXPECT_EQ(DependencyFile(f), (std::vector<std::string>{"/ws/a.cpp", "/ws/x.h", "/ws/dir with space/y.h"}));
    Remove(f);
}

TEST_F(HeadersTest, IDENT002_S01_EditingAHeaderRebuildsOnlyTheCompilesThatReadIt) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/y.h", "#pragma once\nconstexpr int y = 3;\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "b.cpp.o")) << printed;
    EXPECT_FALSE(compiled("lib", "a.cpp.o")) << printed;
}

TEST_F(HeadersTest, IDENT002_S02_EditingADependencysHeaderRebuildsOnlyItsIncluders) {
    write("app/jolt.build", "task app {\n  use rule.cxx.library\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\", \"util.cpp\"]\n}\n");
    write("app/main.cpp", "#include \"x.h\"\nint m() { return x; }\n");
    write("app/util.cpp", "int u() { return 0; }\n");
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    write("lib/x.h", "#pragma once\nconstexpr int x = 5;\n");
    auto r = run({"app"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("app", "main.cpp.o")) << printed;
    EXPECT_FALSE(compiled("app", "util.cpp.o")) << printed;
}

TEST_F(HeadersTest, IDENT002_S03_AddingACandidateHeaderRebuildsEveryCompileThatCanSeeIt) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/z.h", "#pragma once\n");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\", \"b.cpp\"]\n  cxx.headers = [\"x.h\", \"y.h\", \"z.h\"]\n  export headers { incpaths = [\".\"] }\n}\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_TRUE(compiled("lib", "b.cpp.o")) << printed;
}

TEST_F(HeadersTest, IDENT002_S04_ANewHeaderThatShadowsAnotherIsNeverMissed) {
    write("base/jolt.build", "task base {\n  use rule.cxx.library\n  cxx.sources = []\n  cxx.headers = [\"cfg.h\"]\n  export headers { incpaths = [\".\"] }\n}\n");
    write("base/cfg.h", "#pragma once\nconstexpr const char* cfg = \"OLDCFG\";\n");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  requires    = [base]\n  cxx.sources = [\"a.cpp\"]\n  cxx.headers = [\"x.h\"]\n}\n");
    write("lib/a.cpp", "#include \"cfg.h\"\nconst char* a() { return cfg; }\n");
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    // lib's own cfg.h, first in the include path.
    write("lib/inc/cfg.h", "#pragma once\nconstexpr const char* cfg = \"NEWCFG\";\n");
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  requires     = [base]\n  cxx.sources  = [\"a.cpp\"]\n  cxx.headers  = [\"x.h\", \"inc/cfg.h\"]\n  cxx.incpaths = [\"inc\"]\n}\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "a.cpp.o")) << printed;
    std::string archive = read(Join(ws, ".jolt/out/linux-amd64-gcc/lib/archive/liblib.a"));
    EXPECT_NE(archive.find("NEWCFG"), std::string::npos);
    EXPECT_EQ(archive.find("OLDCFG"), std::string::npos);
}

TEST_F(HeadersTest, IDENT002_S05_SwitchingBackToAnEarlierHeaderVersionIsACacheHit) {
    auto first = run({"lib"});
    ASSERT_EQ(first.exit_code, 0) << printed;
    std::string original = read(Join(ws, "lib/x.h"));
    write("lib/x.h", "#pragma once\nconstexpr int x = 9;\n");
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/x.h", original);
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_EQ(fingerprintOf(r, "lib@linux-amd64-gcc", "a.cpp.o"), fingerprintOf(first, "lib@linux-amd64-gcc", "a.cpp.o"));
}

TEST_F(HeadersTest, IDENT002_S06_AtMost16IncludeRecordsAreKeptPerBaseFingerprint) {
    for (int v = 0; v < 17; ++v) {
        write("lib/x.h", "#pragma once\nconstexpr int x = " + std::to_string(100 + v) + ";\n");
        ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    }
    // b.cpp's compile has one record, a.cpp's the 16 latest of 17.
    EXPECT_EQ(recordCounts(), (std::vector<std::size_t>{1, 16}));
    // The first content's record is gone: back to it, a.cpp compiles again.
    write("lib/x.h", "#pragma once\nconstexpr int x = 100;\n");
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    EXPECT_TRUE(compiled("lib", "a.cpp.o")) << printed;
    // That added its record and dropped the then oldest, the second
    // content's; the third content's is still there.
    write("lib/x.h", "#pragma once\nconstexpr int x = 102;\n");
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    EXPECT_FALSE(compiled("lib", "a.cpp.o")) << printed;
}

TEST_F(HeadersTest, IDENT002_S09_JobsThatArentCompilesCountEveryDeclaredInput) {
    write("p/jolt.build", "task p {\n  use rule.plain\n  plain.files = [\"x.h\", \"y.h\"]\n}\n");
    write("p/x.h", "x\n");
    write("p/y.h", "y\n");
    auto first = run({"p"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    write("p/y.h", "changed\n");
    auto second = run({"p"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_NE(fingerprintOf(first, "p@linux-amd64-gcc", "x.txt"), fingerprintOf(second, "p@linux-amd64-gcc", "x.txt"));
}

TEST_F(HeadersTest, IDENT002_ADependencysGeneratedHeaderIsReadOnTheFirstBuild) {
    // The compile's candidate header is generated by a job that hasn't run
    // when the build looks its jobs up: its fingerprint is known once the
    // header exists.
    jolt::testing::HelperOnPath();  // host jolttest
    write("rules/gen.rules", R"(host jolttest

rule gen {
  param header: path
  use host.jolttest
  job {
    inputs  = [header]
    outputs = ["gen/", "gen/gen.h"]
    run     = ["${host.jolttest}", "__jolt-test", "copy", header, "${out}/gen/gen.h"]
  }
  export headers {
    files: list<path>     = outputs(".h")
    incpaths: list<path>  = outputs("gen/")
    defines: list<string> = []
  }
}
)");
    write("gen/jolt.build", "task gen {\n  use rule.gen\n  gen.header = \"gen.h.in\"\n}\n");
    write("gen/gen.h.in", "#pragma once\nconstexpr int generated = 7;\n");
    write("user/jolt.build", "task user {\n  use rule.cxx.library\n  requires    = [gen]\n  cxx.sources = [\"u.cpp\"]\n}\n");
    write("user/u.cpp", "#include \"gen.h\"\nint u() { return generated; }\n");
    auto r = run({"user"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("user", "u.cpp.o")) << printed;
}

TEST_F(HeadersTest, IDENT002_ACompileNoRecordMatchesIsLookedUpOnce) {
    // On a cold cache no include record matches lib's compiles. The lookups
    // of the jobs that read their outputs, lib's archive and the links of
    // three programs, wait for them to run instead of looking them up
    // again: each such lookup once walked every compile below it.
    for (const char* app : {"app1", "app2", "app3"}) {
        write(std::string(app) + "/jolt.build", std::string("task ") + app +
                                                    " {\n  use rule.cxx.executable\n  requires    = [lib]\n  cxx.sources = [\"main.cpp\"]\n}\n");
        write(std::string(app) + "/main.cpp", "int a();\nint main() { return a() - 1; }\n");
    }
    auto r = run({"app1", "app2", "app3"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::string id = read(Join(ws, ".jolt/log/latest"));
    while (!id.empty() && (id.back() == '\n' || id.back() == '\r')) id.pop_back();
    std::string log = read(Join(ws, ".jolt/log", id, "jolt.log"));
    for (const char* object : {"a.cpp.o", "b.cpp.o"}) {
        std::string prefix = std::string("lookup lib@linux-amd64-gcc cxx.compile ") + object + ": base fingerprint ";
        std::size_t n = 0;
        for (std::size_t at = 0; (at = log.find(prefix, at)) != std::string::npos; at += prefix.size()) {
            std::size_t eol = log.find('\n', at);
            if (log.substr(at, eol - at).find("no include record matches") != std::string::npos) ++n;
        }
        EXPECT_EQ(n, 1u) << object << "\n" << log;
    }
}

TEST_F(HeadersTest, IDENT002_AHeaderReadBesideItsSourceThroughADependencyIsInTheRecord) {
    // lib.tests sees lib's headers staged by name under deps/, but its
    // source, beside x.h in lib/, includes x.h with quotes, so the compiler
    // reads it at its workspace path: editing it rebuilds the compile.
    write("lib/jolt.build", R"(task lib {
  use rule.cxx.library
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = ["x.h", "y.h"]
  export headers { incpaths = ["."] }
}

task lib.tests {
  use rule.cxx.library
  requires    = [lib]
  cxx.sources = ["t.cpp"]
}
)");
    write("lib/t.cpp", "#include \"x.h\"\nint t() { return x; }\n");
    auto first = run({"lib.tests"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_TRUE(compiled("lib.tests", "t.cpp.o")) << printed;
    write("lib/x.h", "#pragma once\nconstexpr int x = 5;\n");
    auto second = run({"lib.tests"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_TRUE(compiled("lib.tests", "t.cpp.o")) << printed;
}

// Any job may declare candidates and a depfile (IDENT-002). The job of
// IDENT-002-S10 reads rules/api.proto, its input, and rules/proto/common.proto,
// one of its candidates, and names both in its depfile, relative to the
// directory it runs in, api/.
namespace {

class DepfileTest : public HeadersTest {
protected:
    static constexpr const char* defaultFields =
        "    inputs     = [\"api.proto\"]\n"
        "    candidates = glob(\"proto/**/*.proto\")\n"
        "    depfile    = \"gen/deps.d\"\n";
    // rules/proto.rules (host sh is declared in rules/plain.rules): its job
    // block's fields start on line 4, and its command writes depline as its
    // depfile.
    void protoRule(const std::string& depline = "gen/api.txt: ../rules/api.proto ../rules/proto/common.proto",
                   const std::string& fields = defaultFields) {
        write("rules/proto.rules", "rule proto {\n  use host.sh\n  job {\n" + fields +
                                       "    outputs    = [\"gen/api.txt\"]\n"
                                       "    run        = [\"${host.sh}\", \"-c\", \"c() { while read -r l; do echo $l; done < $1; }; { c ../rules/api.proto; c ../rules/proto/common.proto; } > ${out}/gen/api.txt; "
                                       "echo '" +
                                       depline + "' > ${out}/gen/deps.d\"]\n  }\n  export out { files = outputs(\".txt\") }\n}\n");
    }
    void SetUp() override {
        HeadersTest::SetUp();
        if (IsSkipped()) return;
        protoRule();
        write("rules/api.proto", "message Api {}\n");
        write("rules/proto/common.proto", "message Common {}\n");
        write("rules/proto/unused.proto", "message Unused {}\n");
        write("api/jolt.build", "task api {\n  use rule.proto\n}\n");
    }
    bool ran() const { return printed.find("succeeded api@linux-amd64-gcc job gen/api.txt ") != std::string::npos; }
};

}  // namespace

TEST(IDENT002, ParseDependencyFileReadsTheMakefileFormatOfGcc) {
    using V = std::vector<std::string>;
    auto deps = [](std::string_view text) { return std::get<V>(ParseDependencyFile(text)); };
    EXPECT_EQ(deps("gen/a.pb.cc gen/a.pb.h: a.proto \\\n proto/common.proto\nproto/common.proto:\n"), (V{"a.proto", "proto/common.proto"}));
    EXPECT_EQ(deps("out: dir\\ with\\ space/x.proto\r\n"), (V{"dir with space/x.proto"}));
    EXPECT_EQ(deps(""), V{});
    EXPECT_EQ(deps("out :\n\n"), V{});
}

TEST(IDENT002, ParseDependencyFileRejectsWhatIsntOne) {
    auto error = [](std::string_view text) {
        auto r = ParseDependencyFile(text);
        return std::holds_alternative<std::string>(r) ? std::get<std::string>(r) : std::string("(parsed)");
    };
    EXPECT_EQ(error("a.proto b.proto\n"), "line 1: \"a.proto\" has no \"target:\"");
    EXPECT_EQ(error("out: a\n: b\n"), "line 2: the rule has no target before \":\"");
    EXPECT_EQ(error("out: a \\\n b: c\n"), "line 1: \"b:\" after the rule's \":\"");
}

TEST_F(DepfileTest, IDENT002_S10_ACustomRulesJobWithADepfileRerunsOnlyForACandidateItRead) {
    auto first = run({"api"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    ASSERT_TRUE(ran()) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/api/out/gen/api.txt")), "message Api {}\nmessage Common {}\n");
    // The depfile isn't part of the artifact: the job doesn't declare it.
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/api/out/gen/deps.d")));
    write("rules/proto/unused.proto", "message Unused { int32 x = 1; }\n");
    auto second = run({"api"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_FALSE(ran()) << printed;
    EXPECT_EQ(fingerprintOf(second, "api@linux-amd64-gcc", "gen/api.txt"), fingerprintOf(first, "api@linux-amd64-gcc", "gen/api.txt"));
}

TEST_F(DepfileTest, IDENT002_S11_ChangingACandidateTheDepfileNamedRunsTheJobAgain) {
    ASSERT_EQ(run({"api"}).exit_code, 0) << printed;
    write("rules/proto/common.proto", "message Common { int32 y = 2; }\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran()) << printed;
    EXPECT_EQ(read(Join(ws, ".jolt/out/linux-amd64-gcc/api/out/gen/api.txt")), "message Api {}\nmessage Common { int32 y = 2; }\n");
}

TEST_F(DepfileTest, IDENT002_S12_ADepfileNamingAFileOutsideTheCandidatesFailsTheJob) {
    protoRule("gen/api.txt: /usr/include/stdio.h");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("api@linux-amd64-gcc job gen/api.txt: its depfile \"gen/deps.d\" names \"/usr/include/stdio.h\", which is neither a "
                             "candidate nor an input of the job"),
              std::string::npos)
        << errors(r);
}

TEST_F(DepfileTest, IDENT002_S13_CandidatesWithoutDepfileIsAnEvaluationError) {
    protoRule("", "    candidates = glob(\"proto/**/*.proto\")\n");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("rules/proto.rules:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the job of rule.proto that writes gen/api.txt declares candidates but no depfile"), std::string::npos) << errors(r);
}

TEST_F(DepfileTest, IDENT002_ADepfileWithoutCandidatesIsAnEvaluationError) {
    protoRule("", "    depfile = \"gen/deps.d\"\n");
    // In canonical format: aligned to depfile, the longest field.
    std::string rules = read(Join(ws, "rules/proto.rules"));
    rules.replace(rules.find("    outputs    ="), 16, "    outputs =");
    rules.replace(rules.find("    run        ="), 16, "    run     =");
    write("rules/proto.rules", rules);
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("rules/proto.rules:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the job of rule.proto that writes gen/api.txt declares a depfile but no candidates"), std::string::npos) << errors(r);
}

TEST_F(DepfileTest, IDENT002_AMissingDepfileFailsTheJob) {
    protoRule("gen/api.txt: ../rules/api.proto",
              "    inputs     = [\"api.proto\"]\n    candidates = glob(\"proto/**/*.proto\")\n    depfile    = \"gen/other.d\"\n");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("api@linux-amd64-gcc job gen/api.txt: its depfile \"gen/other.d\" is missing after the command succeeded"), std::string::npos)
        << errors(r);
}

TEST_F(DepfileTest, IDENT002_ADepfileThatCantBeParsedFailsTheJob) {
    protoRule("no-target");
    auto r = run({"api"});
    EXPECT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(errors(r).find("api@linux-amd64-gcc job gen/api.txt: its depfile \"gen/deps.d\" can't be parsed: line 1: \"no-target\" has no \"target:\""),
              std::string::npos)
        << errors(r);
}

TEST_F(DepfileTest, IDENT002_ADeclaredInputTheDepfileNamesCountsByContent) {
    // The depfile names only the input: no candidate was read.
    protoRule("gen/api.txt: ../rules/api.proto");
    ASSERT_EQ(run({"api"}).exit_code, 0) << printed;
    write("rules/proto/common.proto", "message Common { int32 y = 2; }\n");
    ASSERT_EQ(run({"api"}).exit_code, 0) << printed;
    EXPECT_FALSE(ran()) << printed;
    write("rules/api.proto", "message Api { int32 z = 3; }\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran()) << printed;
}

TEST_F(DepfileTest, IDENT002_AddingACandidateRunsTheJobAgain) {
    ASSERT_EQ(run({"api"}).exit_code, 0) << printed;
    write("rules/proto/extra.proto", "message Extra {}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ran()) << printed;
}

// ---- cxx.candidates (CXX-002 rule 13, IDENT-002 rules 2, 5 and 15)

namespace {

// a.cpp embeds data/logo.bin (C++26 #embed), which gcc's dependency file
// names; b.cpp reads nothing of data/.
class CandidatesTest : public HeadersTest {
protected:
    void SetUp() override {
        HeadersTest::SetUp();
        if (IsSkipped()) return;
        write("lib/data/logo.bin", "AB");
        write("lib/data/unused.bin", "unused");
        write("lib/data/extra.bin", "extra");
        write("lib/data/fw.bin", "FW01");
        write("lib/a.cpp", "#include \"x.h\"\nstatic const unsigned char logo[] = {\n#embed \"data/logo.bin\"\n};\nint a() { return x + logo[0]; }\n");
        build("[\"data/logo.bin\", \"data/unused.bin\"]");
    }
    void build(const std::string& candidates, const std::string& sources = "[\"a.cpp\", \"b.cpp\"]", const std::string& extra = "") {
        write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.std        = \"c++26\"\n  cxx.sources    = " + sources +
                                    "\n  cxx.headers    = [\"x.h\", \"y.h\"]\n  cxx.candidates = " + candidates + "\n" + extra +
                                    "  export headers { incpaths = [\".\"] }\n}\n");
    }
};

}  // namespace

TEST_F(CandidatesTest, IDENT002_S14_ChangingACxxCandidatesFileThatACompileEmbeddedRebuildsOnlyThatCompile) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/data/logo.bin", "CD");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_FALSE(compiled("lib", "b.cpp.o")) << printed;
}

TEST_F(CandidatesTest, IDENT002_S15_ChangingACxxCandidatesFileThatNoCompileReadRebuildsNothing) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/data/unused.bin", "changed");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_FALSE(compiled("lib", "b.cpp.o")) << printed;
}

TEST_F(CandidatesTest, IDENT002_S16_AddingACandidateForOneFileRebuildsOnlyThatFilesCompile) {
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    build("[\"data/logo.bin\", \"data/unused.bin\"]", "[\"a.cpp\", \"b.cpp\"]", "  file \"a.cpp\" { cxx.candidates += [\"data/extra.bin\"] }\n");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_FALSE(compiled("lib", "b.cpp.o")) << printed;
}

TEST_F(CandidatesTest, IDENT002_S17_AnAssemblySourcesCandidatesCountByContent) {
    write("lib/blob.S", ".section .rodata\n.globl fw\nfw:\n.incbin \"data/fw.bin\"\n");
    build("[\"data/fw.bin\"]", "[\"a.cpp\", \"b.cpp\", \"blob.S\"]", "  file \"a.cpp\" { cxx.candidates += [\"data/logo.bin\"] }\n");
    ASSERT_EQ(run({"lib"}).exit_code, 0) << printed;
    write("lib/data/fw.bin", "FW02");
    auto r = run({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(compiled("lib", "blob.S.o")) << printed;
    EXPECT_FALSE(compiled("lib", "a.cpp.o")) << printed;
    EXPECT_FALSE(compiled("lib", "b.cpp.o")) << printed;
}

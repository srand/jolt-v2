// End-to-end tests of rules and the jobs they declare (DSL-008), through the
// build session on real workspaces.
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* pbRule = R"(rule pb {
  param protos: list<path>
  tool protoc = task protoc@exec
  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}", p]
    }
  }
  provide sources += outputs(".pb.cc")
  provide headers += outputs(".pb.h")
}
rule pb.count {
  param sources: list<path> = []
  param headers: list<path> = []
  param tag: string = ""
  job {
    inputs  = sources + headers
    outputs = ["count.txt"]
    run     = ["count"] + sources + headers
  }
}
)";

// Stand-ins for builtin rules, which come with CXX-002, in a family of
// their own, cc, as the builtin rules are in cxx (DSL-008).
const char* standIns = R"(rule cc.library {
  param sources: list<path>
  param defines: list<string> = []
  job {
    inputs  = sources
    outputs = ["lib.a"]
    run     = ["ar"] + defines + sources
  }
}
rule executable {
  job {
    outputs = ["protoc"]
    run     = ["cc"]
  }
  export bin { program = outputs("protoc") }
}
rule cc.tidy {
  param defines: list<string> = []
  job {
    outputs = ["tidy.txt"]
    run     = ["tidy"] + defines
  }
}
)";

class RulesTest : public ::testing::Test {
protected:
    std::string ws;

    void SetUp() override {
        ws = Join(TempDir(), "jolt-rules-" + std::to_string(gopp::os::Getpid()) + "-" +
                             ::testing::UnitTest::GetInstance()->current_test_info()->name(), "ws");
        RemoveAll(Dir(ws));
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
        write("build/rules/pb.rules", pbRule);
        write("build/rules/standins.rules", standIns);
        write("protoc/jolt.build", "task protoc {\n  use rule.executable\n}\n");
        write("api/proto/a.proto", "");
        write("api/proto/b.proto", "");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text);
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.cache_dir = Join(Dir(ws), "cache");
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
    static std::string args(const jolt::dsl::DeclaredJob& j) {
        std::string s;
        for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
        return s;
    }
};

}  // namespace

TEST_F(RulesTest, DSL008_S01_OneJobPerFile) {
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 2u);
    EXPECT_EQ(api->jobs[0].inputs[0].text, "api/proto/a.proto");
    EXPECT_EQ(api->jobs[1].inputs[0].text, "api/proto/b.proto");
    EXPECT_EQ(api->jobs[0].outputs, (std::vector<std::string>{"a.pb.cc", "a.pb.h"}));
    // ${protoc} and ${out} stay symbolic, and so does the staged input.
    EXPECT_EQ(args(api->jobs[0]), "\"${tool:protoc}\" \"--cpp_out=${out}\" \"${path:api/proto/a.proto}\"");
}

TEST_F(RulesTest, DSL008_ToolIsADependencyForTheExecutionPlatform) {
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    EXPECT_EQ(api->deps, (std::vector<std::string>{"protoc@linux-amd64-gcc"}));
}

TEST_F(RulesTest, DSL008_S02_ProvidedOutputsFeedALaterRuleThroughAResult) {
    write("api/jolt.build", "task api {\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n  use rule.cc.library { sources = msgs.sources }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 3u);
    const auto& lib = api->jobs[2];
    ASSERT_EQ(lib.inputs.size(), 2u);
    EXPECT_EQ(lib.inputs[0].String(), "out:api@linux-amd64-gcc/pb#0/a.pb.cc");
    EXPECT_EQ(lib.inputs[1].String(), "out:api@linux-amd64-gcc/pb#1/b.pb.cc");
}

TEST_F(RulesTest, DSL008_S03_ValuesInAUseBlockAreSeenOnlyByThatRule) {
    write("api/jolt.build",
          "task api {\n  cc.defines = [\"API\"]\n  cc.sources = []\n  use rule.cc.library { defines += [\"EXTRA\"] }\n  use rule.cc.tidy\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 2u);
    EXPECT_EQ(args(api->jobs[0]), "\"ar\" \"API\" \"EXTRA\"");
    EXPECT_EQ(args(api->jobs[1]), "\"tidy\" \"API\"");
}

TEST_F(RulesTest, DSL008_S04_AssignmentOrderDoesntMatter) {
    write("a/jolt.build", "task a {\n  cc.sources = [\"x.cpp\"]\n  use rule.cc.library\n}\n");
    write("b/jolt.build", "task b {\n  use rule.cc.library\n  cc.sources = [\"x.cpp\"]\n}\n");
    auto r = run({"a", "b"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* a = instance(r, "a@linux-amd64-gcc");
    auto* b = instance(r, "b@linux-amd64-gcc");
    ASSERT_TRUE(a && b);
    EXPECT_EQ(a->jobs[0].inputs[0].text, "a/x.cpp");
    EXPECT_EQ(b->jobs[0].inputs[0].text, "b/x.cpp");
    EXPECT_EQ(a->jobs.size(), b->jobs.size());
}

TEST_F(RulesTest, DSL008_S05_UndeclaredNameIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library\n  cc.sources = []\n  sorces     = [\"x.cpp\"]\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"sorces\""), std::string::npos) << errors(r);
}

// A use block names the rule's params by their short names; a name the
// rule doesn't declare is an error naming it, and so is a param named by
// its task-scope address (DSL-008).
TEST_F(RulesTest, DSL008_AUseBlockNameTheRuleDoesntDeclareIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library {\n    sources = []\n    sorces  = [\"x.cpp\"]\n  }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("declares no param \"sorces\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_AUseBlockNamingAParamByItsAddressIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library {\n    cc.sources = []\n  }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("by their short names: sources, not cc.sources"), std::string::npos) << errors(r);
}

// A rule declares each param by a short name (DSL-008).
TEST_F(RulesTest, DSL008_AParamNameWithADotIsAnError) {
    write("build/rules/dotted.rules", "rule dotted {\n  param cc.defines: list<string> = []\n}\n");
    write("api/jolt.build", "task api {\n  use rule.cc.tidy\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/dotted.rules:2:3: a rule declares params by short names, and \"cc.defines\" contains \".\""),
              std::string::npos)
        << errors(r);
}

// A rule reads its params by their short names; an unknown dotted name is
// named whole (DSL-008).
TEST_F(RulesTest, DSL008_AnUnknownDottedNameInARuleIsNamedWhole) {
    write("build/rules/typo.rules", "rule typo {\n  param defines: list<string> = []\n  job {\n    run = [\"x\"] + cxx.defnes\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.typo\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/typo.rules:4:19: unknown name \"cxx.defnes\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S09_ToolTaskWithoutBinArtifactIsAnError) {
    write("protoc/jolt.build", "task protoc {\n  use rule.cc.tidy\n}\n");
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/pb.rules:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the tool \"protoc\" runs the task \"protoc\", which has no bin artifact"), std::string::npos) << errors(r);
    for (const auto& i : r.instances) EXPECT_TRUE(i.fingerprints.empty()) << i.name;  // no job ran
}

TEST_F(RulesTest, DSL008_S10_BinArtifactWithoutProgramIsAnError) {
    write("protoc/jolt.build", "task protoc {\n  export bin { files = [\"protoc.sh\"] }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/pb.rules:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the tool \"protoc\" runs the task \"protoc\", whose bin artifact has no program"), std::string::npos)
        << errors(r);
}

TEST_F(RulesTest, DSL008_RulesDeclaringOneParamWithDifferentTypesAreAnError) {
    write("build/rules/clash.rules", "rule cc.clash {\n  param defines: list<path> = []\n  job {\n    run = [\"x\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  cc.sources = []\n  use rule.cc.library\n  use rule.cc.clash\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"cc.library\" and \"cc.clash\" both declare \"cc.defines\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_MissingValueForARuleParamIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("needs a value for \"cc.sources\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_UnknownRuleIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.nosuch\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("no rule named \"rule.nosuch\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_OutputsMayNotLeaveOut) {
    write("build/rules/bad.rules", "rule bad {\n  job {\n    outputs = [\"../x\"]\n    run     = [\"x\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.bad\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("must stay inside"), std::string::npos) << errors(r);
}

// ---- families and short names (DSL-008)

namespace {

const char* demoRule = R"(rule demo.gen {
  param n: string
  job {
    outputs = ["n.txt"]
    run     = ["echo", n]
  }
}
)";

const char* ppRule = R"(rule gen.pp {
  param n: string
  job {
    outputs = ["n.txt"]
    run     = ["echo", n]
  }
}
)";

}  // namespace

TEST_F(RulesTest, DSL008_S16_ARuleDeclaresShortNamesAddressedByItsFamilyInTaskScope) {
    write("build/rules/demo.rules", demoRule);
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* t = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(t);
    ASSERT_EQ(t->jobs.size(), 1u);
    EXPECT_EQ(t->jobs[0].rule, "demo.gen");
    EXPECT_EQ(args(t->jobs[0]), "\"echo\" \"x\"");
}

TEST_F(RulesTest, DSL008_S18_AWorkspaceRuleNamedInABuiltinFamilyIsAnError) {
    write("build/rules/demo.rules", demoRule);
    write("build/rules/x.rules", "rule cxx.mine {\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/x.rules:1:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the rule \"cxx.mine\" is in the family \"cxx\" of Jolt's builtin rules"), std::string::npos) << errors(r);
    for (const auto& i : r.instances) EXPECT_TRUE(i.fingerprints.empty()) << i.name;  // no job ran
}

// The families of rule.tree and rule.archive (FILES-001, FILES-002) are
// reserved too (DSL-008 rule 3).
TEST_F(RulesTest, DSL008_S18_TheFamiliesTreeAndArchiveAreBuiltin) {
    for (const std::string family : {"tree", "archive"}) {
        write("build/rules/demo.rules", demoRule);
        write("build/rules/x.rules", "rule " + family + ".mine {\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
        write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
        auto r = run({"t"});
        EXPECT_EQ(r.exit_code, 1) << family;
        EXPECT_NE(errors(r).find("the rule \"" + family + ".mine\" is in the family \"" + family + "\" of Jolt's builtin rules"), std::string::npos)
            << errors(r);
    }
}

// npm is a builtin family (NODE-001) before Jolt ships a rule of it
// (DSL-008 rule 3).
TEST_F(RulesTest, DSL008_TheFamilyNpmIsBuiltinBeforeItsRulesExist) {
    write("build/rules/demo.rules", demoRule);
    write("build/rules/x.rules", "rule npm.mine {\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the rule \"npm.mine\" is in the family \"npm\" of Jolt's builtin rules"), std::string::npos) << errors(r);
}

// A workspace rule with exactly a builtin rule's name gets the error of
// DSL-011 instead (DSL-008).
TEST_F(RulesTest, DSL008_AWorkspaceRuleWithABuiltinRulesNameIsDefinedTwice) {
    write("build/rules/x.rules", "rule cxx.library {\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.cc.tidy\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the rule \"cxx.library\" is defined twice"), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("family"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S19_AValueAddressedByAnotherFamilyThanTheRulesIsUndeclared) {
    write("build/rules/demo.rules", ppRule);
    write("t/jolt.build", "task t {\n  use rule.gen.pp\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("t/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("declares \"demo.n\""), std::string::npos) << errors(r);
}

// The Review Focus of the plan: a short name at task level is undeclared,
// with no silent mapping to the family (DSL-008).
TEST_F(RulesTest, DSL008_AShortNameAtTaskLevelIsUndeclared) {
    write("build/rules/demo.rules", demoRule);
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("t/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("no rule used by the task \"t\" declares \"n\""), std::string::npos) << errors(r);
}

// ---- inherit, cross-family reads and declared addresses (DSL-008)

TEST_F(RulesTest, DSL008_S23_PlusEqualsWithInheritNoneAppendsToTheParamsDefault) {
    write("build/rules/opt.rules", R"(rule demo.opt {
  param flags: list<string> = ["-O1"]
  job {
    outputs = ["o"]
    run     = ["cc"] + flags
  }
}
)");
    write("t/jolt.build", R"(task t {
  demo.flags = ["-O3"]
  use rule.demo.opt {
    inherit none
    flags += ["-g"]
  }
}
)");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* t = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(t);
    ASSERT_EQ(t->jobs.size(), 1u);
    EXPECT_EQ(args(t->jobs[0]), "\"cc\" \"-O1\" \"-g\"");
}

// Values that an earlier rule provided are filtered by inherit like any
// other (DSL-008).
TEST_F(RulesTest, DSL008_InheritFiltersProvidedValues) {
    write("api/jolt.build", R"(task api {
  use rule.pb { protos = glob("proto/*.proto") }
  use rule.pb.count { inherit [tag] }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 3u);
    EXPECT_TRUE(api->jobs[2].inputs.empty()) << args(api->jobs[2]);
}

namespace {

// A rule of the family tidy that reads what a C/C++ library gets.
const char* tidyRun = R"(rule tidy.run {
  param sources: list<path>
  param defines: list<string> = []
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)";

// The same, with its params declared from the addresses of cxx.
const char* tidyFromCxx = R"(rule tidy.run {
  param sources: list<path> from cxx.sources
  param defines: list<string> from cxx.defines
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)";

}  // namespace

TEST_F(RulesTest, DSL008_S33_AUseBlocksRightSideReadsAnotherFamilysTaskScopeValue) {
    write("build/rules/tidy.rules", tidyRun);
    write("net/a.cpp", "");
    write("net/jolt.build", R"(task net {
  cxx.sources = ["a.cpp"]
  cxx.defines = ["NET"]
  use rule.tidy.run {
    sources = cxx.sources
    defines = cxx.defines
  }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* net = instance(r, "net@linux-amd64-gcc");
    ASSERT_TRUE(net);
    ASSERT_EQ(net->jobs.size(), 1u);
    ASSERT_EQ(net->jobs[0].inputs.size(), 1u);
    EXPECT_EQ(net->jobs[0].inputs[0].text, "net/a.cpp");
    EXPECT_EQ(args(net->jobs[0]), "\"tidy\" \"${path:net/a.cpp}\" \"NET\"");
}

// A right side can be an expression over task-scope values (DSL-008).
TEST_F(RulesTest, DSL008_AUseBlocksRightSideIsAnExpressionOverTaskScopeValues) {
    write("build/rules/tidy.rules", tidyRun);
    write("net/a.cpp", "");
    write("net/b.cpp", "");
    write("net/jolt.build", R"(task net {
  cxx.sources = ["a.cpp"]
  cxx.defines = ["NET"]
  use rule.tidy.run {
    sources = cxx.sources + ["b.cpp"]
    defines = cxx.defines + ["CHECK"]
  }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* net = instance(r, "net@linux-amd64-gcc");
    ASSERT_TRUE(net);
    ASSERT_EQ(net->jobs.size(), 2u);
    EXPECT_EQ(args(net->jobs[0]), "\"tidy\" \"${path:net/a.cpp}\" \"NET\" \"CHECK\"");
    EXPECT_EQ(args(net->jobs[1]), "\"tidy\" \"${path:net/b.cpp}\" \"NET\" \"CHECK\"");
}

TEST_F(RulesTest, DSL008_S38_AParamDeclaredFromAnotherFamilysAddressReceivesThatValue) {
    write("build/rules/tidy.rules", tidyFromCxx);
    write("net/a.cpp", "int a() { return 0; }\n");
    write("net/jolt.build", R"(task net {
  cxx.sources = ["a.cpp"]
  cxx.defines = ["FAST"]
  use rule.cxx.library
  use rule.tidy.run
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* net = instance(r, "net@linux-amd64-gcc");
    ASSERT_TRUE(net);
    const jolt::dsl::DeclaredJob* tidy = nullptr;
    for (const auto& j : net->jobs) {
        if (j.rule == "tidy.run") tidy = &j;
    }
    ASSERT_TRUE(tidy);
    EXPECT_EQ(args(*tidy), "\"tidy\" \"${path:net/a.cpp}\" \"FAST\"");
}

TEST_F(RulesTest, DSL008_S39_APerFileParamDeclaredFromAnAddressReceivesItsPerFileValues) {
    write("build/rules/tidy.rules", R"(rule tidy.run {
  param sources: list<path> from cxx.sources
  param defines: list<string> from cxx.defines = [] per_file
  for each s in sources {
    job {
      inputs  = [s]
      outputs = ["${s.stem}.tidy"]
      run     = ["tidy", s] + defines
    }
  }
}
)");
    write("net/a.cpp", "");
    write("net/b.cpp", "");
    write("net/jolt.build", R"(task net {
  cxx.sources = ["a.cpp", "b.cpp"]
  use rule.tidy.run

  file "b.cpp" { cxx.defines += ["SLOW"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* net = instance(r, "net@linux-amd64-gcc");
    ASSERT_TRUE(net);
    ASSERT_EQ(net->jobs.size(), 2u);
    EXPECT_EQ(args(net->jobs[0]), "\"tidy\" \"${path:net/a.cpp}\"");
    EXPECT_EQ(args(net->jobs[1]), "\"tidy\" \"${path:net/b.cpp}\" \"SLOW\"");
}

TEST_F(RulesTest, DSL008_S40_AUseBlockSetsAParamDeclaredFromAnAddressByItsShortName) {
    write("build/rules/tidy.rules", tidyFromCxx);
    write("net/a.cpp", "");
    write("net/jolt.build", R"(task net {
  cxx.sources = ["a.cpp"]
  cxx.defines = ["FAST"]
  use rule.tidy.run { defines += ["CHECK"] }
}
)");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* net = instance(r, "net@linux-amd64-gcc");
    ASSERT_TRUE(net);
    ASSERT_EQ(net->jobs.size(), 1u);
    EXPECT_EQ(args(net->jobs[0]), "\"tidy\" \"${path:net/a.cpp}\" \"FAST\" \"CHECK\"");
}

TEST_F(RulesTest, DSL008_S41_ATaskMaySetAnAddressThatOnlyADeclaredAddressNames) {
    write("build/rules/tidy.rules", tidyFromCxx);
    write("lint/a.cpp", "");
    write("lint/jolt.build", R"(task lint {
  use rule.tidy.run
  cxx.sources = ["a.cpp"]
  cxx.defines = ["FAST"]
}
)");
    auto r = run({"lint"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(errors(r).find("cxx.defines"), std::string::npos) << errors(r);
    auto* lint = instance(r, "lint@linux-amd64-gcc");
    ASSERT_TRUE(lint);
    ASSERT_EQ(lint->jobs.size(), 1u);
    EXPECT_EQ(args(lint->jobs[0]), "\"tidy\" \"${path:lint/a.cpp}\" \"FAST\"");
}

// With a declared address, the family's own address names nothing (DSL-008).
TEST_F(RulesTest, DSL008_AParamDeclaredFromAnAddressIsntAtItsFamilysAddress) {
    write("build/rules/tidy.rules", tidyFromCxx);
    write("lint/a.cpp", "");
    write("lint/jolt.build", "task lint {\n  use rule.tidy.run\n  cxx.sources  = [\"a.cpp\"]\n  tidy.defines = [\"FAST\"]\n}\n");
    auto r = run({"lint"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lint/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("declares \"tidy.defines\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S42_AnAddressOfOnePartIsAnError) {
    write("build/rules/demo.rules", demoRule);
    write("build/rules/tidy.rules", "rule tidy.run {\n  param defines: list<string> from defines\n}\n");
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/tidy.rules:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the param \"defines\""), std::string::npos) << errors(r);
    for (const auto& i : r.instances) EXPECT_TRUE(i.fingerprints.empty()) << i.name;  // no job ran
}

namespace {

// A rule of the family tidy whose defines have a default.
const char* tidyDefault = R"(rule tidy.run {
  param defines: list<string> = ["TIDY"]
  job {
    outputs = ["tidy.txt"]
    run     = ["tidy"] + defines
  }
}
)";

// The arguments of the task's job of rule.tidy.run.
std::string tidyArgs(const SessionResult& r, const std::string& instance) {
    for (const auto& i : r.instances) {
        if (i.name != instance) continue;
        for (const auto& j : i.jobs) {
            if (j.rule != "tidy.run") continue;
            std::string s;
            for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
            return s;
        }
    }
    return "(no tidy job)";
}

}  // namespace

// rule.cxx.library declares cxx.defines, and the task never sets it.
TEST_F(RulesTest, DSL008_S46_ReadingAnAddressTheTaskNeverSetsGivesTheReceivingParamItsDefault) {
    write("build/rules/tidy.rules", tidyDefault);
    write("net/a.cpp", "");
    write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.cxx.library\n  use rule.tidy.run { defines = cxx.defines }\n}\n");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(tidyArgs(r, "net@linux-amd64-gcc"), "\"tidy\" \"TIDY\"");
}

// A bare read of an unset declared address leaves the param what it
// inherited (DSL-008).
TEST_F(RulesTest, DSL008_ReadingAnUnsetAddressKeepsWhatTheParamInherited) {
    write("build/rules/tidy.rules", tidyDefault);
    write("net/a.cpp", "");
    write("net/jolt.build", "task net {\n  cxx.sources  = [\"a.cpp\"]\n  tidy.defines = [\"T\"]\n  use rule.cxx.library\n"
                            "  use rule.tidy.run { defines = cxx.defines }\n}\n");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(tidyArgs(r, "net@linux-amd64-gcc"), "\"tidy\" \"T\"");
}

// Without a default, the rule needs a value (DSL-008).
TEST_F(RulesTest, DSL008_ReadingAnUnsetAddressIntoAParamWithoutADefaultNeedsAValue) {
    write("build/rules/tidy.rules", tidyRun);
    write("net/jolt.build", "task net {\n  use rule.tidy.run { sources = cxx.sources }\n  use rule.cxx.library\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("needs a value for \"tidy.sources\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S48_AnUnsetAddressInsideAnExpressionReadsAsTheReceivingParamsDefault) {
    write("build/rules/tidy.rules", tidyDefault);
    write("net/a.cpp", "");
    write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.cxx.library\n"
                            "  use rule.tidy.run { defines = cxx.defines + [\"X\"] }\n}\n");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(tidyArgs(r, "net@linux-amd64-gcc"), "\"tidy\" \"TIDY\" \"X\"");
}

// Inside an expression, with no default, the rule needs a value, named
// where the address is read (DSL-008 rule 11).
TEST_F(RulesTest, DSL008_AnUnsetAddressInsideAnExpressionWithoutADefaultNeedsAValue) {
    write("build/rules/tidy.rules", tidyRun);
    write("net/jolt.build", "task net {\n  use rule.tidy.run { sources = cxx.sources + [\"a.cpp\"] }\n  use rule.cxx.library\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("needs a value for \"tidy.sources\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("net/jolt.build:2:33:"), std::string::npos) << errors(r);
}

// The default an unset address reads as is the value the param gets
// without the block: a default that reads an earlier param sees that
// param's value, also one the block sets (DSL-008).
TEST_F(RulesTest, DSL008_AnUnsetAddressReadsAsADefaultThatReadsAnEarlierParam) {
    write("build/rules/tidy.rules", R"(rule tidy.run {
  param a: list<string> = ["A"]
  param b: list<string> = a
  job {
    outputs = ["tidy.txt"]
    run     = ["tidy"] + b
  }
}
)");
    write("net/a.cpp", "");
    write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.cxx.library\n"
                            "  use rule.tidy.run { b = cxx.defines + [\"X\"] }\n}\n");
    auto r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(tidyArgs(r, "net@linux-amd64-gcc"), "\"tidy\" \"A\" \"X\"");
    write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.cxx.library\n"
                            "  use rule.tidy.run {\n    b = cxx.defines + [\"X\"]\n    a = [\"Z\"]\n  }\n}\n");
    r = run({"net"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(tidyArgs(r, "net@linux-amd64-gcc"), "\"tidy\" \"Z\" \"X\"");
}

// A rule that doesn't exist is the error, not a read of an address that a
// rule after it declares (DSL-008).
TEST_F(RulesTest, DSL008_AMissingRuleIsReportedBeforeTheReadsOfTheRulesAfterIt) {
    write("build/rules/tidy.rules", tidyDefault);
    write("net/a.cpp", "");
    write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.tidy.run { defines = cxx.defines + [\"X\"] }\n"
                            "  use rule.nosuch\n  use rule.cxx.library\n}\n");
    auto r = run({"net"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("net/jolt.build:4:3: there is no rule named \"rule.nosuch\""), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("declares"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S49_ReadingAnAddressNoUsedRuleDeclaresIsAnError) {
    write("build/rules/tidy.rules", tidyDefault);
    write("net/a.cpp", "");
    for (const std::string rhs : {"cxx.defins", "cxx.defins + [\"X\"]"}) {
        write("net/jolt.build", "task net {\n  cxx.sources = [\"a.cpp\"]\n  use rule.tidy.run {\n    defines = " + rhs +
                                    "\n  }\n  use rule.cxx.library\n}\n");
        auto r = run({"net"});
        EXPECT_EQ(r.exit_code, 1) << rhs;
        EXPECT_NE(errors(r).find("net/jolt.build:4:"), std::string::npos) << rhs << ": " << errors(r);
        EXPECT_NE(errors(r).find("\"cxx.defins\""), std::string::npos) << rhs << ": " << errors(r);
        EXPECT_EQ(errors(r).find("unknown name"), std::string::npos) << rhs << ": " << errors(r);
    }
}

TEST_F(RulesTest, DSL008_S47_TwoInheritStatementsInOneUseBlockAreAnError) {
    write("build/rules/opt.rules", "rule demo.opt {\n  param std: string = \"a\"\n  param warnings: string = \"b\"\n  job {\n    run = [\"cc\", std, warnings]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.demo.opt {\n    inherit [std]\n    inherit [warnings]\n  }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("t/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("t/jolt.build:3"), std::string::npos) << e;
}

// ---- results (DSL-008)

namespace {

// The run arguments of the jobs of a rule in an instance, one string per job.
std::vector<std::string> ruleArgs(const SessionResult& r, const std::string& inst, const std::string& rule) {
    std::vector<std::string> out;
    for (const auto& i : r.instances) {
        if (i.name != inst) continue;
        for (const auto& j : i.jobs) {
            if (j.rule != rule) continue;
            std::string s;
            for (const auto& a : j.run) s += (s.empty() ? "" : " ") + a.String();
            out.push_back(s);
        }
    }
    return out;
}

// A generator that provides sources, headers, incpaths and docs, and a
// library that declares the first three, as rule.cxx.library does
// (DSL-008-S43 to S45).
const char* ppRules = R"(rule gen.pp {
  job {
    outputs = ["gen/", "gen/a.cc", "gen/a.h", "a.txt"]
    run     = ["pp"]
  }
  provide sources += outputs(".cc")
  provide headers += outputs(".h")
  provide incpaths += outputs("gen/")
  provide docs += outputs(".txt")
}
rule gen.docs {
  job {
    outputs = ["a.txt"]
    run     = ["pp"]
  }
  provide docs += outputs(".txt")
}
rule cc.archive {
  param sources: list<path>
  param headers: list<path> = []
  param incpaths: list<path> = []
  job {
    inputs  = sources + headers
    outputs = ["lib.a"]
    run     = ["ar"] + sources + headers + incpaths
  }
}
)";

}  // namespace

TEST_F(RulesTest, DSL008_S24_AnAssignedUsesProvidesAreFieldsOfItsResultOnly) {
    write("api/jolt.build", R"(task api {
  msgs = use rule.pb { protos = glob("proto/*.proto") }
  use rule.pb.count
  use rule.pb.count {
    sources = msgs.sources
    headers = msgs.headers
  }
}
)");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto counts = ruleArgs(r, "api@linux-amd64-gcc", "pb.count");
    ASSERT_EQ(counts.size(), 2u);
    // Task scope doesn't change: the unassigned count receives sources [].
    EXPECT_EQ(counts[0], "\"count\"");
    EXPECT_EQ(counts[1], "\"count\" \"${path:a.pb.cc}\" \"${path:b.pb.cc}\" \"${path:a.pb.h}\" \"${path:b.pb.h}\"");
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 4u);
    ASSERT_EQ(api->jobs[3].inputs.size(), 4u);
    EXPECT_EQ(api->jobs[3].inputs[0].String(), "out:api@linux-amd64-gcc/pb#0/a.pb.cc");
    EXPECT_EQ(api->jobs[3].inputs[3].String(), "out:api@linux-amd64-gcc/pb#1/b.pb.h");
}

TEST_F(RulesTest, DSL008_S25_AnUnassignedUseProvidesIntoItsOwnFamily) {
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n  use rule.pb.count\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto counts = ruleArgs(r, "api@linux-amd64-gcc", "pb.count");
    ASSERT_EQ(counts.size(), 1u);
    // Into pb.sources and pb.headers, both declared by the count.
    EXPECT_EQ(counts[0], "\"count\" \"${path:a.pb.cc}\" \"${path:b.pb.cc}\" \"${path:a.pb.h}\" \"${path:b.pb.h}\"");
}

TEST_F(RulesTest, DSL008_S26_ProvidingIntoAnotherFamilyIsAnError) {
    std::string rule = pbRule;
    rule.replace(rule.find("provide sources"), 15, "provide cxx.sources");
    write("build/rules/pb.rules", rule);
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"build/rules/pb.rules:11:", "\"pb\"", "\"cxx.sources\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S27_ReadingAFieldTheResultDoesntHaveIsAnError) {
    write("api/jolt.build", "task api {\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n\n  use rule.cc.library { sources = msgs.srcs }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:4:", "\"srcs\"", "sources", "headers"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S28_ReadingAResultBeforeItsUseLineIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library { sources = msgs.sources }\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:2:", "\"msgs\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S29_AResultNamedLikeADependencyIsAnError) {
    write("msgs/jolt.build", "task msgs {\n  use rule.cc.tidy\n}\n");
    write("api/jolt.build", "task api {\n  requires = [msgs]\n\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    // The use line, and the requires entry (DSL-009 rule 13).
    for (const char* s : {"api/jolt.build:4:", "result \"msgs\"", "dependency \"msgs\"", "api/jolt.build:2"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
}

// A dependency whose first part is a result's symbol (DSL-008, DSL-009).
TEST_F(RulesTest, DSL008_AResultNamedLikeADependencysFirstPartIsAnError) {
    write("msgs/jolt.build", "task msgs.gen {\n  use rule.cc.tidy\n}\n");
    write("api/jolt.build", "task api {\n  requires = [msgs.gen]\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:3:", "result \"msgs\"", "dependency \"msgs.gen\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S30_TheSameRuleUsedTwiceUnassignedSeesTheFirstUsesProvides) {
    write("build/rules/step.rules", R"(rule demo.step {
  param names: list<string> = []
  job {
    outputs = ["step.txt"]
    run     = ["step"] + names
  }
  provide names += ["step"]
}
)");
    write("t/jolt.build", "task t {\n  use rule.demo.step\n  use rule.demo.step\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ruleArgs(r, "t@linux-amd64-gcc", "demo.step"), (std::vector<std::string>{"\"step\"", "\"step\" \"step\""}));
}

// The earlier spelling provides parses as provide (DSL-008), but a rules
// file of the workspace that holds it isn't in canonical format, so the
// build fails naming the file and the line (DSL-017 rule 2).
TEST_F(RulesTest, DSL017_S11_ARulesFileWithTheOldKeywordProvidesFailsTheBuildUntilItIsFormatted) {
    const std::string text = R"(rule demo.step {
  param names: list<string> = []
  job {
    outputs = ["step.txt"]
    run     = ["step"] + names
  }
  provides names += ["step"]
}
)";
    write("build/rules/step.rules", text);
    write("t/jolt.build", "task t {\n  use rule.demo.step\n  use rule.demo.step\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"build/rules/step.rules:7:", "jolt fmt"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S34_AResultNamedLikeATaskParamIsAnError) {
    write("api/jolt.build", "task api {\n  param msgs: bool = false\n\n  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:4:", "result \"msgs\"", "param \"msgs\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// The stand-in family cc plays cxx.
TEST_F(RulesTest, DSL008_S35_AResultNamedLikeTheFamilyOfAUsedRuleIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.cc.library { sources = [] }\n\n  cc = use rule.pb { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:4:", "result \"cc\"", "family \"cc\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S36_TwoResultsWithTheSameSymbolAreAnError) {
    write("api/jolt.build", "task api {\n  # two results\n  msgs = use rule.pb { protos = [\"proto/a.proto\"] }\n  msgs = use rule.pb { protos = [\"proto/b.proto\"] }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:4:", "result \"msgs\"", "api/jolt.build:3"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S37_ReadingAResultInsideItsOwnUseBlockIsAnError) {
    write("api/jolt.build", "task api {\n  # its own block\n  msgs = use rule.pb { protos = msgs.sources }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"api/jolt.build:3:", "\"msgs\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_S43_UseResultInAUseBlockAppendsTheResultsMatchingFields) {
    write("build/rules/pp.rules", ppRules);
    write("t/jolt.build", "task t {\n  pp = use rule.gen.pp\n  use rule.cc.archive {\n    use pp\n    sources += [\"main.cpp\"]\n  }\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(ruleArgs(r, "t@linux-amd64-gcc", "cc.archive"),
              (std::vector<std::string>{"\"ar\" \"${path:gen/a.cc}\" \"${path:t/main.cpp}\" \"${path:gen/a.h}\" \"${path:gen/}\""}));
    auto* t = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(t);
    ASSERT_EQ(t->jobs.size(), 2u);
    ASSERT_EQ(t->jobs[1].inputs.size(), 3u);
    EXPECT_EQ(t->jobs[1].inputs[0].String(), "out:t@linux-amd64-gcc/gen.pp#0/gen/a.cc");
    EXPECT_EQ(t->jobs[1].inputs[2].String(), "out:t@linux-amd64-gcc/gen.pp#0/gen/a.h");
}

// use <result> comes after what the block inherits, and two of them both
// contribute, in the block's order (DSL-008).
TEST_F(RulesTest, DSL008_UseResultAppendsAfterTheInheritedValueAndTwoResultsBothContribute) {
    write("build/rules/pp.rules", ppRules);
    write("t/jolt.build", "task t {\n  cc.sources = [\"x.cpp\"]\n  pp = use rule.gen.pp\n  qq = use rule.gen.pp\n"
                          "  use rule.cc.archive {\n    use qq\n    use pp\n  }\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* t = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(t);
    ASSERT_EQ(t->jobs.size(), 3u);
    std::vector<std::string> in;
    for (const auto& v : t->jobs[2].inputs) in.push_back(v.String());
    ASSERT_GE(in.size(), 3u);
    EXPECT_EQ(in[0], "path:t/x.cpp");
    EXPECT_EQ(in[1], "out:t@linux-amd64-gcc/gen.pp#1/gen/a.cc");
    EXPECT_EQ(in[2], "out:t@linux-amd64-gcc/gen.pp#0/gen/a.cc");
}

TEST_F(RulesTest, DSL008_S44_FieldsTheReceivingRuleDoesntDeclareAreSkipped) {
    write("build/rules/pp.rules", ppRules);
    write("t/jolt.build", "task t {\n  pp = use rule.gen.pp\n  use rule.cc.archive { use pp }\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto a = ruleArgs(r, "t@linux-amd64-gcc", "cc.archive");
    ASSERT_EQ(a.size(), 1u);
    EXPECT_EQ(a[0].find("a.txt"), std::string::npos) << a[0];
    EXPECT_NE(a[0].find("gen/a.h"), std::string::npos) << a[0];
}

TEST_F(RulesTest, DSL008_S45_UseResultWithNoMatchingFieldIsAnError) {
    write("build/rules/pp.rules", ppRules);
    write("t/jolt.build", "task t {\n  pp = use rule.gen.docs\n\n  use rule.cc.archive { use pp }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"t/jolt.build:4:", "\"pp\"", "rule.cc.archive", "docs"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL008_UseOfANameThatIsntAResultInAUseBlockIsAnError) {
    write("build/rules/pp.rules", ppRules);
    write("t/jolt.build", "task t {\n  use rule.cc.archive {\n    use qq\n  }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    for (const char* s : {"t/jolt.build:3:", "\"qq\""}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(RulesTest, DSL015_HostProgramsAreUsedByName) {
    JOLT_SKIP_LINUX_WORKSPACE();  // a host directory of Linux (/usr/lib/python3.12)
    write("build/rules/hosts.rules", R"(host python3 {
  switch config.os {
    case "linux" { dirs = ["/usr/lib/python3.12"] }
  }
}
rule codegen {
  param script: path
  use host.python3
  job {
    inputs  = [script]
    outputs = ["gen.h"]
    run     = ["${host.python3}", script, "${out}/gen.h"]
  }
}
)");
    write("api/gen.py", "");
    write("api/jolt.build", "task api {\n  use rule.codegen { script = \"gen.py\" }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    EXPECT_EQ(args(api->jobs[0]), "\"${host.python3}\" \"${path:api/gen.py}\" \"${out}/gen.h\"");
    EXPECT_EQ(api->jobs[0].hosts, (std::vector<std::string>{"python3"}));
}

// ruby: perl is a builtin host program of rule.autotools (AUTOTOOLS-001).
TEST_F(RulesTest, DSL015_UndefinedHostProgramIsAnError) {
    write("build/rules/ruby.rules", "rule p {\n  use host.ruby\n  job {\n    run = [\"x\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.p\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"host.ruby\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL003_EnvNamesTheVariablesPassedToJobs) {
    write("api/jolt.build", "task api {\n  cc.sources = []\n  env        = [\"CC_LAUNCHER\"]\n  use rule.cc.library\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(instance(r, "api@linux-amd64-gcc")->env, (std::vector<std::string>{"CC_LAUNCHER"}));
}

TEST_F(RulesTest, DSL015_S07_ARelativeDirectoryInADefinitionIsAnError) {
    write("build/rules/hosts.rules", R"(host python3 {
  dirs = ["lib/python3"]
}
rule codegen {
  use host.python3
  job {
    outputs = ["gen.h"]
    run     = ["${host.python3}"]
  }
}
)");
    write("api/jolt.build", "task api {\n  use rule.codegen\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/hosts.rules:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("lib/python3"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL015_TheAttributesADefinitionReadsAreTheTasksReads) {
    write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
  board     = "x"
  fpu       = "none"
}
)");
    write("build/rules/hosts.rules", R"(host python3 {
  switch config.board {
    case "x" { dirs = ["/${config.fpu}"] }
    case "y" { dirs = ["/${config.os}"] }
  }
}
rule codegen {
  use host.python3
  job {
    outputs = ["gen.h"]
    run     = ["${host.python3}"]
  }
}
)");
    write("api/jolt.build", "task api {\n  use rule.codegen\n}\n");
    SessionOptions o;
    o.cwd = ws;
    o.cache_dir = Join(Dir(ws), "cache");
    auto r = InspectTask(o, "api", InspectLevel::instance);
    ASSERT_TRUE(r.inspection) << (r.errors.empty() ? "" : r.errors[0]);
    std::set<std::string> reads;
    for (const auto& [k, v] : r.inspection->config_reads) reads.insert(k);
    // Those of the case that applies only (DSL-013).
    EXPECT_EQ(reads, (std::set<std::string>{"board", "fpu"}));
}

// DSL-008-S62: a workspace rule's param default reads deps, evaluated for
// each task instance once its dependencies are resolved: an instance that
// requires another task gets its files too, and a use block's value
// replaces the default (DSL-008 rule 37).
TEST_F(RulesTest, DSL008_S62_AWorkspaceRulesParamDefaultReadsDeps) {
    write("build/rules/bundle.rules", R"(rule pack.bundle {
  param files: list<path> = deps.assets.files
  job {
    inputs  = files
    outputs = ["bundle.tar"]
    run     = ["tar", "cf", "${out}/bundle.tar"] + files
  }
}
rule pack.assets {
  param files: list<path>
  export assets { files: list<path> = files }
}
)");
    write("icons/logo.png", "");
    write("icons/jolt.build", "task icons {\n  use rule.pack.assets { files = [\"logo.png\"] }\n}\n");
    write("logos/mark.png", "");
    write("logos/jolt.build", "task logos {\n  use rule.pack.assets { files = [\"mark.png\"] }\n}\n");
    write("pkg/jolt.build", "task pkg {\n  param more: bool = false\n  requires = [icons]\n  use rule.pack.bundle\n"
                            "  switch more {\n    case true { requires += [logos] }\n    case false {\n    }\n  }\n}\n");
    auto r = run({"pkg", "pkg:more=true"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    std::map<std::string, std::vector<std::string>> inputs;  // by instance
    for (const auto& i : r.instances) {
        if (i.task != "pkg") continue;
        ASSERT_EQ(i.jobs.size(), 1u) << i.name;
        for (const auto& in : i.jobs[0].inputs) inputs[i.name].push_back(in.text);
        EXPECT_NE(args(i.jobs[0]).find("icons/logo.png"), std::string::npos) << args(i.jobs[0]);
    }
    ASSERT_EQ(inputs.size(), 2u) << errors(r);
    EXPECT_EQ(inputs.at("pkg@linux-amd64-gcc"), (std::vector<std::string>{"icons/logo.png"}));
    EXPECT_EQ(inputs.at("pkg:more=true@linux-amd64-gcc"), (std::vector<std::string>{"icons/logo.png", "logos/mark.png"}));
    // A value in the use block: the default isn't read.
    write("pkg/jolt.build", "task pkg {\n  requires = [icons]\n  use rule.pack.bundle { files = [\"readme.txt\"] }\n}\n");
    write("pkg/readme.txt", "");
    r = run({"pkg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* pkg = instance(r, "pkg@linux-amd64-gcc");
    ASSERT_TRUE(pkg);
    ASSERT_EQ(pkg->jobs.size(), 1u);
    ASSERT_EQ(pkg->jobs[0].inputs.size(), 1u);
    EXPECT_EQ(pkg->jobs[0].inputs[0].text, "pkg/readme.txt");
}

// ---- DSL-011 rule 3: one rules directory or a list of them

namespace {

std::string listedWorkspace(const std::string& rules) {
    return "workspace {\n  default_config = linux-amd64-gcc\n  rules          = " + rules +
           "\n}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n";
}

const std::string stylecheckRule = "rule stylecheck {\n  job {\n    outputs = [\"stylecheck.txt\"]\n    run     = [\"stylecheck\"]\n  }\n}\n";

bool parsed(const SessionResult& r, const std::string& file) {
    return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const JobInfo& j) { return j.kind == "parse" && j.name == file; });
}

}  // namespace

TEST_F(RulesTest, DSL011_S08_RulesAreFoundInEachOfTheListedRulesDirectories) {
    write("jolt.workspace", listedWorkspace("[\"build/rules\", \"tools/rules\"]"));
    write("tools/rules/stylecheck.rules", stylecheckRule);
    // Only the files directly in a rules directory are read.
    write("tools/rules/old/broken.rules", "this is not a rules file\n");
    write("build/rules/old/broken.classes", "this is not a classes file\n");
    write("api/jolt.build", "task api {\n  use rule.pb { protos = glob(\"proto/*.proto\") }\n  use rule.stylecheck\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 3u);
    EXPECT_EQ(api->jobs[0].rule, "pb");
    EXPECT_EQ(api->jobs[0].file, "build/rules/pb.rules");
    EXPECT_EQ(api->jobs[2].rule, "stylecheck");
    EXPECT_EQ(api->jobs[2].file, "tools/rules/stylecheck.rules");
    EXPECT_TRUE(parsed(r, "tools/rules/stylecheck.rules"));
    EXPECT_FALSE(parsed(r, "tools/rules/old/broken.rules"));
}

TEST_F(RulesTest, DSL011_TheStringFormNamesOneRulesDirectory) {
    write("jolt.workspace", listedWorkspace("\"tools/rules\""));
    write("tools/rules/stylecheck.rules", stylecheckRule);
    write("protoc/jolt.build", "task protoc {\n}\n");
    write("api/jolt.build", "task api {\n  use rule.stylecheck\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 1u);
    EXPECT_EQ(api->jobs[0].file, "tools/rules/stylecheck.rules");
    // build/rules isn't listed: its rules aren't the workspace's.
    EXPECT_FALSE(parsed(r, "build/rules/pb.rules"));
    write("api/jolt.build", "task api {\n  use rule.pb\n}\n");
    r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("rule.pb"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL011_AnEmptyRulesListGivesTheWorkspaceNoRulesDirectory) {
    write("jolt.workspace", listedWorkspace("[]"));
    write("build/rules/broken.rules", "this is not a rules file\n");
    write("protoc/jolt.build", "task protoc {\n}\n");
    write("api/jolt.build", "task api {\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_FALSE(parsed(r, "build/rules/broken.rules"));
}

TEST_F(RulesTest, DSL011_S09_ARuleDefinedInTwoRulesDirectoriesIsAnError) {
    write("jolt.workspace", listedWorkspace("[\"build/rules\", \"tools/rules\"]"));
    write("build/rules/pb.rules", "# Protocol buffers:\n# their C++ code.\nrule pb {\n  job {\n    outputs = [\"pb.txt\"]\n    run     = [\"pb\"]\n  }\n}\n");
    write("tools/rules/more.rules", stylecheckRule + "rule pb {\n  job {\n    outputs = [\"pb.txt\"]\n    run     = [\"pb\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.stylecheck\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    std::string e = errors(r);
    EXPECT_NE(e.find("the rule \"pb\" is defined twice"), std::string::npos) << e;
    EXPECT_NE(e.find("build/rules/pb.rules line 3"), std::string::npos) << e;
    EXPECT_NE(e.find("tools/rules/more.rules line 7"), std::string::npos) << e;
}

// The same for a class, a host program, a system library and a toolchain:
// defined in two rules directories, each is an error naming it and both
// files and lines.
TEST_F(RulesTest, DSL011_AnyNameDefinedInTwoRulesDirectoriesIsAnError) {
    write("jolt.workspace", listedWorkspace("[\"build/rules\", \"tools/rules\"]"));
    write("api/jolt.build", "task api {\n}\n");
    struct Case {
        std::string file, text, message;
    };
    const std::vector<Case> cases = {
        {"x.classes", "class gen {\n  task ${name} {\n  }\n}\n", "the class \"gen\" is defined twice"},
        {"x.rules", "host fmtr\n", "the host program \"fmtr\" is defined twice"},
        {"x.rules", "syslib z { libs = [\"z\"] }\n", "the system library \"z\" is defined twice"},
        {"x.rules", "toolchain gcc99 : gcc { version = \"99\" }\n", "the toolchain \"gcc99\" is defined twice"},
    };
    for (const auto& c : cases) {
        RemoveAll(Join(ws, "tools"));
        RemoveAll(Join(ws, "build/rules/x.rules"));
        RemoveAll(Join(ws, "build/rules/x.classes"));
        write("build/rules/" + c.file, c.text);
        write("tools/rules/" + c.file, "# Again.\n" + c.text);
        auto r = run({"api"});
        EXPECT_EQ(r.exit_code, 1) << c.message;
        std::string e = errors(r);
        EXPECT_NE(e.find(c.message), std::string::npos) << e;
        EXPECT_NE(e.find("build/rules/" + c.file + " line 1"), std::string::npos) << e;
        EXPECT_NE(e.find("tools/rules/" + c.file + " line 2"), std::string::npos) << e;
    }
}

// ---- DSL-008 rule 39: a rule param's allowed values

namespace {

const char* packRule = R"(rule pack {
  param level: string in ["fast", "best"] = "fast"
  job {
    outputs = ["out.pack"]
    run     = ["pack", "--${level}"]
  }
}
)";

}  // namespace

TEST_F(RulesTest, DSL008_S63_ARuleParamsValueOutsideItsAllowedValuesIsAnErrorAtTheTasksAssignment) {
    write("build/rules/pack.rules", packRule);
    write("app/jolt.build", "task app {\n  use rule.pack\n  pack.level = \"max\"\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("app/jolt.build:3:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"app\""), std::string::npos) << e;
    EXPECT_NE(e.find("pack.level"), std::string::npos) << e;
    EXPECT_NE(e.find("\"max\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"fast\", \"best\""), std::string::npos) << e;
    EXPECT_EQ(e.find("pack.rules"), std::string::npos) << e;
    // A value in the list is fine.
    write("app/jolt.build", "task app {\n  use rule.pack\n  pack.level = \"best\"\n}\n");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
}

TEST_F(RulesTest, DSL008_S64_ABuiltinRulesParamIsCheckedAgainstItsAllowedValuesInAUseBlock) {
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library {\n    sources = [\"a.cpp\"]\n    std     = \"c++99\"\n  }\n}\n");
    write("lib/a.cpp", "");
    auto r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    const std::string e = errors(r);
    EXPECT_NE(e.find("lib/jolt.build:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
    EXPECT_NE(e.find("std (cxx.std)"), std::string::npos) << e;
    EXPECT_NE(e.find("\"c++99\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"c++26\""), std::string::npos) << e;
}

// Rule 39: in a preset, at the preset's assignment; per file, at the file
// block's; a default outside the list, at the default.
TEST_F(RulesTest, DSL008_AllowedValuesAreCheckedWhereverTheValueIsAssigned) {
    write("build/rules/pack.rules", packRule);
    write("app/jolt.build", "preset fastest {\n  pack.level = \"max\"\n}\n\ntask app {\n  use rule.pack\n  use preset.fastest\n}\n");
    auto r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("app/jolt.build:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"max\""), std::string::npos) << errors(r);

    write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\", \"b.cpp\"]\n  file \"b.cpp\" {\n    cxx.language = \"fortran\"\n  }\n}\n");
    write("lib/a.cpp", "");
    write("lib/b.cpp", "");
    r = run({"lib"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("lib/jolt.build:5:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"fortran\""), std::string::npos) << errors(r);

    write("build/rules/pack.rules", "rule pack {\n  param level: string in [\"fast\", \"best\"] = \"max\"\n  job {\n    outputs = [\"o\"]\n    run     = [\"p\"]\n  }\n}\n");
    write("app/jolt.build", "task app {\n  use rule.pack\n}\n");
    r = run({"app"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/pack.rules:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"max\""), std::string::npos) << errors(r);
}

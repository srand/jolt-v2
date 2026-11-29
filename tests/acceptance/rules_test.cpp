// End-to-end tests of rules and the jobs they declare (DSL-008), through the
// build session on real workspaces.
#include "engine/session.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <set>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const char* protobufRule = R"(rule protobuf {
  param protos: list<path>
  tool protoc = task protoc@exec
  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}", p]
    }
  }
  provides cc.sources += outputs(".pb.cc")
  provides cc.headers += outputs(".pb.h")
}
)";

// Stand-ins for builtin rules, which come with CXX-002, with params in a
// family of their own, cc, as the builtin rules' are in cxx (DSL-008).
const char* standIns = R"(rule library {
  family cc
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
rule tidy {
  family cc
  param defines: list<string> = []
  job {
    outputs = ["tidy.txt"]
    run     = ["tidy"] + defines
  }
}
)";

class RulesTest : public ::testing::Test {
protected:
    fs::path ws;

    void SetUp() override {
        ws = fs::temp_directory_path() / ("jolt-rules-" + std::to_string(::getpid()) + "-" +
                                          ::testing::UnitTest::GetInstance()->current_test_info()->name()) / "ws";
        fs::remove_all(ws.parent_path());
        fs::create_directories(ws);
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
        write("build/rules/protobuf.rules", protobufRule);
        write("build/rules/standins.rules", standIns);
        write("protoc/jolt.build", "task protoc {\n  use rule.executable\n}\n");
        write("api/proto/a.proto", "");
        write("api/proto/b.proto", "");
    }
    void TearDown() override { fs::remove_all(ws.parent_path()); }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    SessionResult run(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.run_jobs = false;
        o.cache_dir = ws.parent_path() / "cache";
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
    write("api/jolt.build", "task api {\n  use rule.protobuf { protos = glob(\"proto/*.proto\") }\n}\n");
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
    write("api/jolt.build", "task api {\n  use rule.protobuf { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    EXPECT_EQ(api->deps, (std::vector<std::string>{"protoc@linux-amd64-gcc"}));
}

TEST_F(RulesTest, DSL008_S02_ProvidedOutputsFeedTheNextRule) {
    write("api/jolt.build", "task api {\n  use rule.protobuf\n  use rule.library\n  protobuf.protos = glob(\"proto/*.proto\")\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 3u);
    const auto& lib = api->jobs[2];
    ASSERT_EQ(lib.inputs.size(), 2u);
    EXPECT_EQ(lib.inputs[0].String(), "out:api@linux-amd64-gcc/protobuf#0/a.pb.cc");
    EXPECT_EQ(lib.inputs[1].String(), "out:api@linux-amd64-gcc/protobuf#1/b.pb.cc");
}

TEST_F(RulesTest, DSL008_S03_ValuesInAUseBlockAreSeenOnlyByThatRule) {
    write("api/jolt.build",
          "task api {\n  cc.defines = [\"API\"]\n  cc.sources = []\n  use rule.library { defines += [\"EXTRA\"] }\n  use rule.tidy\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* api = instance(r, "api@linux-amd64-gcc");
    ASSERT_TRUE(api);
    ASSERT_EQ(api->jobs.size(), 2u);
    EXPECT_EQ(args(api->jobs[0]), "\"ar\" \"API\" \"EXTRA\"");
    EXPECT_EQ(args(api->jobs[1]), "\"tidy\" \"API\"");
}

TEST_F(RulesTest, DSL008_S04_AssignmentOrderDoesntMatter) {
    write("a/jolt.build", "task a {\n  cc.sources = [\"x.cpp\"]\n  use rule.library\n}\n");
    write("b/jolt.build", "task b {\n  use rule.library\n  cc.sources = [\"x.cpp\"]\n}\n");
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
    write("api/jolt.build", "task api {\n  use rule.library\n  cc.sources = []\n  sorces     = [\"x.cpp\"]\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("\"sorces\""), std::string::npos) << errors(r);
}

// A use block names the rule's params by their short names; a name the
// rule doesn't declare is an error naming it, and so is a param named by
// its task-scope address (DSL-008).
TEST_F(RulesTest, DSL008_AUseBlockNameTheRuleDoesntDeclareIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.library {\n    sources = []\n    sorces  = [\"x.cpp\"]\n  }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("declares no param \"sorces\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_AUseBlockNamingAParamByItsAddressIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.library {\n    cc.sources = []\n  }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("api/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("by their short names: sources, not cc.sources"), std::string::npos) << errors(r);
}

// A rule declares each param by a short name (DSL-008).
TEST_F(RulesTest, DSL008_AParamNameWithADotIsAnError) {
    write("build/rules/dotted.rules", "rule dotted {\n  param cc.defines: list<string> = []\n}\n");
    write("api/jolt.build", "task api {\n  use rule.tidy\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/dotted.rules:2:3: a rule declares params by short names, and \"cc.defines\" contains \".\""),
              std::string::npos)
        << errors(r);
}

// A rule reads a dotted param by its full name; an unknown dotted name is
// named whole (DSL-008).
TEST_F(RulesTest, DSL008_AnUnknownDottedNameInARuleIsNamedWhole) {
    write("build/rules/typo.rules", "rule typo {\n  param defines: list<string> = []\n  job {\n    run = [\"x\"] + cxx.defnes\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.typo\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/typo.rules:4:19: unknown name \"cxx.defnes\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S09_ToolTaskWithoutBinArtifactIsAnError) {
    write("protoc/jolt.build", "task protoc {\n  use rule.tidy\n}\n");
    write("api/jolt.build", "task api {\n  use rule.protobuf { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/protobuf.rules:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the tool \"protoc\" runs the task \"protoc\", which has no bin artifact"), std::string::npos) << errors(r);
    for (const auto& i : r.instances) EXPECT_TRUE(i.fingerprints.empty()) << i.name;  // no job ran
}

TEST_F(RulesTest, DSL008_S10_BinArtifactWithoutProgramIsAnError) {
    write("protoc/jolt.build", "task protoc {\n  export bin { files = [\"protoc.sh\"] }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.protobuf { protos = glob(\"proto/*.proto\") }\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/protobuf.rules:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the tool \"protoc\" runs the task \"protoc\", whose bin artifact has no program"), std::string::npos)
        << errors(r);
}

TEST_F(RulesTest, DSL008_RulesDeclaringOneParamWithDifferentTypesAreAnError) {
    write("build/rules/clash.rules", "rule clash {\n  family cc\n  param defines: list<path> = []\n  job {\n    run = [\"x\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  cc.sources = []\n  use rule.library\n  use rule.clash\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"library\" and \"clash\" both declare \"cc.defines\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_MissingValueForARuleParamIsAnError) {
    write("api/jolt.build", "task api {\n  use rule.library\n}\n");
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

const char* ppRule = R"(rule pp.gen {
  family demo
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

TEST_F(RulesTest, DSL008_S17_AFamilyLineOverridesTheFamilyFromTheRulesName) {
    write("build/rules/demo.rules", ppRule);
    write("t/jolt.build", "task t {\n  use rule.pp.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto* t = instance(r, "t@linux-amd64-gcc");
    ASSERT_TRUE(t);
    ASSERT_EQ(t->jobs.size(), 1u);
    EXPECT_EQ(t->jobs[0].rule, "pp.gen");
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

// A workspace rule with exactly a builtin rule's name gets the error of
// DSL-011 instead (DSL-008).
TEST_F(RulesTest, DSL008_AWorkspaceRuleWithABuiltinRulesNameIsDefinedTwice) {
    write("build/rules/x.rules", "rule cxx.library {\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.tidy\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("the rule \"cxx.library\" is defined twice"), std::string::npos) << errors(r);
    EXPECT_EQ(errors(r).find("family"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL008_S19_AValueAddressedByTheRulesNameInsteadOfItsFamilyIsUndeclared) {
    write("build/rules/demo.rules", ppRule);
    write("t/jolt.build", "task t {\n  use rule.pp.gen\n  pp.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("t/jolt.build:3:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("declares \"pp.n\""), std::string::npos) << errors(r);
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

TEST_F(RulesTest, DSL008_S32_AFamilyLineNamingABuiltinFamilyIsAnError) {
    write("build/rules/demo.rules", demoRule);
    write("build/rules/x.rules", "rule gen.mine {\n  family cmake\n  job {\n    outputs = [\"m\"]\n    run     = [\"m\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.demo.gen\n  demo.n = \"x\"\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/x.rules:2:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("the rule \"gen.mine\" is in the family \"cmake\" of Jolt's builtin rules"), std::string::npos) << errors(r);
    for (const auto& i : r.instances) EXPECT_TRUE(i.fingerprints.empty()) << i.name;  // no job ran
}

TEST_F(RulesTest, DSL008_AFamilyLineInASwitchIsAnError) {
    write("build/rules/x.rules", "rule gen.mine {\n  switch config.os {\n    case \"linux\" {\n      family demo\n    }\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.tidy\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("build/rules/x.rules:4:"), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("is at the top of its body"), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL015_HostProgramsAreUsedByName) {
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

TEST_F(RulesTest, DSL015_UndefinedHostProgramIsAnError) {
    write("build/rules/perl.rules", "rule p {\n  use host.perl\n  job {\n    run = [\"x\"]\n  }\n}\n");
    write("api/jolt.build", "task api {\n  use rule.p\n}\n");
    auto r = run({"api"});
    EXPECT_EQ(r.exit_code, 1);
    EXPECT_NE(errors(r).find("\"host.perl\""), std::string::npos) << errors(r);
}

TEST_F(RulesTest, DSL003_EnvNamesTheVariablesPassedToJobs) {
    write("api/jolt.build", "task api {\n  cc.sources = []\n  env        = [\"CC_LAUNCHER\"]\n  use rule.library\n}\n");
    auto r = run({"api"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(instance(r, "api@linux-amd64-gcc")->env, (std::vector<std::string>{"CC_LAUNCHER"}));
}

TEST_F(RulesTest, DSL015_S11_ARelativeDirectoryInADefinitionIsAnError) {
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
    o.cache_dir = ws.parent_path() / "cache";
    auto r = InspectTask(o, "api", InspectLevel::instance);
    ASSERT_TRUE(r.inspection) << (r.errors.empty() ? "" : r.errors[0]);
    std::set<std::string> reads;
    for (const auto& [k, v] : r.inspection->config_reads) reads.insert(k);
    // Those of the case that applies only (DSL-013).
    EXPECT_EQ(reads, (std::set<std::string>{"board", "fpu"}));
}

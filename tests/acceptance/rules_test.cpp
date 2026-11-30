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
    write("api/jolt.build", "task api {\n  use rule.protobuf\n  use rule.cc.library\n  protobuf.protos = glob(\"proto/*.proto\")\n}\n");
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

const char* ppRule = R"(rule pp.gen {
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
    write("t/jolt.build", "task t {\n  use rule.pp.gen\n  demo.n = \"x\"\n}\n");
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
  use rule.protobuf { protos = glob("proto/*.proto") }
  use rule.cc.library {
    inherit [defines]
    sources += []
  }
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
    write("api/jolt.build", "task api {\n  cc.sources = []\n  env        = [\"CC_LAUNCHER\"]\n  use rule.cc.library\n}\n");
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

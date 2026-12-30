// Shell completion of build requests (CLI-001), through jolt's hidden
// __complete command, as the scripts of jolt completion <shell> run it.
#include "cli/complete.hpp"
#include "cli/main.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/workspace.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace jolt::testing;

namespace {

// cobra's directives (ADR-0011).
constexpr int NoSpace = 1 << 1;
constexpr int NoFileComp = 1 << 2;
constexpr int KeepOrder = 1 << 5;

// The rules of the Background's tasks: jobs with the outputs src/a.o,
// src/b.o and liblib.a (S13), and jobs with src/a.o, src/cli/main.o and
// liblib.a (S22). Their commands never run.
const char* rules = R"(host sh

# Extra C++ checks.
rule cxx_extra {
  use host.sh
  job {
    outputs = ["extra"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
}

rule objs {
  use host.sh
  job {
    outputs = ["src/a.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["src/b.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["liblib.a"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
}

rule levels {
  use host.sh
  job {
    outputs = ["src/a.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["src/cli/main.o"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
  job {
    outputs = ["liblib.a"]
    run     = ["${host.sh}", "-c", "exit 1"]
  }
}
)";

// lib of the Background, with the rule that declares its jobs. Its name has
// a default where the scenario's task instance must exist (rule 10).
std::string libBuild(const std::string& nameDefault = "", const std::string& rule = "objs") {
    return "# The library.\ntask lib {\n  # Build with assertions.\n  param debug: bool = false\n  param opt: int in [0, 1, 2, 3] = 0\n  param name: string" +
           nameDefault + "\n  use rule." + rule + "\n}\n\npreset cxx_warnings {\n  cxx.optimize = speed\n}\n";
}

class CompleteTest : public ::testing::Test {
protected:
    std::string base, ws, cacheHome;

    // The Background of CLI-001.feature.
    void SetUp() override {
        base = Join(TempDir(), "jolt-complete-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cacheHome = Join(base, "xdg-cache");
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
  include        = ["third_party/gopp"]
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
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)");
        write("rules/c.rules", rules);
        write("lib/jolt.build", libBuild());
        write("net/jolt.build", "task libnet {\n}\n\nabstract task lib.base {\n}\n");
        write("app/jolt.build", "# The application\ntask app {\n}\n");
        write("third_party/gopp/jolt.workspace", R"(workspace {
  default_config = linux-arm64-gcc
}

config linux-arm64-gcc {
  os        = "linux"
  arch      = "arm64"
  toolchain = "gcc"
}
)");
        write("third_party/gopp/jolt.build", "task gopp.grpc {\n}\n");
    }
    void TearDown() override { RemoveAll(base); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), rel.ends_with("jolt.workspace") ? jolt::testing::OfThisMachine(text) : text); }

    struct Result {
        std::vector<std::string> candidates;  // without descriptions
        std::map<std::string, std::string> descriptions;
        int directive = -1;
        std::string out;
    };

    // jolt __complete <args>, as the shell scripts run it, in dir (the
    // workspace by default), with the local cache under base.
    Result complete(std::vector<std::string> args, const std::string& dir = {}) {
#if defined(_WIN32)
        const char* cacheVar = "LOCALAPPDATA";
#elif defined(__APPLE__)
        const char* cacheVar = "HOME";  // its Library/Caches/jolt
#else
        const char* cacheVar = "XDG_CACHE_HOME";
#endif
        auto [saved, had] = gopp::os::LookupEnv(cacheVar);
        gopp::os::Setenv(cacheVar, cacheHome);
        args.insert(args.begin(), "__complete");
        gopp::bytes::Buffer out, err;
        jolt::cli::Main(std::move(args), dir.empty() ? ws : dir, out, err);
        if (had) gopp::os::Setenv(cacheVar, saved);
        else gopp::os::Unsetenv(cacheVar);
        Result r;
        r.out = out.String().str();
        std::size_t at = 0;
        while (at < r.out.size()) {
            std::size_t nl = r.out.find('\n', at);
            if (nl == std::string::npos) nl = r.out.size();
            std::string line = r.out.substr(at, nl - at);
            at = nl + 1;
            if (line.starts_with(":")) {
                r.directive = std::stoi(line.substr(1));
                continue;
            }
            std::string desc;
            if (auto tab = line.find('\t'); tab != std::string::npos) {
                desc = line.substr(tab + 1);
                line = line.substr(0, tab);
            }
            r.candidates.push_back(line);
            r.descriptions[line] = desc;
        }
        return r;
    }
    static std::vector<std::string> sorted(std::vector<std::string> v) {
        std::sort(v.begin(), v.end());
        return v;
    }
    static bool has(int directive, int bit) { return (directive & bit) != 0; }
};

using V = std::vector<std::string>;

}  // namespace

TEST_F(CompleteTest, CLI001_S01_TaskNamesStartingWithTheWord) {
    auto r = complete({"build", "li"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib", "libnet"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
}

TEST_F(CompleteTest, CLI001_S02_IncludedWorkspacesTasksAndNoAbstractTask) {
    auto r = complete({"build", ""});
    EXPECT_EQ(sorted(r.candidates), (V{"app", "gopp.grpc", "lib", "libnet"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S03_CleanAndInspectCompleteRequests) {
    for (V command : {V{"clean"}, V{"generate", "compdb"}, V{"inspect"}}) {
        command.push_back("ap");
        auto r = complete(command);
        EXPECT_EQ(r.candidates, (V{"app"})) << command[0] << ": " << r.out;
    }
}

TEST_F(CompleteTest, CLI001_S04_ATaskNameGetsNoSpace) {
    auto r = complete({"build", "app"});
    EXPECT_EQ(r.candidates, (V{"app"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
}

TEST_F(CompleteTest, CLI001_S05_ParameterNamesAfterTheTasksColon) {
    auto r = complete({"build", "lib:"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:debug=", "lib:name=", "lib:opt="})) << r.out;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
}

TEST_F(CompleteTest, CLI001_S06_ABoundParameterIsNotOfferedAgain) {
    auto r = complete({"build", "lib:debug=true,"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:debug=true,name=", "lib:debug=true,opt="})) << r.out;
    // Rule 6's example: the bindings typed are kept in front.
    r = complete({"build", "lib:debug=true,o"});
    EXPECT_EQ(r.candidates, (V{"lib:debug=true,opt="})) << r.out;
}

TEST_F(CompleteTest, CLI001_S07_AllowedValuesInTheirOrder) {
    auto r = complete({"build", "lib:opt="});
    EXPECT_EQ(r.candidates, (V{"lib:opt=0", "lib:opt=1", "lib:opt=2", "lib:opt=3"})) << r.out;
    EXPECT_TRUE(has(r.directive, KeepOrder)) << r.out;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
}

TEST_F(CompleteTest, CLI001_S08_ABoolParametersValues) {
    auto r = complete({"build", "lib:debug="});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:debug=false", "lib:debug=true"})) << r.out;
    r = complete({"build", "lib:debug=t"});
    EXPECT_EQ(r.candidates, (V{"lib:debug=true"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S09_AParameterWithoutAllowedValuesOffersNothingNotFileNames) {
    write("notes.txt", "");
    write("README.md", "");
    auto r = complete({"build", "lib:name="});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
}

TEST_F(CompleteTest, CLI001_S10_AnAllowedValueThatNeedsQuotesIsOfferedQuoted) {
    write("test/jolt.build", "task test {\n  param filter: string in [\"A*:B*\", \"all\", \"it's\", \"a b\"] = \"all\"\n}\n");
    auto r = complete({"build", "test:filter="});
    EXPECT_EQ(r.candidates, (V{"test:filter='A*:B*'", "test:filter=all", "test:filter=\"it's\"", "test:filter='a b'"})) << r.out;
    // A quoted value typed in part, and in full before the next binding.
    r = complete({"build", "test:filter='A"});
    EXPECT_EQ(r.candidates, (V{"test:filter='A*:B*'"})) << r.out;
    r = complete({"build", "test:filter='A*:B*'@"});
    EXPECT_EQ(sorted(r.candidates), (V{"test:filter='A*:B*'@host", "test:filter='A*:B*'@linux-amd64-gcc", "test:filter='A*:B*'@windows-amd64-gcc"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S11_ConfigurationsAfterTheAt) {
    auto r = complete({"build", "lib:debug=true@"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:debug=true@host", "lib:debug=true@linux-amd64-gcc", "lib:debug=true@windows-amd64-gcc"})) << r.out;
    for (const auto& c : r.candidates) EXPECT_FALSE(c.ends_with(".exec")) << c;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
    // Directly after the task name too, and by the typed text.
    r = complete({"build", "lib@w"});
    EXPECT_EQ(r.candidates, (V{"lib@windows-amd64-gcc"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S12_TheValueOfMinusDCompletesNoConfiguration) {
    auto r = complete({"build", "-d", "li"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:", "libnet:"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
    r = complete({"build", "-d", "lib:o"});
    EXPECT_EQ(r.candidates, (V{"lib:opt="})) << r.out;
    r = complete({"build", "-d", "lib:debug=true@"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    // --default, and -d of jolt clean and jolt inspect.
    r = complete({"build", "--default", "lib:debug="});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:debug=false", "lib:debug=true"})) << r.out;
    for (V command : {V{"clean"}, V{"generate", "compdb"}, V{"inspect"}}) {
        command.insert(command.end(), {"-d", "ap"});
        r = complete(command);
        EXPECT_EQ(r.candidates, (V{"app:"})) << command[0] << ": " << r.out;
    }
    // No job after the value's bindings.
    write("lib/jolt.build", libBuild(" = \"x\""));
    r = complete({"build", "-d", "lib:src/"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
}

TEST_F(CompleteTest, CLI001_S13_JobsAfterTheConfigurationsColon) {
    write("lib/jolt.build", libBuild(" = \"x\""));
    auto r = complete({"build", "lib@linux-amd64-gcc:src/"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib@linux-amd64-gcc:src/a.o", "lib@linux-amd64-gcc:src/b.o"})) << r.out;
    // After a second colon too.
    r = complete({"build", "lib:debug=true:lib"});
    EXPECT_EQ(r.candidates, (V{"lib:debug=true:liblib.a"})) << r.out;
    r = complete({"build", "lib:debug=true@windows-amd64-gcc:li"});
    EXPECT_EQ(r.candidates, (V{"lib:debug=true@windows-amd64-gcc:liblib.a"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S14_AJobsWholeOutputGetsASpace) {
    write("lib/jolt.build", libBuild(" = \"x\""));
    auto r = complete({"build", "lib@linux-amd64-gcc:liblib"});
    EXPECT_EQ(r.candidates, (V{"lib@linux-amd64-gcc:liblib.a"})) << r.out;
    EXPECT_FALSE(has(r.directive, NoSpace)) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
}

TEST_F(CompleteTest, CLI001_S15_AfterTheTasksFirstColonOutputsWhenNoParameterMatches) {
    write("lib/jolt.build", libBuild(" = \"x\""));
    auto r = complete({"build", "lib:d"});
    EXPECT_EQ(r.candidates, (V{"lib:debug="})) << r.out;
    r = complete({"build", "lib:src/"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:src/a.o", "lib:src/b.o"})) << r.out;
}

TEST_F(CompleteTest, CLI001_S16_OnlyJoltBuildCompletesJobs) {
    write("lib/jolt.build", libBuild(" = \"x\""));
    for (V command : {V{"inspect"}, V{"clean"}, V{"generate", "compdb"}}) {
        command.push_back("lib@linux-amd64-gcc:src/");
        auto r = complete(command);
        EXPECT_TRUE(r.candidates.empty()) << command[0] << ": " << r.out;
        EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    }
}

TEST_F(CompleteTest, CLI001_S17_NoJobsWhileAParameterWithoutADefaultIsUnbound) {
    write("fw/jolt.build", "task fw {\n  param board: string\n  use rule.objs\n}\n");
    auto r = complete({"build", "fw@linux-amd64-gcc:"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    // Bound in the request, or by -d, it has jobs.
    r = complete({"build", "fw:board=x@linux-amd64-gcc:li"});
    EXPECT_EQ(r.candidates, (V{"fw:board=x@linux-amd64-gcc:liblib.a"})) << r.out;
    r = complete({"build", "-d", "fw:board=x", "fw@linux-amd64-gcc:li"});
    EXPECT_EQ(r.candidates, (V{"fw@linux-amd64-gcc:liblib.a"})) << r.out;
    // The Background's lib, whose name has no default, has none either.
    write("lib/jolt.build", libBuild());
    r = complete({"build", "lib@linux-amd64-gcc:"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
}

TEST_F(CompleteTest, CLI001_S18_JoltInspectAlsoCompletesDefinitions) {
    auto r = complete({"inspect", "rule.cxx_"});
    EXPECT_NE(std::find(r.candidates.begin(), r.candidates.end(), "rule.cxx_extra"), r.candidates.end()) << r.out;
    for (const auto& c : r.candidates) EXPECT_TRUE(c.starts_with("rule.cxx_")) << c;
    EXPECT_EQ(r.descriptions["rule.cxx_extra"], "Extra C++ checks.") << r.out;
    r = complete({"inspect", "preset."});
    EXPECT_NE(std::find(r.candidates.begin(), r.candidates.end(), "preset.cxx_warnings"), r.candidates.end()) << r.out;
    // Each name once; builtin ones too.
    EXPECT_EQ(std::count(r.candidates.begin(), r.candidates.end(), "preset.cxx_warnings"), 1) << r.out;
    r = complete({"inspect", "host.s"});
    EXPECT_NE(std::find(r.candidates.begin(), r.candidates.end(), "host.sh"), r.candidates.end()) << r.out;
    // jolt build doesn't.
    r = complete({"build", "rule."});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
}

TEST_F(CompleteTest, CLI001_S19_Descriptions) {
    auto r = complete({"build", "ap"});
    EXPECT_EQ(r.descriptions["app"], "The application") << r.out;
    r = complete({"build", "lib:"});
    EXPECT_EQ(r.descriptions["lib:debug="], "bool = false  Build with assertions.") << r.out;
    EXPECT_EQ(r.descriptions["lib:opt="], "int = 0") << r.out;
    EXPECT_EQ(r.descriptions["lib:name="], "string") << r.out;
    r = complete({"build", "lib@"});
    EXPECT_EQ(r.descriptions["lib@linux-amd64-gcc"], jolt::testing::OnMacOS ? "macos arm64 gcc" : "linux amd64 gcc") << r.out;
    EXPECT_EQ(r.descriptions["lib@windows-amd64-gcc"], "windows amd64 gcc") << r.out;
    // __completeNoDesc, which --no-descriptions scripts run, has none.
    gopp::bytes::Buffer out, err;
    jolt::cli::Main({"__completeNoDesc", "build", "ap"}, ws, out, err);
    EXPECT_EQ(out.String().str().find('\t'), std::string::npos) << out.String().str();
}

TEST_F(CompleteTest, CLI001_S20_ARecipeWithASyntaxErrorOffersNothingAndPrintsNothing) {
    write("lib/jolt.build", "task lib {\n  param debug: bool = false\n  param = = =\n}\n");
    gopp::bytes::Buffer out, err;
    jolt::cli::Main({"__complete", "build", "li"}, ws, out, err);
    EXPECT_EQ(out.String().str(), ":4\n");  // no candidate, no file completion
    // Only cobra's note of the directive, which the scripts discard.
    EXPECT_EQ(err.String().str().find("lib/jolt.build"), std::string::npos) << err.String().str();
}

TEST_F(CompleteTest, CLI001_NothingToOfferIsNoFileCompletion) {
    // Outside a workspace; a task, parameter or configuration that doesn't
    // exist; a value outside the allowed values (rule 14).
    auto r = complete({"build", "li"}, base);
    EXPECT_TRUE(r.candidates.empty()) << r.out;
    EXPECT_EQ(r.directive, NoFileComp) << r.out;
    for (const char* word : {"nosuch:", "lib:nosuch=", "lib@nosuch:", "lib:opt=7,", "lib:opt=7@", "lib:debug=maybe:"}) {
        r = complete({"build", word});
        EXPECT_TRUE(r.candidates.empty()) << word << ": " << r.out;
        EXPECT_TRUE(has(r.directive, NoFileComp)) << word << ": " << r.out;
    }
}

TEST_F(CompleteTest, CLI001_JoltInspectTakesOneRequest) {
    auto r = complete({"inspect", "app", "a"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
}

TEST_F(CompleteTest, CLI001_S21_CompletingJobsRunsNothingAndChangesNothing) {
    JOLT_SKIP_LINUX_WORKSPACE();
    write("lib/jolt.build", libBuild(" = \"x\""));
    auto listing = [&](const std::string& dir) {
        std::vector<std::string> out;
        if (!Exists(dir)) return out;
        for (const auto& f : WalkTree(dir)) {
            // Each file with its contents, so that a changed one counts.
            const std::string p = Join(dir, f);
            out.push_back(LstatIsRegular(p) ? f + "=" + ReadFile(p) : f);
        }
        return out;
    };
    const std::string cache = Join(cacheHome, jolt::testing::OnMacOS ? "Library/Caches/jolt" : "jolt");
    // The local cache as an earlier command leaves it, with no artifact of
    // the instance.
    complete({"build", "lib@linux-amd64-gcc:"});
    ASSERT_TRUE(Exists(cache));
    auto beforeJolt = listing(Join(ws, ".jolt"));
    auto beforeCache = listing(cache);
    auto r = complete({"build", "lib@linux-amd64-gcc:src/"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib@linux-amd64-gcc:src/a.o", "lib@linux-amd64-gcc:src/b.o"})) << r.out;
    EXPECT_EQ(listing(Join(ws, ".jolt")), beforeJolt);
    EXPECT_EQ(listing(cache), beforeCache);
    // No job ran: its command would have failed the build, and no
    // artifact of the instance is in .jolt/out.
    EXPECT_FALSE(Exists(Join(ws, ".jolt", "out")));
}

TEST_F(CompleteTest, CLI001_S22_OutputsOneDirectoryLevelAtATime) {
    write("lib/jolt.build", libBuild(" = \"x\"", "levels"));
    auto r = complete({"build", "lib@linux-amd64-gcc:"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib@linux-amd64-gcc:liblib.a", "lib@linux-amd64-gcc:src/"})) << r.out;
    r = complete({"build", "lib@linux-amd64-gcc:src/"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib@linux-amd64-gcc:src/a.o", "lib@linux-amd64-gcc:src/cli/"})) << r.out;
    r = complete({"build", "lib@linux-amd64-gcc:src/c"});
    EXPECT_EQ(r.candidates, (V{"lib@linux-amd64-gcc:src/cli/"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoSpace)) << r.out;
    r = complete({"build", "lib@linux-amd64-gcc:src/cli/"});
    EXPECT_EQ(r.candidates, (V{"lib@linux-amd64-gcc:src/cli/main.o"})) << r.out;
    EXPECT_FALSE(has(r.directive, NoSpace)) << r.out;
}

TEST(CompleteBash, CLI001_TheBashScriptJoinsWordsAtTheAtAndCutsAtEveryWordBreak) {
    gopp::bytes::Buffer out, err;
    jolt::cli::Main({"completion", "bash"}, TempDir(), out, err);
    std::string script = out.String().str();
    EXPECT_NE(script.find("_init_completion -n =:@ || return"), std::string::npos);
    EXPECT_EQ(script.find("_init_completion -n =: ||"), std::string::npos);
    EXPECT_NE(script.find("__jolt_handle_wordbreaks \"$cur\"\n"), std::string::npos);
    EXPECT_NE(script.find("[[ ${compline%%$tab*} == \"$cur\"* ||"), std::string::npos);
    EXPECT_EQ(script.find("__jolt_handle_special_char \"$cur\""), std::string::npos);
}

TEST_F(CompleteTest, ENGINE015_EmailWhenCompletesItsValues) {
    // jolt build --email-when <TAB> (ENGINE-015 rule 4).
    for (std::vector<std::string> args : {std::vector<std::string>{"build", "--email-when", ""}, {"build", "--email-when="}}) {
        auto r = complete(args);
        EXPECT_EQ(r.candidates, (std::vector<std::string>{"always", "failure", "never"})) << r.out;
        EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    }
}

TEST_F(CompleteTest, CLI002_S07_TabCompletesGeneratorsAndThenCompdbsBuildRequests) {
    // The generators of this build, with their descriptions; never file
    // names.
    write("compdb.txt", "");
    auto r = complete({"generate", ""});
    EXPECT_EQ(r.candidates, (V{"compdb", "helm.lock", "maven.lock", "nuget.lock"})) << r.out;
    EXPECT_FALSE(r.descriptions["helm.lock"].empty()) << r.out;
    EXPECT_FALSE(r.descriptions["maven.lock"].empty()) << r.out;
    EXPECT_FALSE(r.descriptions["nuget.lock"].empty()) << r.out;
    EXPECT_FALSE(r.descriptions["compdb"].empty()) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    r = complete({"generate", "co"});
    EXPECT_EQ(r.candidates, (V{"compdb"})) << r.out;
    // After jolt generate compdb, build requests as CLI-001 gives them.
    r = complete({"generate", "compdb", "ap"});
    EXPECT_EQ(r.candidates, (V{"app"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    // jolt compdb is no command: nothing completes after it.
    r = complete({"compdb", "ap"});
    EXPECT_TRUE(r.candidates.empty()) << r.out;
}

// jolt monitor's requests complete as jolt build's, the value of -d too
// (ENGINE-017 rule 11, CLI-001 rule 2).
TEST_F(CompleteTest, ENGINE017_Rule11_MonitorCompletesRequestsAsJoltBuild) {
    write("lib/jolt.build", libBuild(" = \"x\""));
    auto r = complete({"monitor", "li"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib", "libnet"})) << r.out;
    EXPECT_TRUE(has(r.directive, NoFileComp)) << r.out;
    r = complete({"monitor", "lib:o"});
    EXPECT_EQ(r.candidates, (V{"lib:opt="})) << r.out;
    r = complete({"monitor", "lib@linux-amd64-gcc:src/"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib@linux-amd64-gcc:src/a.o", "lib@linux-amd64-gcc:src/b.o"})) << r.out;
    r = complete({"monitor", "-d", "li"});
    EXPECT_EQ(sorted(r.candidates), (V{"lib:", "libnet:"})) << r.out;
}

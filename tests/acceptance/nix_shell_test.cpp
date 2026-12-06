// End-to-end tests of the Nix shell jolt.workspace names (DIST-005,
// DSL-011): the client dumps it with nix-shell --pure, keeps the dump under
// the shell's derivation path, and resolves host programs through its
// variables whether or not it runs in a Nix shell itself. The fake
// nix-instantiate and nix-shell of the test program play Nix
// (tests/sandbox/helper.hpp), except in the integration test at the end,
// which uses the machine's Nix.
#include "engine/session.hpp"
#include "ident/nix.hpp"
#include "ident/run.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/record.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <regex>
#include <sstream>


using namespace jolt::engine;
using namespace jolt::testing;

namespace {

using Env = std::vector<std::pair<std::string, std::string>>;

// jtprog, the test program as a host program, writes the path it was
// resolved to.
const char* whichRules = R"(host jtprog

rule which {
  use host.jtprog
  job {
    outputs = ["which.txt"]
    run     = ["${host.jtprog}", "__jolt-test", "write", "${out}/which.txt", "${host.jtprog}"]
  }
  export out { files = outputs(".txt") }
}
)";

class NixShellTest : public ::testing::Test {
protected:
    std::string base, ws, fake;
    std::string printed;

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "nixshell-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        MkdirAll(ws);
        // The fake nix-instantiate and nix-shell, and a nix-store: the
        // machine's, or the fake one, which a shell whose variables name no
        // store path never runs.
        fake = jolt::testing::FakeNixPrograms(Join(base, "fake-nix"));
        auto real = jolt::testing::OnPath("nix-store");
        Symlink(real ? *real : jolt::testing::HelperProgram(), Join(fake, "nix-store"));
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    static std::string readFile(const std::string& p) {
        return ReadFile(p);
    }
    // jolt.workspace, with nixLine in its workspace block, as its fourth
    // line if it has one.
    void workspace(const std::string& nixLine) {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"build/rules\"\n" + nixLine +
                                    "}\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
    }
    // A client environment: this process's, with IN_NIX_SHELL as given
    // (unset if empty) and PATH as given.
    static Env client(const std::string& inNixShell, const std::string& path) {
        Env env;
        for (const auto& [k, v] : jolt::ident::ProcessEnvironment()) {
            if (k != "IN_NIX_SHELL" && k != "PATH") env.emplace_back(k, v);
        }
        if (!inNixShell.empty()) env.emplace_back("IN_NIX_SHELL", inNixShell);
        env.emplace_back("PATH", path);
        return env;
    }
    int verbosity = 0;
    std::function<void(const BuildStatus&)> status;  // the status line's, if set (ENGINE-006)
    SessionResult run(const std::vector<std::string>& requests, const Env& env, const std::string& cache) {
        printed.clear();
        SessionOptions o;
        o.verbosity = verbosity;
        o.status = status;
        o.cwd = ws;
        o.requests = requests;
        o.cache_dir = cache;
        o.run_jobs = true;
        o.print = [this](const std::string& s) { printed += s; };
        o.environment = env;
        // This process is the client: its PATH is the environment's, as a
        // client without a Nix environment resolves through its own PATH.
        std::string saved = processPath();
        for (const auto& [k, v] : env) {
            if (k == "PATH") gopp::os::Setenv("PATH", v);
        }
        auto r = RunSession(o);
        gopp::os::Setenv("PATH", saved);
        return r;
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static std::vector<std::string> fingerprints(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.insert(out.end(), i.fingerprints.begin(), i.fingerprints.end());
        return out;
    }
    std::vector<std::string> calls() const { return jolt::testing::FakeNixCalls(Join(ws, "shell.nix")); }
    static std::string processPath() { return std::string(gopp::os::Getenv("PATH").view()); }
    // dir/jtprog: the test program, with extra appended so that its
    // contents, and so its hash, differ from another copy's.
    static void jtprog(const std::string& dir, const std::string& extra) {
        MkdirAll(dir);
        CopyFile(jolt::testing::HelperProgram(), Join(dir, "jtprog"));
        AppendFile(Join(dir, "jtprog"), extra);
        Chmod(Join(dir, "jtprog"), 0700);
    }
};

}  // namespace

TEST_F(NixShellTest, DIST005_S15_TheEnvironmentComesFromTheNamedShellEvenOutsideANixShell) {
    // The shell provides jtprog from shell/bin; the plain terminal's PATH
    // has another jtprog, from plain/bin.
    jtprog(Join(base, "shell/bin"), "shell");
    jtprog(Join(base, "plain/bin"), "plain");
    write("shell.nix", "PATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    // A plain terminal, without IN_NIX_SHELL.
    auto plain = run({"t"}, client("", fake + ":" + Join(base, "plain/bin") + ":" + processPath()), Join(base, "plain-cache"));
    ASSERT_EQ(plain.exit_code, 0) << errors(plain) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/out/which.txt")), Join(base, "shell/bin/jtprog") + "\n");
    // The same build inside "nix-shell shell.nix", whose PATH finds the
    // shell's jtprog: the same fingerprints.
    auto inside = run({"t"}, client("impure", fake + ":" + Join(base, "shell/bin") + ":" + processPath()), Join(base, "inside-cache"));
    ASSERT_EQ(inside.exit_code, 0) << errors(inside) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/out/which.txt")), Join(base, "shell/bin/jtprog") + "\n");
    EXPECT_FALSE(fingerprints(plain).empty());
    EXPECT_EQ(fingerprints(plain), fingerprints(inside));
    // Without the setting the plain terminal's own jtprog runs, with
    // another fingerprint: the environment comes from the setting alone.
    workspace("");
    auto without = run({"t"}, client("", fake + ":" + Join(base, "plain/bin") + ":" + processPath()), Join(base, "without-cache"));
    ASSERT_EQ(without.exit_code, 0) << errors(without) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/out/which.txt")), Join(base, "plain/bin/jtprog") + "\n");
    EXPECT_NE(fingerprints(without), fingerprints(plain));
}

TEST_F(NixShellTest, DIST005_WithoutTheSettingThereIsNoNixEnvironmentEvenInANixShell) {
    jtprog(Join(base, "plain/bin"), "plain");
    write("shell.nix", "PATH=/nonexistent\n");
    workspace("");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    auto r = run({"t"}, client("impure", fake + ":" + Join(base, "plain/bin") + ":" + processPath()), Join(base, "cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/out/which.txt")), Join(base, "plain/bin/jtprog") + "\n");
    EXPECT_TRUE(calls().empty()) << "no Nix program ran";
}

TEST_F(NixShellTest, DIST005_S16_TheDumpedEnvironmentIsReusedWhileTheShellsDerivationIsTheSame) {
    jtprog(Join(base, "shell/bin"), "shell");
    write("shell.nix", "import pkgs.nix\nPATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    write("pkgs.nix", "VERSION=1\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    // The fake nix-instantiate writes its derivation file there, so that it
    // exists as a real one does in /nix/store.
    MkdirAll(Join(base, "store"));
    Env env = client("", fake + ":" + processPath());
    env.emplace_back("JOLT_FAKE_NIX_STORE", Join(base, "store"));
    auto first = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(calls(), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
    // Again, with shell.nix and what it imports unchanged: on Linux,
    // neither nix-instantiate nor nix-shell runs, if the client can record
    // what nix-instantiate reads here; otherwise nix-instantiate only.
    auto again = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    const bool recorded = jolt::sandbox::RunRecording(jolt::testing::HelperProgram(), {jolt::testing::helperArg, "exit", "", "", "0"}, "/",
                                                      {{"PATH", processPath()}}, [](const auto&) {})
                              .recorded;
    std::vector<std::string> expected = {"nix-instantiate", "nix-shell"};
    if (!recorded) expected.push_back("nix-instantiate");
    EXPECT_EQ(calls(), expected);
    EXPECT_EQ(fingerprints(again), fingerprints(first));
    // After an edit of a file shell.nix imports, nix-instantiate and
    // nix-shell run again.
    write("pkgs.nix", "VERSION=22\n");
    auto edited = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(edited.exit_code, 0) << errors(edited) << printed;
    expected.push_back("nix-instantiate");
    expected.push_back("nix-shell");
    EXPECT_EQ(calls(), expected);
}

TEST_F(NixShellTest, DIST005_S17_ANixShellThatCantBeBuiltFailsTheBuildBeforeItStarts) {
    write("shell.nix", "fail undefined variable 'nonexistent-package' at shell.nix:1:40\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    auto r = run({"t"}, client("", fake + ":" + processPath()), Join(base, "cache"));
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("\"shell.nix\""), std::string::npos) << e;
    EXPECT_NE(e.find("nix-shell exited with status 1: error: undefined variable 'nonexistent-package' at shell.nix:1:40"), std::string::npos) << e;
    EXPECT_EQ(e.find("second line"), std::string::npos) << e;
    // No job ran: only nix.prepare's line is printed, as failed
    // (ENGINE-006 rule 23).
    EXPECT_EQ(printed.find("succeeded"), std::string::npos) << printed;
    EXPECT_TRUE(printed.starts_with("failed nix.prepare shell.nix (")) << printed;
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/t")));
}

TEST_F(NixShellTest, DIST005_AFailingNixShellHidesWhatTheRecipesDiscoveryFound) {
    // The shell is discovered while the recipes are, but its error is the
    // only one, as if the build had stopped before discovering them: not
    // the syntax error of a recipe, nor a job's line at the verbose level.
    write("shell.nix", "fail undefined variable 'nonexistent-package' at shell.nix:1:40\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    write("broken/jolt.build", "task broken {\n");
    printed.clear();
    SessionOptions o;
    // No stage line, however loaded the machine is (ENGINE-006).
    o.stage_after = std::chrono::hours(1);
    o.cwd = ws;
    o.requests = {"t"};
    o.cache_dir = Join(base, "cache");
    o.run_jobs = true;
    o.verbosity = 2;
    o.print = [this](const std::string& s) { printed += s; };
    o.environment = client("", fake + ":" + processPath());
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    ASSERT_EQ(r.errors.size(), 1u) << errors(r);
    EXPECT_NE(r.errors[0].find("nix-shell exited with status 1"), std::string::npos) << errors(r);
    // nix.prepare's line only (ENGINE-006 rule 23).
    EXPECT_TRUE(std::regex_match(printed, std::regex("failed nix\\.prepare shell\\.nix \\([0-9.]+ s\\)\n"))) << printed;
    // Nor a log: the build never started.
    EXPECT_FALSE(Exists(Join(ws, ".jolt/log")));
}

TEST_F(NixShellTest, DIST005_TheRecipesDiscoveryIsShownAndLoggedAfterTheNixShell) {
    jtprog(Join(base, "shell/bin"), "shell");
    write("shell.nix", "PATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    printed.clear();
    SessionOptions o;
    o.cwd = ws;
    o.requests = {"t"};
    o.cache_dir = Join(base, "cache");
    o.run_jobs = true;
    o.verbosity = 1;
    o.print = [this](const std::string& s) { printed += s; };
    o.environment = client("", fake + ":" + processPath());
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The discovery's and the parses' lines are printed, and are in
    // jolt.log, in the same order, as every other line.
    EXPECT_NE(printed.find("succeeded parse t/jolt.build"), std::string::npos) << printed;
    EXPECT_NE(printed.find("succeeded discover"), std::string::npos) << printed;
    std::string latest = readFile(Join(ws, ".jolt/log/latest"));
    while (!latest.empty() && latest.back() == '\n') latest.pop_back();
    std::string log = readFile(Join(ws, ".jolt/log", latest, "jolt.log"));
    // The verbose level's lines up to the request's; jolt.log also has the
    // debug level's.
    auto upToRequest = [](const std::string& text) {
        std::string out;
        std::istringstream in(text.substr(0, text.find("succeeded request t")));
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with("succeeded ")) out += line + "\n";
        }
        return out;
    };
    EXPECT_NE(upToRequest(printed).find("succeeded parse t/jolt.build"), std::string::npos) << printed;
    EXPECT_EQ(upToRequest(log), upToRequest(printed)) << "printed:\n" << printed << "\nlogged:\n" << log;
}

TEST_F(NixShellTest, DIST005_AMissingShellFileFailsTheBuildBeforeItStarts) {
    workspace("  nix { shell = \"nix/shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    auto r = run({"t"}, client("", fake + ":" + processPath()), Join(base, "cache"));
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    EXPECT_NE(errors(r).find("\"nix/shell.nix\""), std::string::npos) << errors(r);
    EXPECT_NE(errors(r).find("doesn't exist"), std::string::npos) << errors(r);
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/t")));
}

TEST_F(NixShellTest, DSL011_S05_ANixShellOutsideTheWorkspaceIsAnError) {
    write("../shell.nix", "PATH=/bin\n");
    workspace("  nix { shell = \"../shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("app/jolt.build", "task app {\n  use rule.which\n}\n");
    auto r = run({"app"}, client("", fake + ":" + processPath()), Join(base, "cache"));
    EXPECT_NE(r.exit_code, 0);
    std::string e = errors(r);
    EXPECT_NE(e.find("nix.shell"), std::string::npos) << e;
    EXPECT_NE(e.find("jolt.workspace:4:"), std::string::npos) << e;
    EXPECT_TRUE(jolt::testing::FakeNixCalls(Join(base, "shell.nix")).empty());
}

// ---- Integration: the machine's Nix, with a tiny shell of <nixpkgs>

TEST_F(NixShellTest, DIST005_IntegrationARealNixShellIsDumpedKeptAndItsProgramsRun) {
    for (const char* p : {"nix-instantiate", "nix-shell", "nix-store"}) {
        if (!jolt::testing::OnPath(p)) GTEST_SKIP() << "Nix isn't usable here: " << p << " isn't on PATH";
    }
    write("shell.nix", "with import <nixpkgs> { }; mkShell { packages = [ hello ]; }\n");
    // Nix must be able to build the shell: <nixpkgs> on NIX_PATH, a daemon
    // or store it can reach, and hello in the store or a binary cache.
    {
        jolt::ident::OutputOptions o;
        o.dir = ws;
        o.with_stderr = true;
        std::string failed;
        o.failed_output = &failed;
        if (!jolt::ident::Output({"nix-shell", "--pure", Join(ws, "shell.nix"), "--run", "true"}, o)) {
            GTEST_SKIP() << "Nix isn't usable here: nix-shell can't build a shell of <nixpkgs> with hello: " << failed.substr(0, 400);
        }
    }
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", R"(host sh
host hello

rule greet {
  use host.sh
  use host.hello
  job {
    outputs = ["hello.txt"]
    run     = ["${host.sh}", "-c", "\"$0\" > ${out}/hello.txt", "${host.hello}"]
  }
  export out { files = outputs(".txt") }
}
)");
    write("t/jolt.build", "task t {\n  use rule.greet\n}\n");
    // The client's own PATH: this process's, without hello, whose Nix
    // programs the client runs.
    auto r = run({"t"}, client("", processPath()), Join(base, "cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(readFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/out/hello.txt")), "Hello, world!\n");
    // The dump is kept under the derivation path nix-instantiate prints.
    jolt::ident::OutputOptions q;
    q.dir = ws;
    q.with_stderr = false;
    auto drv = jolt::ident::Output({"nix-instantiate", Join(ws, "shell.nix")}, q);
    ASSERT_TRUE(drv);
    while (!drv->empty() && drv->back() == '\n') drv->pop_back();
    std::string dump = jolt::ident::NixShellDumpFile(Join(base, "cache"), *drv);
    ASSERT_TRUE(Exists(dump)) << dump;
    // Its variables are the pure shell's: hello's store path on PATH, and
    // nothing nix-shell --pure keeps from the client.
    std::string kept = readFile(dump);
    EXPECT_NE(kept.find("-hello-"), std::string::npos);
    EXPECT_EQ(kept.find(std::string(1, '\0') + "IN_NIX_SHELL="), std::string::npos);
    EXPECT_EQ(kept.find(std::string(1, '\0') + "HOME="), std::string::npos);
    // A second build reads the dump, with the same fingerprints.
    auto again = run({"t"}, client("", processPath()), Join(base, "cache"));
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(fingerprints(again), fingerprints(r));
    // On Linux the derivation path is kept with what nix-instantiate read
    // (DIST-005 rule 2): among them the shell file, and nothing of
    // /nix/store.
    if (jolt::sandbox::RunRecording(jolt::testing::HelperProgram(), {jolt::testing::helperArg, "exit", "", "", "0"}, "/",
                                    {{"PATH", processPath()}}, [](const auto&) {})
            .recorded) {
        // One entry, for the client's environment; if there is none,
        // jolt.log's nix-instantiate lines say why it wasn't kept.
        std::string latest = readFile(Join(ws, ".jolt/log/latest"));
        while (!latest.empty() && latest.back() == '\n') latest.pop_back();
        std::string why;
        std::istringstream log(readFile(Join(ws, ".jolt/log", latest, "jolt.log")));
        for (std::string line; std::getline(log, line);) {
            if (line.starts_with("nix-instantiate ")) why += line + "\n";
        }
        const std::string keptDir = jolt::ident::NixDerivationDir(Join(base, "cache"), Join(ws, "shell.nix"));
        auto names = jolt::testing::ReadDirNames(keptDir);
        ASSERT_EQ(names.size(), 1u) << keptDir << "\n" << why;
        std::string entry = readFile(Join(keptDir, names[0]));
        EXPECT_NE(entry.find("derivation\t" + *drv + "\n"), std::string::npos) << entry << why;
        EXPECT_NE(entry.find("\t" + Join(ws, "shell.nix") + "\t"), std::string::npos) << entry << why;
        EXPECT_EQ(entry.find("path\t1\t/nix/store/"), std::string::npos) << entry;
        EXPECT_EQ(entry.find("path\t0\t/nix/store/"), std::string::npos) << entry;
        // The home directory, which Nix passes through and other programs
        // add files to and remove files from at any time, is kept by its
        // inode number only: a file another program renames into it while
        // nix-instantiate runs doesn't keep the entry from being kept, nor
        // makes the next build evaluate the shell again.
        if (auto home = jolt::ident::EnvValue(jolt::ident::ProcessEnvironment(), "HOME"); home && !home->empty()) {
            for (const char* follow : {"0", "1"}) {
                const std::string prefix = std::string("path\t") + follow + "\t" + *home + "\t";
                if (auto at = entry.find(prefix); at != std::string::npos) {
                    EXPECT_EQ(entry.compare(at + prefix.size(), 4, "dir "), 0) << entry;
                }
            }
        }
    }
}

// ---- The client's own work reported as jobs (ENGINE-006 rules 23, 24)

namespace {

// The lines of text that start with prefix.
std::vector<std::string> linesStarting(const std::string& text, const std::string& prefix) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.starts_with(prefix)) out.push_back(line);
    }
    return out;
}

// Whether this machine can record what nix-instantiate reads, which keeps
// its derivation path (DIST-005 rule 2).
bool recordsNixInstantiate() {
    return jolt::sandbox::RunRecording(jolt::testing::HelperProgram(), {jolt::testing::helperArg, "exit", "", "", "0"}, "/",
                                       {{"PATH", std::string(gopp::os::Getenv("PATH").view())}}, [](const auto&) {})
        .recorded;
}

}  // namespace

TEST_F(NixShellTest, ENGINE006_S22_PreparingTheNixEnvironmentIsReportedAsAJob) {
    jtprog(Join(base, "shell/bin"), "shell");
    write("shell.nix", "PATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    write("u/jolt.build", "task u {\n  use rule.which\n}\n");
    const Env env = client("", fake + ":" + processPath());
    auto first = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    // shell.nix edited since: nix-instantiate and nix-shell run, and its
    // line comes before the first job's, at the default level.
    write("shell.nix", "VERSION=2\nPATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    auto r = run({"u"}, env, Join(base, "cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::smatch m;
    ASSERT_TRUE(std::regex_search(printed, m, std::regex("(^|\n)succeeded nix\\.prepare shell\\.nix \\([0-9]+\\.[0-9] s\\)\n"))) << printed;
    const auto job = printed.find("succeeded u@linux-amd64-gcc job which.txt (");
    ASSERT_NE(job, std::string::npos) << printed;
    EXPECT_LT(static_cast<std::size_t>(m.position(0)), job) << printed;
    // No line ends with "...".
    EXPECT_EQ(printed.find("...\n"), std::string::npos) << printed;
    // And it is in jolt.log.
    std::string id = readFile(Join(ws, ".jolt/log/latest"));
    id.erase(id.find_last_not_of('\n') + 1);
    EXPECT_NE(readFile(Join(ws, ".jolt/log", id, "jolt.log")).find("succeeded nix.prepare shell.nix ("), std::string::npos);
}

TEST_F(NixShellTest, ENGINE006_S23_WorkThatOnlyChecksWhatItKeptPrintsNoLineAtTheDefaultLevel) {
    if (!recordsNixInstantiate()) GTEST_SKIP() << "nix-instantiate's reads can't be recorded here: it runs on every build";
    jtprog(Join(base, "shell/bin"), "shell");
    write("shell.nix", "PATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    MkdirAll(Join(base, "store"));
    Env env = client("", fake + ":" + processPath());
    env.emplace_back("JOLT_FAKE_NIX_STORE", Join(base, "store"));
    auto first = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_EQ(linesStarting(printed, "succeeded nix.prepare shell.nix (").size(), 1u) << printed;
    // Unchanged: what is kept is used.
    auto again = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_EQ(printed.find("nix.prepare"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("toolchain.discover"), std::string::npos) << printed;
    verbosity = 1;
    auto verbose = run({"t"}, env, Join(base, "cache"));
    ASSERT_EQ(verbose.exit_code, 0) << errors(verbose) << printed;
    EXPECT_TRUE(std::regex_search(printed, std::regex("(^|\n)succeeded nix\\.prepare shell\\.nix: kept \\([0-9.]+ s\\)\n"))) << printed;
    // A toolchain discovered, if any was, was kept too.
    for (const auto& line : linesStarting(printed, "succeeded toolchain.discover ")) EXPECT_NE(line.find(": kept ("), std::string::npos) << line;
}

TEST_F(NixShellTest, ENGINE006_S27_ANixShellThatCantBePreparedFailsAsAJob) {
    write("shell.nix", "fail-instantiate syntax error, unexpected ID at shell.nix:1:5\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    write("t/jolt.build", "task t {\n  use rule.which\n}\n");
    auto r = run({"t"}, client("", fake + ":" + processPath()), Join(base, "cache"));
    EXPECT_EQ(r.exit_code, 2) << errors(r) << printed;
    // Its line, at the default level, then its error: the build's only one.
    EXPECT_TRUE(std::regex_match(printed, std::regex("failed nix\\.prepare shell\\.nix \\([0-9.]+ s\\)\n"))) << printed;
    ASSERT_EQ(r.errors.size(), 1u) << errors(r);
    EXPECT_NE(r.errors[0].find("nix-instantiate exited with status 1: error: syntax error, unexpected ID at shell.nix:1:5"), std::string::npos)
        << errors(r);
    // The build failed before any job of t ran.
    EXPECT_EQ(calls(), std::vector<std::string>{"nix-instantiate"});
    EXPECT_FALSE(Exists(Join(ws, ".jolt/out/linux-amd64-gcc/t")));
    for (const auto& j : r.jobs) EXPECT_NE(j.kind, "job") << j.name;
}

TEST_F(NixShellTest, ENGINE006_S28_TheClientsOncePerBuildStepsCountAsJobsAndStagingDoesnt) {
    jtprog(Join(base, "shell/bin"), "shell");
    write("shell.nix", "PATH=" + Join(base, "shell/bin") + ":" + processPath() + "\n");
    workspace("  nix { shell = \"shell.nix\" }\n");
    write("build/rules/test.rules", whichRules);
    // Three compiles and an archive, each a job that runs a command.
    for (const char* t : {"c1", "c2", "c3"}) write(std::format("{}/jolt.build", t), std::format("task {} {{\n  use rule.which\n}}\n", t));
    write("lib/jolt.build", "task lib {\n  requires = [c1, c2, c3]\n  use rule.which\n}\n");
    verbosity = 1;
    std::optional<BuildStatus> last;
    status = [&](const BuildStatus& s) { last = s; };
    auto r = run({"c1", "c2", "c3", "lib"}, client("", fake + ":" + processPath()), Join(base, "cache"));
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::size_t jobs = 0;
    for (const char* t : {"c1", "c2", "c3", "lib"}) jobs += linesStarting(printed, std::format("succeeded {}@linux-amd64-gcc job which.txt (", t)).size();
    EXPECT_EQ(jobs, 4u) << printed;
    EXPECT_EQ(linesStarting(printed, "succeeded nix.prepare shell.nix (").size(), 1u) << printed;
    EXPECT_EQ(linesStarting(printed, "succeeded index . (").size(), 1u) << printed;
    EXPECT_EQ(linesStarting(printed, "succeeded stage ").size(), 4u) << printed;
    // Any toolchain discovered counts too.
    const std::size_t discovered = linesStarting(printed, "succeeded toolchain.discover ").size();
    // The status line's last count: the 4 jobs, nix.prepare and index, and
    // no stage.
    ASSERT_TRUE(last);
    EXPECT_EQ(last->succeeded, 4u + 2u + discovered) << printed;
    EXPECT_EQ(last->running, 0u);
    // The build's summary counts the build's jobs and those steps.
    std::size_t succeeded = 0;
    for (const auto& j : r.jobs) {
        if (j.state == State::succeeded) ++succeeded;
    }
    EXPECT_EQ(r.report.succeeded_jobs, succeeded + 2u + discovered);
}

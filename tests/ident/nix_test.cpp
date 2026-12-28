// Toolchains from a Nix shell (CXX-005): the parts that don't need Nix.
#include "ident/nix.hpp"
#include "files/paths.hpp"
#include "sandbox/record.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>
#include <gopp/syscall.hpp>

#include <algorithm>
#include <format>
#include <functional>
#include <set>

using namespace jolt::ident;

TEST(CXX005, StorePathsAreFoundInVariables) {
    std::string v = "-frandom-seed=abc -isystem /nix/store/xl46abc5rw956pz2c2vp7nc4msm3gf50-liburing-2.14-dev/include "
                    "-L/nix/store/3h4ifcg10i9j0kj5c0cmas23v15pc7cl-openssl-3.5.9/lib /nix/store/notahash-x /usr/include";
    EXPECT_EQ(StorePathsIn(v), (std::vector<std::string>{"/nix/store/xl46abc5rw956pz2c2vp7nc4msm3gf50-liburing-2.14-dev",
                                                          "/nix/store/3h4ifcg10i9j0kj5c0cmas23v15pc7cl-openssl-3.5.9"}));
}

TEST(CXX005, OnlyTheWrappersVariablesAreNixVariables) {
    auto vars = NixVariables({{"NIX_CFLAGS_COMPILE", "a"}, {"NIX_BUILD_CORES", "8"}, {"NIX_CC_WRAPPER_TARGET_HOST_x86_64_unknown_linux_gnu", "1"},
                              {"PATH", "/bin"}, {"NIX_LDFLAGS", "b"}, {"NIX_BINTOOLS_WRAPPER_TARGET_HOST_x86_64_unknown_linux_gnu", "1"}});
    std::vector<std::string> names;
    for (const auto& [k, v] : vars) names.push_back(k);
    EXPECT_EQ(names, (std::vector<std::string>{"NIX_BINTOOLS_WRAPPER_TARGET_HOST_x86_64_unknown_linux_gnu",
                                                "NIX_CC_WRAPPER_TARGET_HOST_x86_64_unknown_linux_gnu", "NIX_CFLAGS_COMPILE", "NIX_LDFLAGS"}));
}

TEST(CXX005, LibraryDirectoriesComeFromNixLdflags) {
    NixToolchain nix;
    nix.vars = {{"NIX_LDFLAGS", "-rpath /nix/store/x/lib  -L/nix/store/a/lib -L/nix/store/b/lib"}};
    EXPECT_EQ(NixLibraryDirs(nix), (std::vector<std::string>{"/nix/store/a/lib", "/nix/store/b/lib"}));
}

TEST(CXX005, TheIdentityIsTheStorePathNamesAndTheVariables) {
    ToolchainSpec spec;
    spec.kind = "gcc";
    spec.version = "16.2.0";
    NixToolchain a;
    a.store_paths = {"/nix/store/aaaa-gcc-16.2.0"};
    a.vars = {{"NIX_LDFLAGS", "-L/nix/store/aaaa-gcc-16.2.0/lib"}};
    NixToolchain b = a;
    b.store_paths = {"/nix/store/bbbb-gcc-16.2.0"};
    EXPECT_EQ(NixToolchainIdentity(spec, a), NixToolchainIdentity(spec, a));
    EXPECT_NE(NixToolchainIdentity(spec, a), NixToolchainIdentity(spec, b));
    NixToolchain c = a;
    c.vars = {{"NIX_LDFLAGS", "-L/nix/store/cccc/lib"}};
    EXPECT_NE(NixToolchainIdentity(spec, a), NixToolchainIdentity(spec, c));
}

// ---- DIST-005: the build's Nix environment

namespace {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

const std::string cmakePath = "/nix/store/9w3fk2abcdefghijklmnopqrstuvwxyz-cmake-3.30.5";

// A directory of its own for a test, removed when it ends.
struct TempDir {
    std::string path;
    explicit TempDir(const std::string& name) {
        auto [home, ok] = os::LookupEnv("HOME");
        path = filepath::Join(ok ? home.view() : ".", ".cache", "jolt-tests", std::format("{}-{}", name, os::Getpid())).str();
        (void)os::RemoveAll(path);
        EXPECT_FALSE(os::MkdirAll(path, 0777));
    }
    ~TempDir() { (void)os::RemoveAll(path); }
};

void writeFile(const std::string& p, const std::string& text) {
    EXPECT_FALSE(os::MkdirAll(filepath::Dir(p), 0777));
    EXPECT_FALSE(os::WriteFile(p, text, 0666));
}

// The path, absolute with its links resolved; empty if it can't be.
std::string canonical(const std::string& p) {
    auto [abs, err] = filepath::Abs(p);
    if (err) return {};
    auto [real, rerr] = filepath::EvalSymlinks(abs);
    return rerr ? std::string() : real.str();
}

// The process's PATH, empty if it isn't set.
std::string processPath() { return os::Getenv("PATH").str(); }

// A Nix shell of a workspace in dir/ws, with the fake Nix programs of the
// test program (tests/sandbox/helper.hpp) in dir/bin, and nix-store if
// nixStore: the machine's, or else the fake one that fails, which a shell
// whose variables name no store path never runs.
NixShell fakeShell(const std::string& dir, const std::string& text, bool nixStore = true) {
    jolt::testing::FakeNixPrograms(dir + "/bin");
    if (nixStore) {
        auto real = jolt::testing::OnPath("nix-store");
        (void)os::Symlink(real ? std::string(*real) : std::string(jolt::testing::HelperProgram()), dir + "/bin/nix-store");
    }
    writeFile(dir + "/ws/shell.nix", text);
    NixShell s;
    s.root = dir + "/ws";
    s.file = "shell.nix";
    s.client = {{"PATH", dir + "/bin"}, {"HOME", "/home/user"}, {"TERM", "xterm"}, {"USER", "user"}};
    s.cache_dir = dir + "/cache";
    s.os = "linux";
    s.arch = "amd64";
    return s;
}

std::string errorOf(const std::variant<NixEnvironment, std::string>& got) {
    if (auto* e = std::get_if<std::string>(&got)) return *e;
    ADD_FAILURE() << "expected an error: never a build without its Nix environment";
    return {};
}

// The files of a directory, in its order; none if it can't be read.
std::vector<std::string> filesIn(const std::string& dir) {
    std::vector<std::string> out;
    auto [f, err] = os::Open(dir);
    if (err) return out;
    auto [entries, rerr] = f->ReadDir(0);
    (void)f->Close();
    for (const auto& e : entries) out.push_back(dir + "/" + e->Name().str());
    return out;
}

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST(DIST005, EnvNulOutputIsParsedIntoVariables) {
    using namespace std::string_literals;
    auto got = ParseNulEnvironment("PATH=/nix/store/a/bin\0MULTI=one\ntwo\0EQ=a=b\0EMPTY=\0"s);
    EXPECT_EQ(got, (EnvVars{{"PATH", "/nix/store/a/bin"}, {"MULTI", "one\ntwo"}, {"EQ", "a=b"}, {"EMPTY", ""}}));
    // The last entry may lack its NUL; an entry without = is left out.
    EXPECT_EQ(ParseNulEnvironment("noequals\0A=1\0B=2"s), (EnvVars{{"A", "1"}, {"B", "2"}}));
    EXPECT_TRUE(ParseNulEnvironment("").empty());
    EXPECT_TRUE(ParseNulEnvironment("\0\0"s).empty());
}

TEST(DIST005, OutputBeforeEnvNulsFirstEntryIsLeftOut) {
    using namespace std::string_literals;
    // What a shellHook prints goes before env's output, on lines of its own.
    auto got = ParseNulEnvironment("Welcome to the shell\nversion=2 here\nA=1\0B=x\ny\0"s);
    EXPECT_EQ(got, (EnvVars{{"A", "1"}, {"B", "x\ny"}}));
    // A later value with newlines is kept whole.
    EXPECT_EQ(ParseNulEnvironment("A=1\0B=line\nC=d\0"s), (EnvVars{{"A", "1"}, {"B", "line\nC=d"}}));
}

TEST(DIST005, VariablesRoundTripThroughEnvNulFormat) {
    EnvVars vars = {{"A", "1"}, {"MULTI", "x\ny=z"}, {"EMPTY", ""}};
    EXPECT_EQ(FormatNulEnvironment(vars), std::string("A=1\0MULTI=x\ny=z\0EMPTY=\0", 23));
    EXPECT_EQ(ParseNulEnvironment(FormatNulEnvironment(vars)), vars);
}

TEST(DIST005, S08_VariablesNixShellPureKeepsOrTheSandboxSetsArentPartOfTheEnvironment) {
    EnvVars dumped = {{"PATH", cmakePath + "/bin:/usr/bin"},
                      {"NIX_CFLAGS_COMPILE", "-isystem " + cmakePath + "/include"},
                      {"NIX_HARDENING_ENABLE", "fortify"},
                      {"IN_NIX_SHELL", "pure"},
                      {"HOME", "/nix/store/9w3fk2abcdefghijklmnopqrstuvwxyz-home"},  // names a store path, but nix-shell --pure kept it
                      {"TMPDIR", "/tmp/nix-shell-1"},
                      {"TEMP", "/tmp/nix-shell-1"},
                      {"LANG", "en_US.UTF-8"},
                      {"TERM", "xterm"},
                      {"SHLVL", "1"},
                      {"DISPLAY", ":0"},
                      {"PAGER", "less"},
                      {"NIX_SHELL_PRESERVE_PROMPT", "1"},
                      {"NIX_BUILD_SHELL", "bash"},
                      {"USER", "u"},
                      {"LOGNAME", "u"},
                      {"TZ", "UTC"},
                      {"PKG_CONFIG_PATH", "/opt/lib/pkgconfig"},
                      {"CMAKE_PREFIX_PATH", cmakePath},
                      {"name", "nix-shell"},
                      {"PATH", cmakePath + "/bin"}};  // the last of a name counts
    auto vars = NixShellVariables(dumped);
    std::vector<std::string> names;
    for (const auto& [k, v] : vars) names.push_back(k);
    EXPECT_EQ(names, (std::vector<std::string>{"CMAKE_PREFIX_PATH", "NIX_CFLAGS_COMPILE", "NIX_HARDENING_ENABLE", "PATH", "PKG_CONFIG_PATH", "name"}));
    EXPECT_EQ(EnvValue(vars, "PATH"), cmakePath + "/bin");
    for (const char* v : {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "USER", "LOGNAME", "SystemRoot", "NUMBER_OF_PROCESSORS", "LOCALAPPDATA"}) {
        EXPECT_TRUE(SandboxVariable(v)) << v;
    }
    for (const char* v : {"HOME", "USER", "LOGNAME", "DISPLAY", "TERM", "IN_NIX_SHELL", "NIX_SHELL_PRESERVE_PROMPT", "TZ", "PAGER", "NIX_BUILD_SHELL",
                          "SHLVL"}) {
        EXPECT_TRUE(PureShellVariable(v)) << v;
    }
    EXPECT_FALSE(SandboxVariable("PATH"));
    EXPECT_FALSE(PureShellVariable("PATH"));
    EXPECT_FALSE(PureShellVariable("NIX_CFLAGS_COMPILE"));
}

TEST(DIST005, TheIdentityIsTheSortedStorePathNamesAndVariables) {
    NixEnvironment a;
    a.variables = {{"NIX_CFLAGS_COMPILE", "-O2"}, {"PATH", "/nix/store/x/bin"}};
    a.closure = {{"aaaa-cmake-3.30.5", 1}, {"bbbb-ninja-1.12.1", 2}};
    NixEnvironment b = a;
    b.closure[0].nar_size = 99;  // sizes aren't part of it
    b.os = "linux";
    EXPECT_EQ(NixEnvironmentIdentity(a), NixEnvironmentIdentity(b));
    b.variables[0].second = "-O3";
    EXPECT_NE(NixEnvironmentIdentity(a), NixEnvironmentIdentity(b));
    NixEnvironment c = a;
    c.closure[1].name = "cccc-ninja-1.12.1";
    EXPECT_NE(NixEnvironmentIdentity(a), NixEnvironmentIdentity(c));
}

TEST(DIST005, AFileInsideTheClosureIsIdentifiedByItsStorePathAfterItsLinksAreFollowed) {
    const std::string path = processPath();
    auto sh = FindOnPath("sh", path);
    if (!sh || !canonical(*sh).starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    std::string real = canonical(*sh);
    std::string name = real.substr(11, real.find('/', 11) - 11);
    NixEnvironment e;
    e.closure = {{name, 1}};
    // Through a link outside the store, as /bin/sh or a profile's bin.
    const std::string link = filepath::Join(os::TempDir(), std::format("jolt-dist005-sh-{}", os::Getpid())).str();
    (void)os::Remove(link);
    ASSERT_FALSE(os::Symlink(*sh, link));
    auto id = e.Identify(link);
    (void)os::Remove(link);
    ASSERT_TRUE(id);
    EXPECT_EQ(id->store_path, name);
    EXPECT_EQ(id->path, real.substr(11 + name.size() + 1));
    // Outside the closure: by content, as before.
    NixEnvironment other;
    other.closure = {{"0000-other", 1}};
    EXPECT_FALSE(other.Identify(*sh));
    EXPECT_FALSE(e.Identify("/etc/hostname"));
}

TEST(DIST005, AnEnvironmentHasTheClosureOfTheStorePathsItsVariablesName) {
    const std::string path = processPath();
    auto sh = FindOnPath("sh", path);
    if (!sh || !canonical(*sh).starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    std::string real = canonical(*sh);
    std::string top = real.substr(0, real.find('/', 11));
    // nix-store comes from the client's PATH, not the environment's
    // (DIST-005).
    auto nixStore = FindOnPath("nix-store", path);
    if (!nixStore) GTEST_SKIP() << "nix-store isn't on PATH";
    std::string exported = top + "/bin";
    auto got = NixEnvironmentOf({{"PATH", exported}}, {{"PATH", filepath::Dir(*nixStore).str()}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    const auto& e = std::get<NixEnvironment>(got);
    EXPECT_TRUE(e.Holds(filepath::Base(top).str()));
    EXPECT_GT(e.closure.size(), 1u) << "its requisites, such as its C library";
    for (const auto& p : e.closure) EXPECT_GT(p.nar_size, 0u) << p.name;
    EXPECT_TRUE(std::is_sorted(e.closure.begin(), e.closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; }));
    EXPECT_EQ(e.Variable("PATH"), exported);
    EXPECT_EQ(e.os, "linux");
    EXPECT_EQ(e.identity, NixEnvironmentIdentity(e));
}

// ---- DIST-005 S13: a Nix shell without a working nix-store fails the build

TEST(DIST005, S13_WithoutNixStoreOnPathTheNixEnvironmentIsAnErrorNamingNixStore) {
    auto got = NixEnvironmentOf({{"PATH", cmakePath + "/bin"}}, {{"PATH", "/nonexistent-jolt-dist005"}}, "linux", "amd64", "the Nix shell \"shell.nix\"");
    ASSERT_TRUE(std::holds_alternative<std::string>(got)) << "never a build without a Nix environment";
    const auto& e = std::get<std::string>(got);
    EXPECT_TRUE(has(e, "nix-store")) << e;
    EXPECT_TRUE(has(e, "wasn't found")) << e;
    EXPECT_TRUE(has(e, "shell.nix")) << e;
}

TEST(DIST005, S13_AFailingNixStoreGivesItsExitStatusAndFirstLineOfOutput) {
    EXPECT_EQ(ExitReason(3 << 8, "error: cannot open connection to remote store 'daemon'\nsecond line\n"),
              "exited with status 3: error: cannot open connection to remote store 'daemon'");
    EXPECT_EQ(ExitReason(1 << 8, "\n  \n  warning: x  \nerror: y\n"), "exited with status 1: warning: x");
    EXPECT_EQ(ExitReason(2 << 8, ""), "exited with status 2 without output");
    EXPECT_EQ(ExitReason(9, ""), "was killed by signal 9 without output");
    EXPECT_EQ(ExitReason(-1, ""), "couldn't be started");
}

TEST(DIST005, Rule3_AnEvaluationErrorGivesTheReasonBelowNixsTrace) {
    // As nix-instantiate prints a missing file.
    EXPECT_EQ(ExitReason(1 << 8,
                         "error:\n"
                         "       … while calling the 'import' builtin\n"
                         "         at /ws/shell.nix:1:7:\n"
                         "            1| { x = import ./missing.nix; }.x\n"
                         "             |       ^\n"
                         "\n"
                         "       error: path '/ws/missing.nix' does not exist\n"),
              "exited with status 1: error: path '/ws/missing.nix' does not exist");
    // A download that fails: a line of progress first, warnings, and an
    // error within the error, whose reason is the last.
    EXPECT_EQ(ExitReason(1 << 8,
                         "unpacking 'https://h/x.tar.gz' into the Git cache...\n"
                         "warning: error: unable to download 'https://h/x.tar.gz'; retrying in 349 ms\n"
                         "error:\n"
                         "       … while calling the 'fetchTarball' builtin\n"
                         "\n"
                         "       error: Failed to open archive (Source threw exception: error:\n"
                         "              … during download of 'https://h/x.tar.gz'\n"
                         "\n"
                         "              error: unable to download 'https://h/x.tar.gz': Could not connect to server)\n"),
              "exited with status 1: error: unable to download 'https://h/x.tar.gz': Could not connect to server)");
    // Without a reason below it, the first line stays.
    EXPECT_EQ(ExitReason(1 << 8, "error:\n       … while evaluating\n"), "exited with status 1: error:");
    EXPECT_EQ(ExitReason(1 << 8, "warning: x\nerror:\n"), "exited with status 1: warning: x");
}

TEST(DIST005, S13_ANixStoreThatFailsIsAnErrorNamingItsExitStatusAndOutput) {
    // A nix-store that fails: the test program, which as "nix-store" prints
    // two lines to stderr and exits with 3 (tests/sandbox/helper.hpp).
    TempDir dir("dist005-s13");
    ASSERT_FALSE(os::Symlink(std::string(jolt::testing::HelperProgram()), dir.path + "/nix-store"));
    // A variable that names a store path, so that there is a closure to ask
    // for: any store path of this machine.
    const std::string path = processPath();
    auto sh = FindOnPath("sh", path);
    std::string real = sh ? canonical(*sh) : std::string();
    if (!real.starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    auto got = NixEnvironmentOf({{"SHELL", real}}, {{"PATH", dir.path}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<std::string>(got));
    const auto& e = std::get<std::string>(got);
    EXPECT_TRUE(has(e, "nix-store --query --requisites")) << e;
    EXPECT_TRUE(has(e, "exited with status 3: error: fake nix-store failure")) << e;
    EXPECT_FALSE(has(e, "second line")) << e;
}

// ---- DIST-005: the Nix shell jolt.workspace names, dumped and kept

TEST(DIST005, TheShellsVariablesComeFromNixShellPureWithoutThoseItKeeps) {
    TempDir dir("dist005-dump");
    auto shell = fakeShell(dir.path, "FOO=bar\nPATH=/opt/tools/bin\nMULTI=a\n");
    auto got = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    const auto& e = std::get<NixEnvironment>(got);
    // HOME, TERM and USER of the client, and IN_NIX_SHELL and SHLVL, which
    // nix-shell --pure keeps or sets, aren't part of it.
    EXPECT_EQ(e.variables, (EnvVars{{"FOO", "bar"}, {"MULTI", "a"}, {"PATH", "/opt/tools/bin"}}));
    EXPECT_TRUE(e.closure.empty());
    EXPECT_EQ(e.os, "linux");
    EXPECT_EQ(e.identity, NixEnvironmentIdentity(e));
    EXPECT_EQ(jolt::testing::FakeNixCalls(shell.root + "/shell.nix"), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
}

TEST(DIST005, AShellHooksOutputIsntPartOfTheVariables) {
    TempDir dir("dist005-hook");
    auto shell = fakeShell(dir.path, "echo Welcome to the shell\necho NOTE=this is a greeting\nFOO=bar\n");
    auto got = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    EXPECT_EQ(std::get<NixEnvironment>(got).variables, (EnvVars{{"FOO", "bar"}}));
}

namespace {

// Why the client can't record what a program reads on this machine (no
// seccomp listener, as in a sandboxed job without caps.sandbox); nothing if
// it can (DIST-005 rule 2).
std::optional<std::string> noRecording() {
    auto run = jolt::sandbox::RunRecording(jolt::testing::HelperProgram(), {jolt::testing::helperArg, "exit", "", "", "0"}, "/",
                                           {{"PATH", processPath()}}, [](const auto&) {});
    if (run.recorded) return std::nullopt;
    return run.why.empty() ? std::string("not recorded") : run.why;
}

// A fake shell whose derivation file exists, in dir/store, as a real one
// does in /nix/store, and whose client has its home in dir/home, where the
// fake nix-instantiate looks for nixpkgs' config.nix (DIST-005 rule 2).
// The fake programs log their calls in dir/calls, outside the workspace
// root, which nix-instantiate then doesn't write.
NixShell keptShell(const std::string& dir, const std::string& text) {
    NixShell s = fakeShell(dir, text);
    EXPECT_FALSE(os::MkdirAll(dir + "/store", 0777));
    EXPECT_FALSE(os::MkdirAll(dir + "/home", 0777));
    EXPECT_FALSE(os::MkdirAll(dir + "/calls", 0777));
    for (auto& [k, v] : s.client) {
        if (k == "HOME") v = dir + "/home";
    }
    s.client.emplace_back("JOLT_FAKE_NIX_STORE", dir + "/store");
    s.client.emplace_back("JOLT_FAKE_NIX_CALLS", dir + "/calls/shell.nix.calls");
    return s;
}

std::vector<std::string> fakeCalls(const NixShell& shell) {
    if (auto log = EnvValue(shell.client, "JOLT_FAKE_NIX_CALLS")) return jolt::testing::ReadLines(*log);
    return jolt::testing::FakeNixCalls(shell.root + "/shell.nix");
}

// The fake programs that ran for the shell since the first `from` calls.
std::vector<std::string> callsSince(const NixShell& shell, std::size_t from) {
    auto calls = fakeCalls(shell);
    if (from >= calls.size()) return {};
    return std::vector<std::string>(calls.begin() + static_cast<std::ptrdiff_t>(from), calls.end());
}

std::size_t callCount(const NixShell& shell) { return fakeCalls(shell).size(); }

// The entry kept for the shell in its client's environment.
std::string keptEntry(const NixShell& shell) {
    auto [data, err] = os::ReadFile(NixDerivationFile(shell.cache_dir, shell.root + "/shell.nix", shell.client));
    return err ? std::string() : std::string(gopp::asStringView(data));
}

// The inode number of a path, as a kept directory's state names it.
std::string dirState(const std::string& p) {
    gopp::syscall::Stat_t st;
    if (gopp::syscall::Stat(p, &st)) return {};
    return std::format("dir {}", st.Ino);
}

NixEnvironment discovered(const NixShell& shell) {
    auto got = DiscoverNixEnvironment(shell);
    if (auto* e = std::get_if<std::string>(&got)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<NixEnvironment>(got);
}

}  // namespace

TEST(DIST005, S16_TheDumpIsKeptInTheLocalCacheUnderTheDerivationPath) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s16");
    auto shell = keptShell(dir.path, "import common.nix\nFOO=bar\n");
    writeFile(shell.root + "/common.nix", "COMMON=1\n");
    auto first = discovered(shell);
    // One file in <cache>/nix-shells, named by the derivation path.
    std::vector<std::string> dumps = filesIn(shell.cache_dir + "/nix-shells");
    ASSERT_EQ(dumps.size(), 1u);
    EXPECT_EQ(callsSince(shell, 0), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
    // While nothing the evaluation read changed, neither runs on Linux.
    for (int k = 0; k < 2; ++k) EXPECT_EQ(discovered(shell).variables, first.variables);
    EXPECT_EQ(callCount(shell), 2u);
    // A file the shell imports changes its derivation path: evaluated and
    // dumped again.
    writeFile(shell.root + "/common.nix", "COMMON=22\n");
    EXPECT_EQ(discovered(shell).Variable("COMMON"), "22");
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
    // A damaged dump is dumped again rather than read; the kept
    // derivation path still is.
    ASSERT_FALSE(os::RemoveAll(shell.cache_dir + "/nix-shells"));
    writeFile(shell.root + "/common.nix", "COMMON=1\n");
    (void)discovered(shell);
    for (const auto& f : filesIn(shell.cache_dir + "/nix-shells")) ASSERT_FALSE(os::WriteFile(f, "garbage", 0666));
    auto calls = callCount(shell);
    EXPECT_EQ(discovered(shell).Variable("COMMON"), "1");
    EXPECT_EQ(callsSince(shell, calls), (std::vector<std::string>{"nix-shell"}));
    // No temporary files are left beside the dumps.
    std::size_t files = 0;
    for (const auto& f : filesIn(shell.cache_dir + "/nix-shells")) {
        ++files;
        EXPECT_FALSE(has(filepath::Base(f).str(), ".tmp")) << f;
    }
    EXPECT_EQ(files, 1u);
    for (const auto& f : filesIn(shell.cache_dir + "/nix-derivations")) EXPECT_FALSE(has(filepath::Base(f).str(), ".tmp")) << f;
}

TEST(DIST005, S16_WithoutItsDerivationFileInTheStoreNixInstantiateRunsEveryBuild) {
    // The fake nix-instantiate's /nix/store/<hash>-fake-shell.drv doesn't
    // exist: the dump is still reused, under the derivation path.
    TempDir dir("dist005-s16-nostore");
    auto shell = fakeShell(dir.path, "FOO=bar\n");
    for (int k = 0; k < 3; ++k) (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 0), (std::vector<std::string>{"nix-instantiate", "nix-shell", "nix-instantiate", "nix-instantiate"}));
}

TEST(DIST005, S27_ANixpkgsConfigurationCreatedAfterTheShellWasEvaluatedIsNoticed) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s27");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    const std::string config = dir.path + "/home/.config/nixpkgs/config.nix";
    auto before = discovered(shell);
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    writeFile(config, "allowUnfree = true\n");
    (void)discovered(shell);
    // nix-instantiate runs again; the configuration is part of the fake's
    // derivation, so the shell is dumped again too.
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
    // Then kept as it is.
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 4u);
    // Removed again: noticed too.
    ASSERT_FALSE(os::Remove(config));
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 4), (std::vector<std::string>{"nix-instantiate"}));
}

TEST(DIST005, S27_ThePathsNixInstantiateLookedForAndDidntFindAreKeptAsAbsent) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s27-absent");
    auto shell = keptShell(dir.path, "import common.nix\nFOO=bar\n");
    writeFile(shell.root + "/common.nix", "COMMON=1\n");
    (void)discovered(shell);
    const std::string file = shell.root + "/shell.nix";
    std::string kept = keptEntry(shell);
    ASSERT_FALSE(kept.empty()) << "the derivation path is kept in <cache>/nix-derivations";
    EXPECT_EQ(filesIn(NixDerivationDir(shell.cache_dir, file)), (std::vector<std::string>{NixDerivationFile(shell.cache_dir, file, shell.client)}));
    // Looked for and not found: nixpkgs' configuration in the client's home.
    EXPECT_TRUE(has(kept, "path\t1\t" + dir.path + "/home/.config/nixpkgs/config.nix\tabsent\n")) << kept;
    // Read: the shell file and the file it imports, each with its state.
    EXPECT_TRUE(has(kept, "\t" + file + "\t")) << kept;
    EXPECT_TRUE(has(kept, "\t" + shell.root + "/common.nix\t")) << kept;
    EXPECT_TRUE(has(kept, "derivation\t" + dir.path + "/store/")) << kept;
    // The client's environment, and nothing of /nix/store, /proc, /sys or /dev.
    EXPECT_TRUE(has(kept, "env\tJOLT_FAKE_NIX_STORE\t")) << kept;
    EXPECT_FALSE(has(kept, "env\tTERM\t")) << kept;
    for (const char* skipped : {"\t/proc/", "\t/sys/", "\t/dev/", "\t/nix/store/"}) EXPECT_FALSE(has(kept, skipped)) << skipped << "\n" << kept;
}

TEST(DIST005, S28_AChangedEnvironmentVariableEvaluatesTheShellAgainANewTerminalDoesnt) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s28");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    shell.client.emplace_back("NIXPKGS_ALLOW_UNFREE", "1");
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate"}));
    // Another terminal: PWD, SHLVL, TERM and SSH_AUTH_SOCK differ.
    for (auto& [k, v] : shell.client) {
        if (k == "TERM") v = "screen-256color";
    }
    for (const auto& kv : EnvVars{{"PWD", "/elsewhere"}, {"SHLVL", "3"}, {"SSH_AUTH_SOCK", "/tmp/ssh-x/agent.1"}, {"OLDPWD", "/"},
                                  {"XDG_SESSION_ID", "7"}, {"TERM_PROGRAM", "vscode"}}) {
        shell.client.push_back(kv);
    }
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 3u) << "neither nix-instantiate nor nix-shell runs";
    // A changed value is noticed.
    for (auto& [k, v] : shell.client) {
        if (k == "NIXPKGS_ALLOW_UNFREE") v = "0";
    }
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 4u);
    // Unset again, the environment is the first one, whose entry is kept
    // too (S32).
    std::erase_if(shell.client, [](const auto& kv) { return kv.first == "NIXPKGS_ALLOW_UNFREE"; });
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 4u);
}

TEST(DIST005, S28_OnlyTheTerminalAndLoginVariablesAreLeftOut) {
    for (const char* name : {"PWD", "OLDPWD", "SHLVL", "_", "DISPLAY", "WAYLAND_DISPLAY", "WINDOWID", "GPG_TTY", "DBUS_SESSION_BUS_ADDRESS",
                             "XDG_RUNTIME_DIR", "TERM", "TERM_PROGRAM", "TERMINFO", "SSH_AUTH_SOCK", "SSH_TTY", "XDG_SESSION_ID"}) {
        EXPECT_TRUE(NixSessionVariable(name)) << name;
    }
    for (const char* name : {"PATH", "HOME", "NIX_PATH", "NIXPKGS_ALLOW_UNFREE", "XDG_CONFIG_HOME", "XDG_DATA_DIRS", "COLORTERM", "USER", "LANG"}) {
        EXPECT_FALSE(NixSessionVariable(name)) << name;
    }
}

TEST(DIST005, S29_ProbeToolchainsEvaluatesTheShellAgainThoughNothingChanged) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s29");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    (void)discovered(shell);
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    shell.reevaluate = true;
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate"}));
    // What it gave is kept for the next build.
    shell.reevaluate = false;
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 3u);
}

TEST(DIST005, S30_ACollectedDerivationIsEvaluatedAgain) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s30");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    (void)discovered(shell);
    auto drvs = filesIn(dir.path + "/store");
    ASSERT_EQ(drvs.size(), 1u);
    ASSERT_FALSE(os::Remove(drvs[0]));
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate"}));
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 3u);
}

TEST(DIST005, AKeptDerivationThatCantBeReadOrAnotherNixInstantiateEvaluatesAgain) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-kept-other");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    (void)discovered(shell);
    const std::string kept = NixDerivationFile(shell.cache_dir, shell.root + "/shell.nix", shell.client);
    ASSERT_FALSE(os::WriteFile(kept, "jolt nix-instantiate 2\nfile\tcut short", 0666));
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate"}));
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 3u);
    // PATH finds nix-instantiate elsewhere: another file, though the same
    // program (a hard link).
    ASSERT_FALSE(os::MkdirAll(dir.path + "/other", 0777));
    if (os::Link(std::string(jolt::testing::HelperProgram()), dir.path + "/other/nix-instantiate")) {
        GTEST_SKIP() << "can't hard-link the test program";
    }
    ASSERT_FALSE(os::Remove(dir.path + "/bin/nix-instantiate"));
    ASSERT_FALSE(os::Symlink(dir.path + "/other/nix-instantiate", dir.path + "/bin/nix-instantiate"));
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 3), (std::vector<std::string>{"nix-instantiate"}));
}

TEST(DIST005, AnEntryOfAnEarlierJoltWhereTheEntriesDirectoryIsNowIsReplaced) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-kept-earlier");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    // One file per shell file, as Jolt kept them before.
    writeFile(NixDerivationDir(shell.cache_dir, shell.root + "/shell.nix"), "jolt nix-instantiate 1\nend\n");
    (void)discovered(shell);
    EXPECT_FALSE(keptEntry(shell).empty());
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 0), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
}

TEST(DIST005, WhatNixInstantiateWroteItselfIsntKept) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-own-writes");
    const std::string cache = dir.path + "/home/.cache/nix/eval-cache";
    auto shell = keptShell(dir.path, "cache " + cache + "\nFOO=bar\n");
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    // Nix's own cache, the directories it made for it, and the derivation
    // file it wrote aren't among the paths kept.
    std::string kept = keptEntry(shell);
    ASSERT_FALSE(kept.empty());
    for (const std::string& p : {cache, dir.path + "/home/.cache/nix", dir.path + "/home/.cache"}) EXPECT_FALSE(has(kept, "\t" + p + "\t")) << p << "\n" << kept;
    EXPECT_FALSE(has(kept, "path\t1\t" + dir.path + "/store/")) << kept;
    // Another Nix command that writes the cache meanwhile doesn't count.
    writeFile(cache, "another command's\n");
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u) << "neither nix-instantiate nor nix-shell runs";
}

TEST(DIST005, S31_ANewFileInADirectoryTheEvaluationOnlyPassedThroughDoesntEvaluateTheShellAgain) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s31");
    auto shell = keptShell(dir.path, "FOO=bar\n");
    const std::string home = dir.path + "/home";
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    // The fake nix-instantiate, as Nix, passed through the workspace root
    // and the home directory without listing them: kept by their inode
    // numbers, as directories.
    std::string kept = keptEntry(shell);
    EXPECT_TRUE(has(kept, "\t" + shell.root + "\t" + dirState(shell.root) + "\n")) << kept;
    EXPECT_TRUE(has(kept, "\t" + home + "\t" + dirState(home) + "\n")) << kept;
    writeFile(shell.root + "/notes.txt", "notes\n");
    writeFile(home + "/notes.txt", "notes\n");
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u) << "neither nix-instantiate nor nix-shell runs";
    // A directory replaced by another one is noticed.
    ASSERT_FALSE(os::Rename(home, home + ".old"));
    ASSERT_FALSE(os::MkdirAll(home, 0777));
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate"}));
    // And so is a file where it was.
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 3u);
    ASSERT_FALSE(os::RemoveAll(home));
    writeFile(home, "a file\n");
    (void)discovered(shell);
    EXPECT_EQ(callsSince(shell, 3), (std::vector<std::string>{"nix-instantiate"}));
}

TEST(DIST005, S31_ANewFileInADirectoryTheEvaluationListedEvaluatesTheShellAgain) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s31-listed");
    auto shell = keptShell(dir.path, "list pkgs\nFOO=bar\n");
    writeFile(shell.root + "/pkgs/a.nix", "a\n");
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    // Listed: kept with its inode number, size and modification time.
    const std::string pkgs = canonical(shell.root + "/pkgs");
    std::string kept = keptEntry(shell);
    EXPECT_TRUE(has(kept, "\t" + pkgs + "\t")) << kept;
    EXPECT_FALSE(has(kept, "\t" + pkgs + "\tdir ")) << kept;
    (void)discovered(shell);
    EXPECT_EQ(callCount(shell), 2u);
    writeFile(shell.root + "/pkgs/b.nix", "b\n");
    (void)discovered(shell);
    // Its entries are part of the fake's derivation: dumped again too.
    EXPECT_EQ(callsSince(shell, 2), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
}

namespace {

// The client of shell as a build started inside nix-shell shell.nix sees
// it: the shell's programs first on PATH, IN_NIX_SHELL, the shell's
// variables, and the session's temporary directory.
NixShell inNixShell(NixShell shell, const std::string& session) {
    for (auto& [k, v] : shell.client) {
        if (k == "PATH") v = "/nix/store/0123456789abcdfghijklmnpqrsvwxyz-bash-5.2/bin:" + v;
    }
    const std::string tmp = "/tmp/nix-shell." + session;
    for (const auto& kv : EnvVars{{"IN_NIX_SHELL", "impure"},
                                  {"name", "nix-shell"},
                                  {"buildInputs", "/nix/store/0123456789abcdfghijklmnpqrsvwxyz-hello-2.12"},
                                  {"NIX_BUILD_CORES", "8"},
                                  {"NIX_BUILD_TOP", tmp},
                                  {"TMPDIR", tmp},
                                  {"TEMPDIR", tmp},
                                  {"TMP", tmp},
                                  {"TEMP", tmp}}) {
        shell.client.push_back(kv);
    }
    return shell;
}

}  // namespace

TEST(DIST005, S32_BuildsFromAPlainTerminalAndFromANixShellEachReuseTheirOwnEvaluation) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s32");
    auto plain = keptShell(dir.path, "FOO=bar\n");
    auto shell = inNixShell(plain, "a1");
    (void)discovered(plain);
    (void)discovered(shell);
    // Each evaluated once; the same derivation, dumped once.
    EXPECT_EQ(callsSince(plain, 0), (std::vector<std::string>{"nix-instantiate", "nix-shell", "nix-instantiate"}));
    EXPECT_EQ(filesIn(NixDerivationDir(plain.cache_dir, plain.root + "/shell.nix")).size(), 2u);
    // From the plain terminal, then the nix-shell, then the plain terminal
    // again: none runs nix-instantiate.
    for (const auto* s : {&plain, &shell, &plain, &shell, &plain}) (void)discovered(*s);
    EXPECT_EQ(callCount(plain), 3u);
}

TEST(DIST005, S33_AnotherNixShellSessionReusesTheEvaluationOfTheFirst) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s33");
    auto plain = keptShell(dir.path, "FOO=bar\n");
    (void)discovered(inNixShell(plain, "a1"));
    EXPECT_EQ(callCount(plain), 2u);
    // A second nix-shell, whose NIX_BUILD_TOP and TMPDIR differ.
    (void)discovered(inNixShell(plain, "b2"));
    EXPECT_EQ(callCount(plain), 2u) << "neither nix-instantiate nor nix-shell runs";
    EXPECT_EQ(filesIn(NixDerivationDir(plain.cache_dir, plain.root + "/shell.nix")).size(), 1u);
}

TEST(DIST005, S33_TheVariablesNixShellSetsForEachSessionAreLeftOut) {
    for (const char* name : {"NIX_BUILD_TOP", "TMPDIR", "TEMPDIR", "TMP", "TEMP"}) EXPECT_TRUE(NixSessionVariable(name)) << name;
    for (const char* name : {"IN_NIX_SHELL", "NIX_BUILD_CORES", "buildInputs", "name", "out", "NIX_STORE", "TMPDIR_X"}) {
        EXPECT_FALSE(NixSessionVariable(name)) << name;
    }
}

TEST(DIST005, S34_BuildingFromAnotherSystemdScopeReusesTheKeptEvaluation) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-s34");
    auto plain = keptShell(dir.path, "FOO=bar\n");
    auto inScope = [&](const std::string& id, const std::string& stream) {
        NixShell s = plain;
        std::erase_if(s.client, [](const auto& kv) { return kv.first == "INVOCATION_ID" || kv.first == "JOURNAL_STREAM"; });
        s.client.emplace_back("INVOCATION_ID", id);
        s.client.emplace_back("JOURNAL_STREAM", stream);
        return s;
    };
    (void)discovered(inScope("a1", "8:100"));
    EXPECT_EQ(callCount(plain), 2u);
    (void)discovered(inScope("b2", "8:200"));
    EXPECT_EQ(callCount(plain), 2u) << "nix-instantiate isn't run";
    EXPECT_EQ(filesIn(NixDerivationDir(plain.cache_dir, plain.root + "/shell.nix")).size(), 1u);
}

TEST(DIST005, S34_SystemdsPerScopeVariablesAreLeftOut) {
    for (const char* name : {"INVOCATION_ID", "JOURNAL_STREAM"}) EXPECT_TRUE(NixSessionVariable(name)) << name;
    for (const char* name : {"INVOCATION", "JOURNAL_STREAMS", "SYSTEMD_EXEC_PID_X"}) EXPECT_FALSE(NixSessionVariable(name)) << name;
}

TEST(DIST005, UpToEightEnvironmentsAreKeptForAShellFileAndTheLeastRecentlyUsedIsReplaced) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record nix-instantiate's reads here: " << *why;
    TempDir dir("dist005-lru");
    auto base = keptShell(dir.path, "FOO=bar\n");
    const std::string kept = NixDerivationDir(base.cache_dir, base.root + "/shell.nix");
    auto in = [&](int k) {
        NixShell s = base;
        s.client.emplace_back("JOLT_TEST_ENVIRONMENT", std::to_string(k));
        return s;
    };
    for (int k = 1; k <= 8; ++k) (void)discovered(in(k));
    EXPECT_EQ(callCount(base), 9u);  // 8 evaluations, one dump
    EXPECT_EQ(filesIn(kept).size(), 8u);
    // The first is used again, and is then the most recently used.
    (void)discovered(in(1));
    EXPECT_EQ(callCount(base), 9u);
    // A ninth environment replaces the least recently used, the second.
    (void)discovered(in(9));
    EXPECT_EQ(callCount(base), 10u);
    EXPECT_EQ(filesIn(kept).size(), 8u);
    for (int k : {1, 3, 4, 5, 6, 7, 8, 9}) (void)discovered(in(k));
    EXPECT_EQ(callCount(base), 10u) << "the other eight are kept";
    (void)discovered(in(2));
    EXPECT_EQ(callsSince(base, 10), (std::vector<std::string>{"nix-instantiate"}));
    EXPECT_EQ(filesIn(kept).size(), 8u);
    for (const auto& f : filesIn(kept)) EXPECT_FALSE(has(filepath::Base(f).str(), ".tmp")) << f;
}

// ---- DIST-005 rule 2: recording what a program reads (Linux)

TEST(DIST005, TheRecorderSeesWhatAProgramReadsListsAndLooksForAndDoesntFind) {
    if (auto why = noRecording()) GTEST_SKIP() << "can't record here: " << *why;
    TempDir dir("dist005-recorder");
    writeFile(dir.path + "/there.txt", "x\n");
    std::vector<jolt::sandbox::seccomp::PathUse> uses;
    auto record = [&](const jolt::sandbox::seccomp::PathUse& u) { uses.push_back(u); };
    const std::string prog = jolt::testing::HelperProgram();
    // Relative paths resolve from its working directory.
    auto run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "try-read", "missing.txt"}, dir.path, {{"PATH", processPath()}}, record);
    ASSERT_TRUE(run.recorded) << run.why;
    ASSERT_TRUE(run.out) << run.err;
    EXPECT_TRUE(has(*run.out, "error:")) << *run.out;
    run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "read", "there.txt"}, dir.path, {{"PATH", processPath()}}, record);
    ASSERT_TRUE(run.recorded) << run.why;
    EXPECT_EQ(run.out, "x\n");
    run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "try-list", dir.path + "/nodir"}, "/", {{"PATH", processPath()}}, record);
    run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "write", dir.path + "/new.txt", "y"}, "/", {{"PATH", processPath()}}, record);
    ASSERT_TRUE(run.recorded) << run.why;
    auto used = [&](const std::string& p, bool changes) {
        return std::any_of(uses.begin(), uses.end(), [&](const auto& u) { return u.path == p && u.changes == changes && !u.lists; });
    };
    auto listed = [&](const std::string& p) {
        return std::any_of(uses.begin(), uses.end(), [&](const auto& u) { return u.path == p && u.lists && !u.changes; });
    };
    EXPECT_TRUE(used(dir.path + "/missing.txt", false));
    EXPECT_TRUE(used(dir.path + "/there.txt", false));
    EXPECT_TRUE(used(dir.path + "/nodir", false));
    EXPECT_TRUE(used(dir.path + "/new.txt", true));
    // Only a directory whose entries it read (getdents64) is listed, by its
    // path with its links resolved; one it only examined isn't.
    EXPECT_FALSE(listed(dir.path + "/nodir"));
    EXPECT_FALSE(listed(canonical(dir.path)));
    run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "try-list", dir.path}, "/", {{"PATH", processPath()}}, record);
    ASSERT_TRUE(run.recorded) << run.why;
    EXPECT_EQ(run.out, "2 entries\n");
    EXPECT_TRUE(listed(canonical(dir.path)));
    // The program it ran, and what it printed and how it exited, as without it.
    EXPECT_TRUE(used(prog, false));
    run = jolt::sandbox::RunRecording(prog, {jolt::testing::helperArg, "exit", "out", "err", "3"}, "/", {{"PATH", processPath()}}, record);
    EXPECT_TRUE(run.recorded) << run.why;
    EXPECT_FALSE(run.out);
    EXPECT_EQ(run.status >> 8, 3);
    EXPECT_EQ(run.failed, "out\n");
    EXPECT_EQ(run.err, "err\n");
}

TEST(DIST005, AMissingShellFileIsAnErrorNamingIt) {
    TempDir dir("dist005-nofile");
    auto shell = fakeShell(dir.path, "FOO=bar\n");
    shell.file = "nix/missing.nix";
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "nix/missing.nix")) << e;
    EXPECT_TRUE(has(e, "doesn't exist")) << e;
    EXPECT_TRUE(jolt::testing::FakeNixCalls(shell.root + "/nix/missing.nix").empty());
}

TEST(DIST005, AMissingNixProgramIsAnErrorNamingIt) {
    for (const char* missing : {"nix-instantiate", "nix-shell", "nix-store"}) {
        TempDir dir(std::string("dist005-missing-") + missing);
        auto shell = fakeShell(dir.path, "FOO=bar\n");
        ASSERT_FALSE(os::Remove(dir.path + "/bin/" + missing));
        auto e = errorOf(DiscoverNixEnvironment(shell));
        EXPECT_TRUE(has(e, "shell.nix")) << e;
        EXPECT_TRUE(has(e, std::string(missing) + ", which wasn't found on PATH")) << e;
        // None of them runs.
        EXPECT_TRUE(jolt::testing::FakeNixCalls(shell.root + "/shell.nix").empty()) << missing;
    }
}

TEST(DIST005, AFailingNixInstantiateIsAnErrorNamingItsExitStatusAndFirstLine) {
    TempDir dir("dist005-instantiate");
    auto shell = fakeShell(dir.path, "fail-instantiate undefined variable 'nonexistent'\n");
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "shell.nix")) << e;
    EXPECT_TRUE(has(e, "nix-instantiate exited with status 1: error: undefined variable 'nonexistent'")) << e;
    EXPECT_FALSE(has(e, "second line")) << e;
    EXPECT_EQ(jolt::testing::FakeNixCalls(shell.root + "/shell.nix"), (std::vector<std::string>{"nix-instantiate"}));
}

TEST(DIST005, S17_ANixShellThatCantBeBuiltIsAnErrorNamingItsExitStatusAndFirstLine) {
    TempDir dir("dist005-s17");
    auto shell = fakeShell(dir.path, "fail builder for '/nix/store/x-broken.drv' failed with exit code 2\n");
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "shell.nix")) << e;
    EXPECT_TRUE(has(e, "nix-shell exited with status 1: error: builder for '/nix/store/x-broken.drv' failed with exit code 2")) << e;
    EXPECT_FALSE(has(e, "second line")) << e;
    // Nothing is kept for the next build.
    EXPECT_FALSE(!os::Stat(shell.cache_dir + "/nix-shells").second && !filesIn(shell.cache_dir + "/nix-shells").empty());
}

TEST(DIST005, TheNixProgramsRunWithTheClientsEnvironmentInTheWorkspaceRoot) {
    TempDir dir("dist005-clientenv");
    // inherit: the variables of the environment nix-shell runs in, which is
    // the client's alone, not this process's.
    auto shell = fakeShell(dir.path, "inherit\n");
    shell.client.emplace_back("JOLT_CLIENT_ONLY", "yes");
    ASSERT_FALSE(os::Setenv("JOLT_PROCESS_ONLY", "yes"));
    auto got = DiscoverNixEnvironment(shell);
    (void)os::Unsetenv("JOLT_PROCESS_ONLY");
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    const auto& e = std::get<NixEnvironment>(got);
    EXPECT_EQ(e.Variable("JOLT_CLIENT_ONLY"), "yes");
    EXPECT_FALSE(e.Variable("JOLT_PROCESS_ONLY"));
    // Its PATH is the client's, without the fake programs' directory.
    EXPECT_EQ(e.Variable("PATH"), "");
    for (const auto& [k, v] : e.variables) EXPECT_FALSE(k == "HOME" || k == "TERM" || k == "USER") << k;
}

// ---- DIST-005, IDENT-001: a store closure is kept per machine, under its roots

namespace {

// A closure query that counts its calls.
struct CountedQuery {
    int calls = 0;
    StoreClosure closure;
    std::function<std::variant<StoreClosure, std::string>()> fn() {
        return [this]() -> std::variant<StoreClosure, std::string> {
            ++calls;
            return closure;
        };
    }
};

const std::string glibcPath = "/nix/store/0aaaabcdefghijklmnopqrstuvwxyz12-glibc-2.40";
const std::set<std::string> someRoots = {cmakePath, glibcPath};

StoreClosure someClosure() { return StoreClosure{{glibcPath, cmakePath}, {1000, 2000}}; }


}  // namespace

TEST(DIST005, TheClosureOfTheSameRootsIsKeptAndReused) {
    TempDir dir("dist005-closure-hit");
    CountedQuery q;
    q.closure = someClosure();
    auto first = CachedStoreClosure(dir.path, someRoots, true, q.fn());
    ASSERT_TRUE(std::holds_alternative<StoreClosure>(first)) << std::get<std::string>(first);
    EXPECT_EQ(std::get<StoreClosure>(first), someClosure());
    EXPECT_EQ(q.calls, 1);
    ASSERT_EQ(filesIn(dir.path + "/nix-closures").size(), 1u);
    // Again: read from the local cache, without asking nix-store.
    for (int k = 0; k < 2; ++k) {
        auto again = CachedStoreClosure(dir.path, someRoots, true, q.fn());
        ASSERT_TRUE(std::holds_alternative<StoreClosure>(again));
        EXPECT_EQ(std::get<StoreClosure>(again), someClosure());
    }
    EXPECT_EQ(q.calls, 1);
    // A closure without sizes, as a Nix toolchain asks for one.
    CountedQuery paths;
    paths.closure = StoreClosure{someClosure().paths, {}};
    for (int k = 0; k < 2; ++k) {
        auto got = CachedStoreClosure(dir.path, someRoots, false, paths.fn());
        ASSERT_TRUE(std::holds_alternative<StoreClosure>(got));
        EXPECT_EQ(std::get<StoreClosure>(got), paths.closure);
    }
    EXPECT_EQ(paths.calls, 1);
}

TEST(DIST005, OtherRootsOrSizesAreAnotherClosure) {
    TempDir dir("dist005-closure-miss");
    CountedQuery q;
    q.closure = someClosure();
    (void)CachedStoreClosure(dir.path, someRoots, true, q.fn());
    // Another root, as when a store path a variable names appears or goes.
    auto more = someRoots;
    more.insert("/nix/store/1bbbbcdefghijklmnopqrstuvwxyz12-ninja-1.12");
    (void)CachedStoreClosure(dir.path, more, true, q.fn());
    EXPECT_EQ(q.calls, 2);
    std::set<std::string> fewer = {cmakePath};
    (void)CachedStoreClosure(dir.path, fewer, true, q.fn());
    EXPECT_EQ(q.calls, 3);
    // The same roots without sizes: another entry, not the one with them.
    CountedQuery paths;
    paths.closure = StoreClosure{someClosure().paths, {}};
    (void)CachedStoreClosure(dir.path, someRoots, false, paths.fn());
    EXPECT_EQ(paths.calls, 1);
    // Each is kept.
    (void)CachedStoreClosure(dir.path, more, true, q.fn());
    (void)CachedStoreClosure(dir.path, fewer, true, q.fn());
    EXPECT_EQ(q.calls, 3);
}

TEST(DIST005, ADamagedClosureEntryIsAskedForAgainAndReplaced) {
    TempDir dir("dist005-closure-corrupt");
    CountedQuery q;
    q.closure = someClosure();
    (void)CachedStoreClosure(dir.path, someRoots, true, q.fn());
    auto files = filesIn(dir.path + "/nix-closures");
    ASSERT_EQ(files.size(), 1u);
    std::string kept;
    {
        auto [data, err] = os::ReadFile(files[0]);
        ASSERT_FALSE(err);
        kept = std::string(gopp::asStringView(data));
    }
    // Garbage, an entry cut short, a size that isn't a number, an empty file.
    std::string badSize = kept;
    ASSERT_NE(badSize.find(" 1000\n"), std::string::npos) << kept;
    badSize.replace(badSize.find(" 1000\n"), 6, " 1x00\n");
    for (const std::string& damaged : {std::string("garbage"), kept.substr(0, kept.size() - 5), badSize, std::string()}) {
        ASSERT_FALSE(os::WriteFile(files[0], damaged, 0666));
        int before = q.calls;
        auto got = CachedStoreClosure(dir.path, someRoots, true, q.fn());
        ASSERT_TRUE(std::holds_alternative<StoreClosure>(got));
        EXPECT_EQ(std::get<StoreClosure>(got), someClosure());
        EXPECT_EQ(q.calls, before + 1) << "asked for again after " << damaged.size() << " bytes";
        // Replaced: the next one is read from it.
        (void)CachedStoreClosure(dir.path, someRoots, true, q.fn());
        EXPECT_EQ(q.calls, before + 1);
    }
    // No temporary files are left beside it.
    EXPECT_EQ(filesIn(dir.path + "/nix-closures").size(), 1u);
}

TEST(DIST005, AFailedClosureQueryIsntKept) {
    TempDir dir("dist005-closure-error");
    int calls = 0;
    auto failing = [&]() -> std::variant<StoreClosure, std::string> {
        ++calls;
        return std::string("the build's Nix environment needs nix-store --query --requisites, which exited with status 1: error");
    };
    for (int k = 0; k < 2; ++k) {
        auto got = CachedStoreClosure(dir.path, someRoots, true, failing);
        ASSERT_TRUE(std::holds_alternative<std::string>(got));
        EXPECT_TRUE(has(std::get<std::string>(got), "exited with status 1")) << std::get<std::string>(got);
    }
    EXPECT_EQ(calls, 2);
    EXPECT_TRUE(filesIn(dir.path + "/nix-closures").empty());
    // Without a local cache directory nothing is kept either.
    CountedQuery q;
    q.closure = someClosure();
    (void)CachedStoreClosure(std::string(), someRoots, true, q.fn());
    (void)CachedStoreClosure(std::string(), someRoots, true, q.fn());
    EXPECT_EQ(q.calls, 2);
}

TEST(DIST005, AnEnvironmentsClosureIsKeptInTheLocalCache) {
    // The machine's nix-store, with a store path of this machine.
    const std::string path = processPath();
    auto sh = FindOnPath("sh", path);
    if (!sh || !canonical(*sh).starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    auto nixStore = FindOnPath("nix-store", path);
    if (!nixStore) GTEST_SKIP() << "nix-store isn't on PATH";
    std::string real = canonical(*sh);
    std::string top = real.substr(0, real.find('/', 11));
    TempDir dir("dist005-closure-env");
    // Variables of their own, so that this process hasn't computed it.
    EnvVars vars = {{"PATH", top + "/bin"}, {"JOLT_TEST", dir.path}};
    auto first = NixEnvironmentOf(vars, {{"PATH", filepath::Dir(*nixStore).str()}}, "linux", "amd64", "the build's Nix environment", dir.path);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(first)) << std::get<std::string>(first);
    ASSERT_EQ(filesIn(dir.path + "/nix-closures").size(), 1u);
    // Variables naming the same store path, with a nix-store that fails if
    // it runs: the closure and its sizes come from the local cache.
    EnvVars other = {{"PATH", top + "/bin"}, {"JOLT_TEST", dir.path + "-2"}};
    TempDir failing("dist005-closure-env-failing");
    ASSERT_FALSE(os::Symlink(std::string(jolt::testing::HelperProgram()), failing.path + "/nix-store"));
    auto second = NixEnvironmentOf(other, {{"PATH", failing.path}}, "linux", "amd64", "the build's Nix environment", dir.path);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(second)) << std::get<std::string>(second);
    EXPECT_EQ(std::get<NixEnvironment>(second).closure, std::get<NixEnvironment>(first).closure);
}

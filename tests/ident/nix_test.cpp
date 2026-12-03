// Toolchains from a Nix shell (CXX-005): the parts that don't need Nix.
#include "ident/nix.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>

#include <unistd.h>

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

namespace fs = std::filesystem;

const std::string cmakePath = "/nix/store/9w3fk2abcdefghijklmnopqrstuvwxyz-cmake-3.30.5";

// A directory of its own for a test, removed when it ends.
struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name) {
        const char* home = std::getenv("HOME");
        path = fs::path(home ? home : ".") / ".cache" / "jolt-tests" / std::format("{}-{}", name, ::getpid());
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeFile(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

// A Nix shell of a workspace in dir/ws, with the fake Nix programs of the
// test program (tests/sandbox/helper.hpp) in dir/bin, and nix-store if
// nixStore: the machine's, or else the fake one that fails, which a shell
// whose variables name no store path never runs.
NixShell fakeShell(const fs::path& dir, const std::string& text, bool nixStore = true) {
    jolt::testing::FakeNixPrograms(dir / "bin");
    if (nixStore) {
        auto real = jolt::testing::OnPath("nix-store");
        std::error_code ec;
        fs::create_symlink(real ? *real : jolt::testing::HelperProgram(), dir / "bin" / "nix-store", ec);
    }
    writeFile(dir / "ws" / "shell.nix", text);
    NixShell s;
    s.root = dir / "ws";
    s.file = "shell.nix";
    s.client = {{"PATH", (dir / "bin").string()}, {"HOME", "/home/user"}, {"TERM", "xterm"}, {"USER", "user"}};
    s.cache_dir = dir / "cache";
    s.os = "linux";
    s.arch = "amd64";
    return s;
}

std::string errorOf(const std::variant<NixEnvironment, std::string>& got) {
    if (auto* e = std::get_if<std::string>(&got)) return *e;
    ADD_FAILURE() << "expected an error: never a build without its Nix environment";
    return {};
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
    for (const char* v : {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "USER", "LOGNAME", "SystemRoot", "NUMBER_OF_PROCESSORS"}) {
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
    std::error_code ec;
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    if (!sh || !fs::canonical(*sh, ec).string().starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    std::string real = fs::canonical(*sh, ec).string();
    std::string name = real.substr(11, real.find('/', 11) - 11);
    NixEnvironment e;
    e.closure = {{name, 1}};
    // Through a link outside the store, as /bin/sh or a profile's bin.
    fs::path link = fs::temp_directory_path() / std::format("jolt-dist005-sh-{}", ::getpid());
    fs::remove(link, ec);
    fs::create_symlink(*sh, link);
    auto id = e.Identify(link);
    fs::remove(link, ec);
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
    std::error_code ec;
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    if (!sh || !fs::canonical(*sh, ec).string().starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    std::string real = fs::canonical(*sh, ec).string();
    std::string top = real.substr(0, real.find('/', 11));
    // nix-store comes from the client's PATH, not the environment's
    // (DIST-005).
    auto nixStore = FindOnPath("nix-store", path ? path : "");
    if (!nixStore) GTEST_SKIP() << "nix-store isn't on PATH";
    std::string exported = top + "/bin";
    auto got = NixEnvironmentOf({{"PATH", exported}}, {{"PATH", fs::path(*nixStore).parent_path().string()}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    const auto& e = std::get<NixEnvironment>(got);
    EXPECT_TRUE(e.Holds(fs::path(top).filename().string()));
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

TEST(DIST005, S13_ANixStoreThatFailsIsAnErrorNamingItsExitStatusAndOutput) {
    // A nix-store that fails: the test program, which as "nix-store" prints
    // two lines to stderr and exits with 3 (tests/sandbox/helper.hpp).
    TempDir dir("dist005-s13");
    fs::create_symlink(jolt::testing::HelperProgram(), dir.path / "nix-store");
    // A variable that names a store path, so that there is a closure to ask
    // for: any store path of this machine.
    std::error_code ec;
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    std::string real = sh ? fs::canonical(*sh, ec).string() : std::string();
    if (!real.starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    auto got = NixEnvironmentOf({{"SHELL", real}}, {{"PATH", dir.path.string()}}, "linux", "amd64");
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
    EXPECT_EQ(jolt::testing::FakeNixCalls(fs::path(shell.root) / "shell.nix"), (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
}

TEST(DIST005, AShellHooksOutputIsntPartOfTheVariables) {
    TempDir dir("dist005-hook");
    auto shell = fakeShell(dir.path, "echo Welcome to the shell\necho NOTE=this is a greeting\nFOO=bar\n");
    auto got = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(got)) << std::get<std::string>(got);
    EXPECT_EQ(std::get<NixEnvironment>(got).variables, (EnvVars{{"FOO", "bar"}}));
}

TEST(DIST005, S16_TheDumpIsKeptInTheLocalCacheUnderTheDerivationPath) {
    TempDir dir("dist005-s16");
    auto shell = fakeShell(dir.path, "import common.nix\nFOO=bar\n");
    writeFile(fs::path(shell.root) / "common.nix", "COMMON=1\n");
    fs::path shellFile = fs::path(shell.root) / "shell.nix";
    auto first = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(first)) << std::get<std::string>(first);
    // One file in <cache>/nix-shells, named by the derivation path.
    std::vector<fs::path> dumps;
    for (const auto& f : fs::directory_iterator(fs::path(shell.cache_dir) / "nix-shells")) dumps.push_back(f.path());
    ASSERT_EQ(dumps.size(), 1u);
    // While the derivation path is the same, only nix-instantiate runs.
    for (int k = 0; k < 2; ++k) {
        auto again = DiscoverNixEnvironment(shell);
        ASSERT_TRUE(std::holds_alternative<NixEnvironment>(again)) << std::get<std::string>(again);
        EXPECT_EQ(std::get<NixEnvironment>(again).variables, std::get<NixEnvironment>(first).variables);
    }
    EXPECT_EQ(jolt::testing::FakeNixCalls(shellFile), (std::vector<std::string>{"nix-instantiate", "nix-shell", "nix-instantiate", "nix-instantiate"}));
    // A file the shell imports changes its derivation path: dumped again.
    writeFile(fs::path(shell.root) / "common.nix", "COMMON=2\n");
    auto changed = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(changed)) << std::get<std::string>(changed);
    EXPECT_EQ(std::get<NixEnvironment>(changed).Variable("COMMON"), "2");
    EXPECT_EQ(jolt::testing::FakeNixCalls(shellFile).back(), "nix-shell");
    // A damaged dump is dumped again rather than read.
    fs::remove_all(fs::path(shell.cache_dir) / "nix-shells");
    writeFile(fs::path(shell.root) / "common.nix", "COMMON=1\n");
    auto rewritten = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(rewritten));
    for (const auto& f : fs::directory_iterator(fs::path(shell.cache_dir) / "nix-shells")) std::ofstream(f.path(), std::ios::trunc) << "garbage";
    auto calls = jolt::testing::FakeNixCalls(shellFile).size();
    auto reread = DiscoverNixEnvironment(shell);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(reread)) << std::get<std::string>(reread);
    EXPECT_EQ(std::get<NixEnvironment>(reread).Variable("COMMON"), "1");
    auto after = jolt::testing::FakeNixCalls(shellFile);
    EXPECT_EQ(std::vector<std::string>(after.begin() + static_cast<std::ptrdiff_t>(calls), after.end()),
              (std::vector<std::string>{"nix-instantiate", "nix-shell"}));
    // No temporary files are left beside the dumps.
    std::size_t files = 0;
    for (const auto& f : fs::directory_iterator(fs::path(shell.cache_dir) / "nix-shells")) {
        ++files;
        EXPECT_FALSE(has(f.path().filename().string(), ".tmp")) << f.path();
    }
    EXPECT_EQ(files, 1u);
}

TEST(DIST005, AMissingShellFileIsAnErrorNamingIt) {
    TempDir dir("dist005-nofile");
    auto shell = fakeShell(dir.path, "FOO=bar\n");
    shell.file = "nix/missing.nix";
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "nix/missing.nix")) << e;
    EXPECT_TRUE(has(e, "doesn't exist")) << e;
    EXPECT_TRUE(jolt::testing::FakeNixCalls(fs::path(shell.root) / "nix/missing.nix").empty());
}

TEST(DIST005, AMissingNixProgramIsAnErrorNamingIt) {
    for (const char* missing : {"nix-instantiate", "nix-shell", "nix-store"}) {
        TempDir dir(std::string("dist005-missing-") + missing);
        auto shell = fakeShell(dir.path, "FOO=bar\n");
        fs::remove(dir.path / "bin" / missing);
        auto e = errorOf(DiscoverNixEnvironment(shell));
        EXPECT_TRUE(has(e, "shell.nix")) << e;
        EXPECT_TRUE(has(e, std::string(missing) + ", which wasn't found on PATH")) << e;
        // None of them runs.
        EXPECT_TRUE(jolt::testing::FakeNixCalls(fs::path(shell.root) / "shell.nix").empty()) << missing;
    }
}

TEST(DIST005, AFailingNixInstantiateIsAnErrorNamingItsExitStatusAndFirstLine) {
    TempDir dir("dist005-instantiate");
    auto shell = fakeShell(dir.path, "fail-instantiate undefined variable 'nonexistent'\n");
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "shell.nix")) << e;
    EXPECT_TRUE(has(e, "nix-instantiate exited with status 1: error: undefined variable 'nonexistent'")) << e;
    EXPECT_FALSE(has(e, "second line")) << e;
    EXPECT_EQ(jolt::testing::FakeNixCalls(fs::path(shell.root) / "shell.nix"), (std::vector<std::string>{"nix-instantiate"}));
}

TEST(DIST005, S17_ANixShellThatCantBeBuiltIsAnErrorNamingItsExitStatusAndFirstLine) {
    TempDir dir("dist005-s17");
    auto shell = fakeShell(dir.path, "fail builder for '/nix/store/x-broken.drv' failed with exit code 2\n");
    auto e = errorOf(DiscoverNixEnvironment(shell));
    EXPECT_TRUE(has(e, "shell.nix")) << e;
    EXPECT_TRUE(has(e, "nix-shell exited with status 1: error: builder for '/nix/store/x-broken.drv' failed with exit code 2")) << e;
    EXPECT_FALSE(has(e, "second line")) << e;
    // Nothing is kept for the next build.
    std::error_code ec;
    EXPECT_FALSE(fs::exists(fs::path(shell.cache_dir) / "nix-shells", ec) && !fs::is_empty(fs::path(shell.cache_dir) / "nix-shells", ec));
}

TEST(DIST005, TheNixProgramsRunWithTheClientsEnvironmentInTheWorkspaceRoot) {
    TempDir dir("dist005-clientenv");
    // inherit: the variables of the environment nix-shell runs in, which is
    // the client's alone, not this process's.
    auto shell = fakeShell(dir.path, "inherit\n");
    shell.client.emplace_back("JOLT_CLIENT_ONLY", "yes");
    ::setenv("JOLT_PROCESS_ONLY", "yes", 1);
    auto got = DiscoverNixEnvironment(shell);
    ::unsetenv("JOLT_PROCESS_ONLY");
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

std::vector<fs::path> filesIn(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) out.push_back(it->path());
    return out;
}

}  // namespace

TEST(DIST005, TheClosureOfTheSameRootsIsKeptAndReused) {
    TempDir dir("dist005-closure-hit");
    CountedQuery q;
    q.closure = someClosure();
    auto first = CachedStoreClosure(dir.path, someRoots, true, q.fn());
    ASSERT_TRUE(std::holds_alternative<StoreClosure>(first)) << std::get<std::string>(first);
    EXPECT_EQ(std::get<StoreClosure>(first), someClosure());
    EXPECT_EQ(q.calls, 1);
    ASSERT_EQ(filesIn(dir.path / "nix-closures").size(), 1u);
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
    auto files = filesIn(dir.path / "nix-closures");
    ASSERT_EQ(files.size(), 1u);
    std::string kept;
    {
        std::ifstream f(files[0], std::ios::binary);
        kept.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    // Garbage, an entry cut short, a size that isn't a number, an empty file.
    std::string badSize = kept;
    ASSERT_NE(badSize.find(" 1000\n"), std::string::npos) << kept;
    badSize.replace(badSize.find(" 1000\n"), 6, " 1x00\n");
    for (const std::string& damaged : {std::string("garbage"), kept.substr(0, kept.size() - 5), badSize, std::string()}) {
        std::ofstream(files[0], std::ios::binary | std::ios::trunc) << damaged;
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
    EXPECT_EQ(filesIn(dir.path / "nix-closures").size(), 1u);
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
    EXPECT_TRUE(filesIn(dir.path / "nix-closures").empty());
    // Without a local cache directory nothing is kept either.
    CountedQuery q;
    q.closure = someClosure();
    (void)CachedStoreClosure(fs::path(), someRoots, true, q.fn());
    (void)CachedStoreClosure(fs::path(), someRoots, true, q.fn());
    EXPECT_EQ(q.calls, 2);
}

TEST(DIST005, AnEnvironmentsClosureIsKeptInTheLocalCache) {
    // The machine's nix-store, with a store path of this machine.
    std::error_code ec;
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    if (!sh || !fs::canonical(*sh, ec).string().starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    auto nixStore = FindOnPath("nix-store", path ? path : "");
    if (!nixStore) GTEST_SKIP() << "nix-store isn't on PATH";
    std::string real = fs::canonical(*sh, ec).string();
    std::string top = real.substr(0, real.find('/', 11));
    TempDir dir("dist005-closure-env");
    // Variables of their own, so that this process hasn't computed it.
    EnvVars vars = {{"PATH", top + "/bin"}, {"JOLT_TEST", dir.path.string()}};
    auto first = NixEnvironmentOf(vars, {{"PATH", fs::path(*nixStore).parent_path().string()}}, "linux", "amd64", "the build's Nix environment", dir.path);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(first)) << std::get<std::string>(first);
    ASSERT_EQ(filesIn(dir.path / "nix-closures").size(), 1u);
    // Variables naming the same store path, with a nix-store that fails if
    // it runs: the closure and its sizes come from the local cache.
    EnvVars other = {{"PATH", top + "/bin"}, {"JOLT_TEST", dir.path.string() + "-2"}};
    TempDir failing("dist005-closure-env-failing");
    fs::create_symlink(jolt::testing::HelperProgram(), failing.path / "nix-store");
    auto second = NixEnvironmentOf(other, {{"PATH", failing.path.string()}}, "linux", "amd64", "the build's Nix environment", dir.path);
    ASSERT_TRUE(std::holds_alternative<NixEnvironment>(second)) << std::get<std::string>(second);
    EXPECT_EQ(std::get<NixEnvironment>(second).closure, std::get<NixEnvironment>(first).closure);
}

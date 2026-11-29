// Toolchains from a Nix shell (CXX-005): the parts that don't need Nix.
#include "ident/nix.hpp"
#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>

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
    EXPECT_EQ(NixLibraryDirs(nix), (std::vector<std::filesystem::path>{"/nix/store/a/lib", "/nix/store/b/lib"}));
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

const std::string cmakePath = "/nix/store/9w3fk2abcdefghijklmnopqrstuvwxyz-cmake-3.30.5";

}  // namespace

TEST(DIST005, S08_VariablesTheSandboxSetsArentExported) {
    EnvVars shell = {{"PATH", cmakePath + "/bin:/usr/bin"},
                     {"NIX_CFLAGS_COMPILE", "-isystem " + cmakePath + "/include"},
                     {"NIX_HARDENING_ENABLE", "fortify"},
                     {"IN_NIX_SHELL", "impure"},
                     {"HOME", "/nix/store/9w3fk2abcdefghijklmnopqrstuvwxyz-home"},  // names a store path, but the sandbox sets it
                     {"TMPDIR", "/tmp/nix-shell-1"},
                     {"TEMP", "/tmp/nix-shell-1"},
                     {"LANG", "en_US.UTF-8"},
                     {"TERM", "xterm"},
                     {"PKG_CONFIG_PATH", "/opt/lib/pkgconfig"},
                     {"CMAKE_PREFIX_PATH", cmakePath}};
    std::vector<std::string> names;
    for (const auto& [k, v] : NixShellVariables(shell)) names.push_back(k);
    EXPECT_EQ(names, (std::vector<std::string>{"CMAKE_PREFIX_PATH", "IN_NIX_SHELL", "NIX_CFLAGS_COMPILE", "NIX_HARDENING_ENABLE", "PATH",
                                                "PKG_CONFIG_PATH"}));
    for (const char* v : {"HOME", "USERPROFILE", "TMPDIR", "TEMP", "TMP", "LANG", "TZ", "USER", "LOGNAME", "SystemRoot", "NUMBER_OF_PROCESSORS"}) {
        EXPECT_TRUE(SandboxVariable(v)) << v;
    }
    EXPECT_FALSE(SandboxVariable("PATH"));
}

TEST(DIST005, WithoutInNixShellABuildHasNoNixEnvironment) {
    auto e = DiscoverNixEnvironment({{"PATH", cmakePath + "/bin"}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<std::optional<NixEnvironment>>(e));
    EXPECT_FALSE(std::get<std::optional<NixEnvironment>>(e));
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
    namespace fs = std::filesystem;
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

TEST(DIST005, ABuildInANixShellHasTheClosureOfItsStorePaths) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    if (!sh || !fs::canonical(*sh, ec).string().starts_with("/nix/store/")) GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    std::string real = fs::canonical(*sh, ec).string();
    std::string top = real.substr(0, real.find('/', 11));
    // nix-store must be on the client's PATH too (DIST-005).
    auto nixStore = FindOnPath("nix-store", path ? path : "");
    if (!nixStore) GTEST_SKIP() << "nix-store isn't on PATH";
    std::string exported = top + "/bin:" + nixStore->parent_path().string();
    auto got = DiscoverNixEnvironment({{"IN_NIX_SHELL", "impure"}, {"PATH", exported}, {"HOME", "/home/x"}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<std::optional<NixEnvironment>>(got)) << std::get<std::string>(got);
    const auto& e = std::get<std::optional<NixEnvironment>>(got);
    ASSERT_TRUE(e);
    EXPECT_TRUE(e->Holds(fs::path(top).filename().string()));
    EXPECT_GT(e->closure.size(), 1u) << "its requisites, such as its C library";
    for (const auto& p : e->closure) EXPECT_GT(p.nar_size, 0u) << p.name;
    EXPECT_TRUE(std::is_sorted(e->closure.begin(), e->closure.end(), [](const auto& a, const auto& b) { return a.name < b.name; }));
    EXPECT_EQ(e->Variable("PATH"), exported);
    EXPECT_FALSE(e->Variable("HOME"));
    EXPECT_EQ(e->os, "linux");
    EXPECT_EQ(e->identity, NixEnvironmentIdentity(*e));
}

// ---- DIST-005 S13: a Nix shell without a working nix-store fails the build

TEST(DIST005, S13_WithoutNixStoreOnPathTheNixEnvironmentIsAnErrorNamingNixStore) {
    auto got = DiscoverNixEnvironment({{"IN_NIX_SHELL", "impure"}, {"PATH", "/nonexistent-jolt-dist005"}}, "linux", "amd64");
    ASSERT_TRUE(std::holds_alternative<std::string>(got)) << "never a build without a Nix environment";
    const auto& e = std::get<std::string>(got);
    EXPECT_NE(e.find("nix-store"), std::string::npos) << e;
    EXPECT_NE(e.find("wasn't found"), std::string::npos) << e;
    EXPECT_NE(e.find("IN_NIX_SHELL"), std::string::npos) << e;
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
    namespace fs = std::filesystem;
    // A nix-store that fails: the test program, which as "nix-store" prints
    // two lines to stderr and exits with 3 (tests/sandbox/helper.hpp).
    fs::path dir = fs::temp_directory_path() / std::format("jolt-dist005-s13-{}", ::getpid());
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    fs::create_symlink(jolt::testing::HelperProgram(), dir / "nix-store");
    // A variable that names a store path, so that there is a closure to ask
    // for: any store path of this machine.
    const char* path = std::getenv("PATH");
    auto sh = FindOnPath("sh", path ? path : "");
    std::string real = sh ? fs::canonical(*sh, ec).string() : std::string();
    if (!real.starts_with("/nix/store/")) {
        fs::remove_all(dir, ec);
        GTEST_SKIP() << "sh isn't in a Nix store on this machine";
    }
    auto got = DiscoverNixEnvironment({{"IN_NIX_SHELL", "impure"}, {"PATH", dir.string()}, {"SHELL", real}}, "linux", "amd64");
    fs::remove_all(dir, ec);
    ASSERT_TRUE(std::holds_alternative<std::string>(got));
    const auto& e = std::get<std::string>(got);
    EXPECT_NE(e.find("nix-store --query --requisites"), std::string::npos) << e;
    EXPECT_NE(e.find("exited with status 3: error: fake nix-store failure"), std::string::npos) << e;
    EXPECT_EQ(e.find("second line"), std::string::npos) << e;
}

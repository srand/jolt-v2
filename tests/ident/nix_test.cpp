// Toolchains from a Nix shell (CXX-005): the parts that don't need Nix.
#include "ident/nix.hpp"

#include <gtest/gtest.h>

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

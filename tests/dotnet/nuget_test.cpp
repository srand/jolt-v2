// Unit tests of NuGet's versions, ranges and frameworks, the lock file,
// .nuspec files and package assets (DOTNET-001, DOTNET-002), and of the
// parts of the .NET helper (DOTNET-003).
#include "dotnet/nuget.hpp"
#include "dotnet/primitives.hpp"
#include "ident/dotnet.hpp"

#include <gtest/gtest.h>

using namespace jolt::dotnet;

namespace {

Version v(std::string_view s) {
    auto p = ParseVersion(s);
    EXPECT_TRUE(p) << s;
    return p.value_or(Version{});
}

Framework fw(std::string_view s) { return ParseFramework(s); }

}  // namespace

// DOTNET-001 rule 5: an entry is <id>/<version> with an exact version.
TEST(DOTNET001, S08_PackageEntriesNeedAnExactVersion) {
    auto ok = ParsePackageSpec("Serilog.Sinks.Console/6.0.0");
    ASSERT_TRUE(std::holds_alternative<PackageSpec>(ok));
    EXPECT_EQ(std::get<PackageSpec>(ok).id, "Serilog.Sinks.Console");
    EXPECT_EQ(std::get<PackageSpec>(ok).version, "6.0.0");
    for (const char* bad : {"Serilog/4.*", "Serilog/[4.0,5.0)", "Serilog", "/4.0.0", "Serilog/", "Serilog/4.0.0/x"}) {
        EXPECT_TRUE(std::holds_alternative<std::string>(ParsePackageSpec(bad))) << bad;
    }
    EXPECT_TRUE(ValidTargetFramework("net8.0"));
    EXPECT_TRUE(ValidTargetFramework("net5.0"));
    for (const char* bad : {"net48", "netstandard2.0", "net4.8", "net8", "net8.0-windows", "netcoreapp3.1"}) EXPECT_FALSE(ValidTargetFramework(bad)) << bad;
}

// DOTNET-002 rule 4: versions as NuGet compares and normalizes them.
TEST(DOTNET002, VersionsCompareAsNuGetComparesThem) {
    EXPECT_EQ(Normalize(v("1.0")), "1.0.0");
    EXPECT_EQ(Normalize(v("1.2.3.0")), "1.2.3");
    EXPECT_EQ(Normalize(v("1.2.3.4")), "1.2.3.4");
    EXPECT_EQ(Normalize(v("2.0.0-Beta.1+build")), "2.0.0-Beta.1");
    EXPECT_LT(Compare(v("1.9.0"), v("1.10.0")), 0);
    EXPECT_LT(Compare(v("2.0.0-beta"), v("2.0.0")), 0);
    EXPECT_EQ(Compare(v("2.0.0-BETA"), v("2.0.0-beta")), 0);
    EXPECT_LT(Compare(v("2.0.0-beta.2"), v("2.0.0-beta.10")), 0);
    EXPECT_EQ(Compare(v("1.0.0+a"), v("1.0.0+b")), 0);
    EXPECT_FALSE(ParseVersion("1.*"));
    EXPECT_FALSE(ParseVersion("[1.0,2.0)"));
}

TEST(DOTNET002, RangesAsNuGetWritesThem) {
    auto r = ParseRange("1.5.0");
    ASSERT_TRUE(r);
    EXPECT_EQ(FormatRange(*r), "[1.5.0, )");
    EXPECT_TRUE(Satisfies(*r, v("1.5.0")));
    EXPECT_TRUE(Satisfies(*r, v("9.0.0")));
    EXPECT_FALSE(Satisfies(*r, v("1.4.9")));
    r = ParseRange("[1.5.0, 1.8.0)");
    ASSERT_TRUE(r);
    EXPECT_EQ(FormatRange(*r), "[1.5.0, 1.8.0)");
    EXPECT_FALSE(Satisfies(*r, v("1.8.0")));
    EXPECT_TRUE(Satisfies(*r, v("1.7.9")));
    r = ParseRange("[1.0]");
    ASSERT_TRUE(r);
    EXPECT_EQ(FormatRange(*r), "[1.0.0]");
    r = ParseRange("(,2.0]");
    ASSERT_TRUE(r);
    EXPECT_EQ(FormatRange(*r), "(, 2.0.0]");
    EXPECT_FALSE(r->min);
}

// DOTNET-002 rule 3: the nearest compatible framework.
TEST(DOTNET002, TheNearestFrameworkAsNuGetChoosesIt) {
    const Framework net8 = fw("net8.0");
    std::vector<Framework> c = {fw("net462"), fw("netstandard2.0"), fw("net6.0"), fw("netstandard1.0")};
    ASSERT_TRUE(Nearest(net8, c));
    EXPECT_EQ(*Nearest(net8, c), 2u);
    c = {fw("netstandard1.0"), fw("netstandard2.0"), fw("netcoreapp3.1")};
    EXPECT_EQ(*Nearest(net8, c), 2u);
    c = {fw("netstandard1.0"), fw("netstandard2.1")};
    EXPECT_EQ(*Nearest(net8, c), 1u);
    c = {fw("net462"), fw("net9.0"), fw("net8.0-windows")};
    EXPECT_FALSE(Nearest(net8, c));
    // The long names of a .nuspec.
    c = {fw(".NETStandard2.0"), fw(".NETFramework4.6.2")};
    EXPECT_EQ(*Nearest(net8, c), 0u);
}

// DOTNET-001 rule 6, DOTNET-002 rule 7: the lock file, canonical.
TEST(DOTNET001, TheLockFileRoundTripsCanonically) {
    Lock l;
    l.target_framework = "net8.0";
    l.input_hash = InputHash({"Example.App/1.0.0"}, "net8.0");
    l.entries["Example.App/1.0.0"] = LockEntry{"Example.App", "1.0.0", "c2hhNTEy", {"Example.Util/1.5.0"}};
    l.entries["Example.Util/1.5.0"] = LockEntry{"Example.Util", "1.5.0", "dXRpbA==", {}};
    const std::string text = WriteLock(l);
    EXPECT_TRUE(text.ends_with("}\n"));
    EXPECT_NE(text.find("\n  \"input_hash\": "), std::string::npos) << text;
    auto back = ParseLock(text);
    ASSERT_TRUE(std::holds_alternative<Lock>(back)) << std::get<LockError>(back).message;
    EXPECT_EQ(WriteLock(std::get<Lock>(back)), text);
    EXPECT_EQ(Closure(std::get<Lock>(back), {"Example.App/1.0.0"}), (std::vector<std::string>{"Example.App/1.0.0", "Example.Util/1.5.0"}));
    ASSERT_NE(FindPackage(std::get<Lock>(back), "example.util"), nullptr);
    EXPECT_EQ(FindPackage(std::get<Lock>(back), "example.util")->Key(), "Example.Util/1.5.0");
    // The input hash ignores the order the packages are written in.
    EXPECT_EQ(InputHash({"B/1.0.0", "A/1.0.0"}, "net8.0"), InputHash({"A/1.0.0", "B/1.0.0"}, "net8.0"));
    EXPECT_NE(InputHash({"A/1.0.0"}, "net8.0"), InputHash({"A/1.0.0"}, "net9.0"));
}

// DOTNET-001 rule 7, DOTNET-001-S04: a missing, stale or invalid lock, or
// deps naming a key that isn't an entry, says to run jolt generate nuget.lock.
TEST(DOTNET001, S04_AMissingStaleOrInvalidLockSaysToLockAgain) {
    Lock l;
    l.target_framework = "net8.0";
    l.input_hash = InputHash({"A/1.0.0"}, "net8.0");
    l.entries["A/1.0.0"] = LockEntry{"A", "1.0.0", "x", {}};
    const std::string text = WriteLock(l);
    EXPECT_TRUE(std::holds_alternative<Lock>(CheckLock("net8", "rules/nuget.lock", text, {"A/1.0.0"}, "net8.0")));
    auto says = [](const std::variant<Lock, std::string>& r, const std::string& what) {
        ASSERT_TRUE(std::holds_alternative<std::string>(r));
        const std::string& e = std::get<std::string>(r);
        EXPECT_NE(e.find("rules/nuget.lock"), std::string::npos) << e;
        EXPECT_NE(e.find("\"net8\""), std::string::npos) << e;
        EXPECT_NE(e.find("run jolt generate nuget.lock net8"), std::string::npos) << e;
        EXPECT_NE(e.find(what), std::string::npos) << e;
    };
    says(CheckLock("net8", "rules/nuget.lock", std::nullopt, {"A/1.0.0"}, "net8.0"), "doesn't exist");
    says(CheckLock("net8", "rules/nuget.lock", text, {"A/1.1.0"}, "net8.0"), "stale");
    says(CheckLock("net8", "rules/nuget.lock", "{\n  \"version\": 1,\n", {"A/1.0.0"}, "net8.0"), "line");
    std::string v2 = text;
    v2.replace(v2.find("\"version\": 1"), 12, "\"version\": 2");
    says(CheckLock("net8", "rules/nuget.lock", v2, {"A/1.0.0"}, "net8.0"), "version");
    Lock dangling = l;
    dangling.entries["A/1.0.0"].deps = {"B/1.0.0"};
    says(CheckLock("net8", "rules/nuget.lock", WriteLock(dangling), {"A/1.0.0"}, "net8.0"), "B/1.0.0");
}

// DOTNET-002 rule 3: dependency groups, by the nearest framework, else the
// group without one.
TEST(DOTNET002, TheDependencyGroupOfTheNearestFramework) {
    const char* xml = R"xml(<?xml version="1.0" encoding="utf-8"?>
<package xmlns="http://schemas.microsoft.com/packaging/2013/05/nuspec.xsd">
  <metadata>
    <id>Example.App</id>
    <version>1.0.0</version>
    <!-- a comment -->
    <dependencies>
      <group targetFramework="net8.0">
        <dependency id="Example.Util" version="1.2.0" exclude="Build,Analyzers" />
        <dependency id="Example.Json" version="[2.0.0, )" />
      </group>
      <group targetFramework=".NETFramework4.6.2">
        <dependency id="Example.Legacy" version="1.0.0" />
      </group>
      <group>
        <dependency id="Example.Any" version="1.0.0" />
      </group>
    </dependencies>
  </metadata>
</package>
)xml";
    auto n = ParseNuspec(xml);
    ASSERT_TRUE(std::holds_alternative<Nuspec>(n)) << std::get<std::string>(n);
    EXPECT_EQ(std::get<Nuspec>(n).id, "Example.App");
    auto deps = DependenciesFor(std::get<Nuspec>(n), fw("net8.0"));
    ASSERT_EQ(deps.size(), 2u);
    EXPECT_EQ(deps[0].id, "Example.Util");
    EXPECT_EQ(deps[1].range, "[2.0.0, )");
    deps = DependenciesFor(std::get<Nuspec>(n), fw("net7.0"));
    ASSERT_EQ(deps.size(), 1u);
    EXPECT_EQ(deps[0].id, "Example.Any");
    // Dependencies outside any group.
    auto flat = ParseNuspec("<package><metadata><id>A</id><version>1.0</version><dependencies><dependency id=\"B\" version=\"2.0\"/></dependencies></metadata></package>");
    ASSERT_TRUE(std::holds_alternative<Nuspec>(flat));
    EXPECT_EQ(DependenciesFor(std::get<Nuspec>(flat), fw("net8.0")).size(), 1u);
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseNuspec("<package><metadata>")));
}

// DOTNET-002 rule 6, DOTNET-003 rule 4: a folder's assets for the nearest
// framework.
TEST(DOTNET003, TheAssetsOfTheNearestFramework) {
    std::vector<std::string> entries = {"lib/net6.0/Humanizer.dll", "lib/net6.0/Humanizer.xml", "lib/netstandard2.0/Humanizer.dll",
                                        "lib/netstandard1.0/Humanizer.dll", "Humanizer.Core.nuspec"};
    auto a = AssetsFor(entries, "lib", fw("net8.0"));
    ASSERT_TRUE(a);
    EXPECT_EQ(*a, (std::vector<std::string>{"lib/net6.0/Humanizer.dll"}));
    EXPECT_EQ(AssetFrameworks(entries, "lib"), (std::vector<std::string>{"net6.0", "netstandard1.0", "netstandard2.0"}));
    EXPECT_FALSE(AssetsFor({"lib/net462/Old.dll"}, "lib", fw("net8.0")));
    EXPECT_TRUE(AssetFrameworks({"analyzers/dotnet/cs/Gen.dll"}, "lib").empty());
    auto empty = AssetsFor({"lib/net8.0/_._"}, "lib", fw("net8.0"));
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->empty());
}

// DOTNET-003 rule 6: the runtime configuration and the launcher.
TEST(DOTNET003, TheRuntimeConfigurationAndTheLauncher) {
    const std::string rc = RuntimeConfig("net8.0");
    EXPECT_NE(rc.find("\"name\": \"Microsoft.NETCore.App\""), std::string::npos) << rc;
    EXPECT_NE(rc.find("\"version\": \"8.0.0\""), std::string::npos) << rc;
    EXPECT_NE(rc.find("\"tfm\": \"net8.0\""), std::string::npos) << rc;
    const std::string sh = Launcher("greeter", false);
    EXPECT_TRUE(sh.starts_with("#!/bin/sh\n"));
    // ../lib/<name>/ relative to the launcher (DSL-037 rule 10).
    EXPECT_NE(sh.find("\"$DOTNET_ROOT/dotnet\" \"$dir/../lib/greeter/greeter.dll\" \"$@\""), std::string::npos) << sh;
    EXPECT_NE(sh.find("exec dotnet \"$dir/../lib/greeter/greeter.dll\" \"$@\""), std::string::npos) << sh;
    const std::string cmd = Launcher("greeter", true);
    EXPECT_NE(cmd.find("%DOTNET_ROOT%\\dotnet.exe"), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("%~dp0..\\lib\\greeter\\greeter.dll"), std::string::npos) << cmd;
    EXPECT_EQ(ResponseFile({"-out:/a b/c.dll", "say \"hi\""}), "\"-out:/a b/c.dll\"\n\"say \\\"hi\\\"\"\n");
    EXPECT_EQ(AssemblyName("util/text"), "util.text");
}

// DOTNET-001 rules 1 to 3: the default target framework, and the
// identities a version, a framework and a lock change.
TEST(DOTNET001, S07_TheIdentityCoversTheSdkFrameworkAndLock) {
    EXPECT_EQ(jolt::ident::DefaultTargetFramework("8.0.404"), "net8.0");
    EXPECT_EQ(jolt::ident::DefaultTargetFramework("10.0.100-rc.1"), "net10.0");
    const auto a = jolt::ident::DotnetNixIdentity("8.0.404", "net8.0", {"/nix/store/a-dotnet"});
    EXPECT_NE(a, jolt::ident::DotnetNixIdentity("8.0.405", "net8.0", {"/nix/store/a-dotnet"}));
    EXPECT_NE(a, jolt::ident::DotnetNixIdentity("8.0.404", "net7.0", {"/nix/store/a-dotnet"}));
    EXPECT_NE(a, jolt::ident::DotnetNixIdentity("8.0.404", "net8.0", {"/nix/store/b-dotnet"}));
    EXPECT_NE(jolt::ident::DotnetPackagesIdentity(a, "lock 1"), jolt::ident::DotnetPackagesIdentity(a, "lock 2"));
    EXPECT_TRUE(jolt::ident::DotnetMachineVariable("DOTNET_ROOT"));
    EXPECT_TRUE(jolt::ident::DotnetMachineVariable("NUGET_PACKAGES"));
    EXPECT_TRUE(jolt::ident::DotnetMachineVariable("MSBuildSDKsPath"));
    EXPECT_TRUE(jolt::ident::DotnetMachineVariable("MSBUILDNOINPROCNODE"));
    EXPECT_FALSE(jolt::ident::DotnetMachineVariable("PATH"));
}

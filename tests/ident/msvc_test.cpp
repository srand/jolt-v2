// The search for an installed msvc and its Windows SDK with vswhere
// (CXX-009), on fake trees, on every OS: vswhere.exe and cl.exe are the
// test program (ident/msvc_fake.hpp).
#include "ident/msvc.hpp"
#include "ident/msvc_fake.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <algorithm>

#include <gtest/gtest.h>

using namespace jolt::ident;
using namespace jolt::testing;

namespace {

class MsvcSearchTest : public ::testing::Test {
protected:
    std::string base;
    std::optional<FakeMsvc> fake;
    std::string vs2022, vs2019;

    void SetUp() override {
        base = Join(TempDir(), "jolt-msvc-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        fake.emplace(base);
    }
    void TearDown() override { RemoveAll(base); }

    // The machine of S01: Visual Studio 2022 Build Tools (cl.exe 19.42.34436)
    // and Visual Studio 2019 (19.29.30154), both with the x64 tools, and the
    // Windows SDK 10.0.22621.0.
    void machineOfS01(const std::vector<std::string>& targets = {"x64"}) {
        fake->InstallVswhere();
        vs2019 = fake->Install("Microsoft Visual Studio/2019/Community", "14.29.30133", "19.29.30154", targets);
        vs2022 = fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436", targets);
        fake->Sdk("10.0.22621.0");
    }
    static std::string error(const std::variant<ToolchainSpec, std::string>& r) {
        if (auto* e = std::get_if<std::string>(&r)) return *e;
        return {};
    }
};

}  // namespace

TEST(CXX009, TheArchitecturesAreTheMsvcToolsNames) {
    EXPECT_EQ(MsvcArchName("amd64"), "x64");
    EXPECT_EQ(MsvcArchName("386"), "x86");
    EXPECT_EQ(MsvcArchName("arm64"), "arm64");
    EXPECT_EQ(MsvcArchName("riscv64"), "");
}

TEST(CXX009, VswhereIsRunFromProgramFilesWithTheRequiredComponent) {
    EXPECT_EQ(VswherePath("C:/Program Files (x86)"), "C:/Program Files (x86)/Microsoft Visual Studio/Installer/vswhere.exe");
    std::string args;
    for (const auto& a : VswhereArgs()) args += (args.empty() ? "" : " ") + a;
    EXPECT_EQ(args, "-products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json -utf8");
}

TEST(CXX009, VswheresJsonListsEachInstallationPath) {
    auto r = ParseVswhere(R"([
  {"instanceId": "a", "installationPath": "C:\\Program Files\\Microsoft Visual Studio\\2022\\BuildTools", "catalog": {"productDisplayVersion": "17.12"}},
  {"instanceId": "b"},
  {"instanceId": "c", "installationPath": "D:\\VS\\2019"}
])");
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<std::vector<std::string>>(r), (std::vector<std::string>{"C:/Program Files/Microsoft Visual Studio/2022/BuildTools", "D:/VS/2019"}));
    EXPECT_TRUE(std::get<std::vector<std::string>>(ParseVswhere("[]")).empty());
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseVswhere("not json")));
    EXPECT_TRUE(std::holds_alternative<std::string>(ParseVswhere("{\"installationPath\": \"C:\\\\VS\"}")));
}

TEST(CXX009, ClsVersionIsTheOneItsBannerReports) {
    EXPECT_EQ(ClVersionOf("Microsoft (R) C/C++ Optimizing Compiler Version 19.42.34436 for x64\r\nCopyright (C) Microsoft Corporation.  All rights "
                          "reserved.\r\n\r\nusage: cl [ option... ] filename... [ /link linkoption... ]\r\n"),
              "19.42.34436");
    EXPECT_EQ(ClVersionOf("Compilateur d'optimisation Microsoft (R) C/C++ version 19.29.30154 pour x86\n"), "19.29.30154");
    EXPECT_EQ(ClVersionOf("Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207.1 for ARM64\n"), "19.44.35207.1");
    EXPECT_FALSE(ClVersionOf("usage: cl [ option... ]\n"));
    EXPECT_FALSE(ClVersionOf("19. 42 .1 x.y\n"));
}

TEST(CXX009, VersionsCompareByTheirNumbers) {
    EXPECT_TRUE(MsvcVersionLess("19.29.30154", "19.42.34436"));
    EXPECT_FALSE(MsvcVersionLess("19.42.34436", "19.29.30154"));
    EXPECT_TRUE(MsvcVersionLess("19.9", "19.10"));
    EXPECT_FALSE(MsvcVersionLess("19.42", "19.42.0"));
    EXPECT_TRUE(MsvcVersionLess("10.0.19041.0", "10.0.22621.0"));
}

TEST_F(MsvcSearchTest, CXX009_TheNewestSdkWithWindowsHIsTheSdk) {
    fake->Sdk("10.0.19041.0");
    fake->Sdk("10.0.22621.0");
    fake->Sdk("10.0.26100.0", true);  // without um/windows.h
    MkdirAll(Join(fake->Kits(), "Include", "wdf"));
    EXPECT_EQ(NewestWindowsSdk(fake->Kits()).value_or(""), "10.0.22621.0");
    EXPECT_FALSE(NewestWindowsSdk(Join(base, "nothing")));
}

TEST_F(MsvcSearchTest, CXX009_S01_TheBuiltinMsvcIsTheNewestInstallation) {
    machineOfS01();
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    const auto& s = std::get<ToolchainSpec>(r);
    const std::string tools = Join(vs2022, "VC/Tools/MSVC/14.42.34433");
    EXPECT_EQ(s.kind, "msvc");
    EXPECT_EQ(s.version, "19.42.34436");
    EXPECT_EQ(s.cc, Join(tools, "bin/Hostx64/x64/cl.exe"));
    EXPECT_EQ(s.cxx, s.cc);
    EXPECT_EQ(s.ar, Join(tools, "bin/Hostx64/x64/lib.exe"));
    EXPECT_EQ(s.link, Join(tools, "bin/Hostx64/x64/link.exe"));
    EXPECT_EQ(s.programs, (std::vector<std::string>{s.cc, s.link, s.ar, Join(tools, "bin/Hostx64/x64/c1xx.dll")}));
    const std::string inc = Join(fake->Kits(), "Include/10.0.22621.0");
    EXPECT_EQ(s.include_dirs, (std::vector<std::string>{Join(tools, "include"), Join(inc, "ucrt"), Join(inc, "um"), Join(inc, "shared"), Join(inc, "winrt"),
                                                        Join(inc, "cppwinrt")}));
    const std::string lib = Join(fake->Kits(), "Lib/10.0.22621.0");
    EXPECT_EQ(s.library_dirs, (std::vector<std::string>{Join(tools, "lib/x64"), Join(lib, "ucrt/x64"), Join(lib, "um/x64")}));
    // vswhere.exe ran as rule 1 says.
    EXPECT_EQ(fake->VswhereArgs(), "-products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json -utf8");
}

// CXX-017 rule 10: the resource compiler of an installed msvc is its
// Windows SDK's rc.exe, one of the toolchain's programs.
TEST_F(MsvcSearchTest, CXX017_TheSdksRcExeIsTheResourceCompiler) {
    machineOfS01();
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    EXPECT_EQ(std::get<ToolchainSpec>(r).rc, "");
    const std::string rc = Join(fake->Kits(), "bin/10.0.22621.0/x64/rc.exe");
    WriteFile(rc, "MZ");
    r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    const auto& s = std::get<ToolchainSpec>(r);
    EXPECT_EQ(s.rc, rc);
    EXPECT_NE(std::find(s.programs.begin(), s.programs.end(), rc), s.programs.end());
}

TEST_F(MsvcSearchTest, CXX009_S02_AToolchainDefinitionsVersionPicksAnOlderInstallation) {
    machineOfS01();
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc2019", "amd64", "19.29", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    const auto& s = std::get<ToolchainSpec>(r);
    EXPECT_EQ(s.version, "19.29.30154");
    EXPECT_EQ(s.cc, Join(vs2019, "VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64/cl.exe"));
}

TEST_F(MsvcSearchTest, CXX009_AVersionNoInstallationHasIsAnErrorNamingTheVersionsFound) {
    machineOfS01();
    const std::string e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc2017", "amd64", "19.16", ""}));
    EXPECT_NE(e.find("\"msvc2017\""), std::string::npos) << e;
    EXPECT_NE(e.find("version 19.16"), std::string::npos) << e;
    EXPECT_NE(e.find("19.42.34436"), std::string::npos) << e;
    EXPECT_NE(e.find("19.29.30154"), std::string::npos) << e;
    EXPECT_NE(e.find("Desktop development with C++"), std::string::npos) << e;
}

TEST_F(MsvcSearchTest, CXX009_ADefinitionsClPicksItsInstallation) {
    machineOfS01();
    // The 2019 installation's cl, of another architecture: that
    // installation's tools for the configuration's (rule 5).
    const std::string cl = Join(vs2019, "VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64/cl.exe");
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"mine", "amd64", "", cl});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    EXPECT_EQ(std::get<ToolchainSpec>(r).version, "19.29.30154");
    EXPECT_EQ(std::get<ToolchainSpec>(r).cc, cl);
    // One of no installation.
    const std::string e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"mine", "amd64", "", Join(base, "elsewhere/cl.exe")}));
    EXPECT_NE(e.find(Join(base, "elsewhere/cl.exe")), std::string::npos) << e;
    EXPECT_NE(e.find("isn't a cl.exe of an installation"), std::string::npos) << e;
}

TEST_F(MsvcSearchTest, CXX009_S03_NoVswhereIsAnErrorSayingWhatProvidesIt) {
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    fake->Sdk("10.0.22621.0");
    const std::string e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""}));
    EXPECT_NE(e.find("the msvc toolchain \"msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find(fake->Vswhere()), std::string::npos) << e;
    EXPECT_NE(e.find("\"Desktop development with C++\""), std::string::npos) << e;
    EXPECT_NE(e.find("a task can provide an msvc toolchain"), std::string::npos) << e;
    // Without %ProgramFiles(x86)%.
    auto m = fake->Machine();
    m.program_files_x86.clear();
    const std::string unset = error(DiscoverMsvc(m, MsvcRequest{"msvc", "amd64", "", ""}));
    EXPECT_NE(unset.find("vswhere.exe"), std::string::npos) << unset;
    EXPECT_NE(unset.find("%ProgramFiles(x86)%"), std::string::npos) << unset;
}

TEST_F(MsvcSearchTest, CXX009_NoInstallationIsAnError) {
    fake->InstallVswhere();
    fake->Sdk("10.0.22621.0");
    const std::string e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""}));
    EXPECT_NE(e.find("lists no installation"), std::string::npos) << e;
    EXPECT_NE(e.find("\"Desktop development with C++\""), std::string::npos) << e;
}

TEST_F(MsvcSearchTest, CXX009_S04_AnInstallationWithoutTheTargetsToolsIsAnError) {
    machineOfS01();
    const std::string e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "arm64", "", ""}));
    EXPECT_NE(e.find("the msvc toolchain \"msvc\""), std::string::npos) << e;
    EXPECT_NE(e.find("Hostx64\\arm64"), std::string::npos) << e;
    EXPECT_NE(e.find(Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/arm64")), std::string::npos) << e;
    EXPECT_NE(e.find("\"Desktop development with C++\""), std::string::npos) << e;
}

TEST_F(MsvcSearchTest, CXX009_ACrossCompilersToolsLoadTheMachinesOwnDlls) {
    machineOfS01({"x64", "arm64"});
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "arm64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    const auto& s = std::get<ToolchainSpec>(r);
    const std::string bin = Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64");
    EXPECT_EQ(s.cc, Join(bin, "arm64/cl.exe"));
    EXPECT_EQ(s.programs, (std::vector<std::string>{s.cc, s.link, s.ar, Join(bin, "arm64/c1xx.dll"), Join(bin, "x64/c1xx.dll")}));
    EXPECT_EQ(s.library_dirs.back(), Join(fake->Kits(), "Lib/10.0.22621.0/um/arm64"));
}

TEST_F(MsvcSearchTest, CXX009_NoWindowsSdkIsAnError) {
    fake->InstallVswhere();
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    auto m = fake->Machine();
    m.kits_root.reset();
    std::string e = error(DiscoverMsvc(m, MsvcRequest{"msvc", "amd64", "", ""}));
    EXPECT_NE(e.find("no Windows SDK"), std::string::npos) << e;
    EXPECT_NE(e.find("KitsRoot10"), std::string::npos) << e;
    // A Kits root without an SDK that has windows.h.
    fake->Sdk("10.0.26100.0", true);
    e = error(DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""}));
    EXPECT_NE(e.find("no Windows SDK"), std::string::npos) << e;
    EXPECT_NE(e.find("um/windows.h"), std::string::npos) << e;
    EXPECT_NE(e.find("\"Desktop development with C++\""), std::string::npos) << e;
}

TEST_F(MsvcSearchTest, CXX009_TheSdksIncludeDirectoriesAreThoseThatExist) {
    fake->InstallVswhere();
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    fake->Sdk("10.0.22621.0", false, {"ucrt", "um", "shared"});
    auto r = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    EXPECT_EQ(std::get<ToolchainSpec>(r).include_dirs.size(), 4u);
}

TEST_F(MsvcSearchTest, CXX009_TheSameInstallationHasTheSameIdentityOnEveryMachine) {
    // IDENT-001 rule 9: the programs' and the directories' contents, not
    // where they are.
    machineOfS01();
    auto a = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(a)) << error(a);
    FakeMsvc other(Join(base, "other machine"));
    other.InstallVswhere();
    other.Install("Microsoft Visual Studio/2019/Community", "14.29.30133", "19.29.30154");
    other.Install("VS/BuildTools", "14.42.34433", "19.42.34436");
    other.Sdk("10.0.22621.0");
    auto b = DiscoverMsvc(other.Machine(), MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(b)) << error(b);
    auto ia = ToolchainIdentity(std::get<ToolchainSpec>(a));
    auto ib = ToolchainIdentity(std::get<ToolchainSpec>(b));
    ASSERT_TRUE(std::holds_alternative<Digest>(ia));
    ASSERT_TRUE(std::holds_alternative<Digest>(ib));
    EXPECT_EQ(std::get<Digest>(ia), std::get<Digest>(ib));
    // A changed SDK library changes it: the library directories count.
    WriteFile(Join(other.Kits(), "Lib/10.0.22621.0/um/x64/kernel32.lib"), "another kernel32\n");
    auto ic = ToolchainIdentity(std::get<ToolchainSpec>(b));
    ASSERT_TRUE(std::holds_alternative<Digest>(ic));
    EXPECT_NE(std::get<Digest>(ia), std::get<Digest>(ic));
    // And another installation has another.
    auto old = DiscoverMsvc(fake->Machine(), MsvcRequest{"msvc", "amd64", "19.29", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(old)) << error(old);
    auto io = ToolchainIdentity(std::get<ToolchainSpec>(old));
    ASSERT_TRUE(std::holds_alternative<Digest>(io));
    EXPECT_NE(std::get<Digest>(ia), std::get<Digest>(io));
}

TEST_F(MsvcSearchTest, CXX009_AWorkerFindsEachInstallationsOwnCl) {
    machineOfS01();
    EXPECT_EQ(MsvcInstallationCls(fake->Machine()), (std::vector<std::string>{Join(vs2019, "VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64/cl.exe"),
                                                                              Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/x64/cl.exe")}));
    EXPECT_TRUE(MsvcInstallationCls(FakeMsvc(Join(base, "none")).Machine()).empty());
}

#if defined(_WIN32)
// What only Windows reads: %ProgramFiles(x86)% and the registry's Kits root,
// in the 64-bit view, then the 32-bit one (rule 3). The key is the test's
// own, below HKCU, so that the machine's Windows Kits stay as they are.
TEST_F(MsvcSearchTest, CXX009_TheKitsRootIsTheRegistrys) {
    namespace registry = gopp::registry;
    const std::string key = "Software\\JoltTests\\msvc-" + std::to_string(gopp::os::Getpid());
    EXPECT_FALSE(KitsRootOf(registry::CURRENT_USER_, key));
    auto [k, existed, err] = registry::CreateKey(registry::CURRENT_USER_, key, registry::ALL_ACCESS_);
    ASSERT_FALSE(err) << err->Error().str();
    (void)existed;
    ASSERT_FALSE(k.SetStringValue("KitsRoot10", "C:\\Program Files (x86)\\Windows Kits\\10\\"));
    (void)k.Close();
    EXPECT_EQ(KitsRootOf(registry::CURRENT_USER_, key).value_or(""), "C:/Program Files (x86)/Windows Kits/10");
    (void)registry::DeleteKey(registry::CURRENT_USER_, key);
    // And this machine's, which reads %ProgramFiles(x86)%.
    auto before = gopp::os::Getenv("ProgramFiles(x86)");
    gopp::os::Setenv("ProgramFiles(x86)", "D:\\Programs (x86)");
    auto m = ThisMachineMsvc();
    gopp::os::Setenv("ProgramFiles(x86)", before.view());
    EXPECT_EQ(m.program_files_x86, "D:/Programs (x86)");
    EXPECT_EQ(m.host_arch, "amd64");
}

// The search on Windows itself, with vswhere.exe and cl.exe as Windows
// programs.
TEST_F(MsvcSearchTest, CXX009_S01_OnWindows) {
    machineOfS01();
    auto m = fake->Machine();
    auto before = gopp::os::Getenv("ProgramFiles(x86)");
    gopp::os::Setenv("ProgramFiles(x86)", jolt::paths::ToOS(fake->ProgramFilesX86()).view());
    m.program_files_x86 = ThisMachineMsvc().program_files_x86;
    gopp::os::Setenv("ProgramFiles(x86)", before.view());
    auto r = DiscoverMsvc(m, MsvcRequest{"msvc", "amd64", "", ""});
    ASSERT_TRUE(std::holds_alternative<ToolchainSpec>(r)) << error(r);
    EXPECT_EQ(std::get<ToolchainSpec>(r).version, "19.42.34436");
}
#endif

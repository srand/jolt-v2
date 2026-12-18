// A worker's msvc installations (DIST-002 rule 5, CXX-009 rule 7), on a
// fake machine (ident/msvc_fake.hpp).
#include "dist/worker_toolchains.hpp"
#include "ident/msvc_fake.hpp"
#include "sandbox/helper.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

using namespace jolt::dist;
using namespace jolt::testing;

namespace {

class MsvcWorkerTest : public ::testing::Test {
protected:
    std::string base;
    std::optional<FakeMsvc> fake;

    void SetUp() override {
        base = Join(TempDir(), "jolt-msvc-worker-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        fake.emplace(Join(base, "machine"));
    }
    void TearDown() override { RemoveAll(base); }
};

}  // namespace

TEST_F(MsvcWorkerTest, CXX009_S05_AWorkerReportsItsMsvcInstallations) {
    // The machine of S01, whose Visual Studio 2022 Build Tools also have the
    // x64-hosted arm64 tools.
    fake->InstallVswhere();
    const std::string vs2022 = fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436", {"x64", "arm64"});
    const std::string vs2019 = fake->Install("Microsoft Visual Studio/2019/Community", "14.29.30133", "19.29.30154");
    fake->Sdk("10.0.22621.0");
    auto detected = DetectMsvcToolchains(fake->Machine());
    ASSERT_EQ(detected.size(), 3u);
    std::vector<WorkerToolchain> reported;
    for (const auto& t : detected) {
        EXPECT_EQ(t.kind, "msvc");
        auto id = IdentifyMsvcToolchain(t.driver, fake->Machine(), Join(base, "cache"));
        ASSERT_TRUE(std::holds_alternative<WorkerToolchain>(id)) << std::get<std::string>(id);
        reported.push_back(std::get<WorkerToolchain>(id));
    }
    // 19.42.34436 for x64, 19.42.34436 for arm64 and 19.29.30154 for x64,
    // each with its cl.exe and target (OfferedToolchain.triple).
    struct Want {
        std::string version, path, arch, triple;
    };
    const std::vector<Want> want{
        {"19.42.34436", Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/x64/cl.exe"), "amd64", "x86_64-pc-windows-msvc"},
        {"19.42.34436", Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/arm64/cl.exe"), "arm64", "aarch64-pc-windows-msvc"},
        {"19.29.30154", Join(vs2019, "VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64/cl.exe"), "amd64", "x86_64-pc-windows-msvc"},
    };
    for (std::size_t k = 0; k < want.size(); ++k) {
        EXPECT_EQ(reported[k].kind, "msvc");
        EXPECT_EQ(reported[k].version, want[k].version);
        EXPECT_EQ(reported[k].path, want[k].path);
        EXPECT_EQ(reported[k].spec.target, want[k].triple);
        EXPECT_EQ(reported[k].spec.cc, want[k].path);
    }
    // An identity of its own each.
    EXPECT_NE(reported[0].identity, reported[1].identity);
    EXPECT_NE(reported[0].identity, reported[2].identity);
    EXPECT_NE(reported[1].identity, reported[2].identity);
    // Each identity is the one a client computes for the same installation
    // and the configuration's architecture (IDENT-001, ADR-0006): a job of
    // lib@windows-arm64-msvc names the arm64 one, which this worker reports.
    for (std::size_t k = 0; k < want.size(); ++k) {
        auto spec = jolt::ident::DiscoverMsvc(fake->Machine(), jolt::ident::MsvcRequest{"msvc", want[k].arch, reported[k].version, ""});
        ASSERT_TRUE(std::holds_alternative<jolt::ident::ToolchainSpec>(spec)) << std::get<std::string>(spec);
        auto id = jolt::ident::ToolchainIdentity(std::get<jolt::ident::ToolchainSpec>(spec));
        ASSERT_TRUE(std::holds_alternative<jolt::ident::Digest>(id));
        EXPECT_EQ(reported[k].identity, std::get<jolt::ident::Digest>(id)) << reported[k].path;
        EXPECT_EQ(reported[k].spec.link, std::get<jolt::ident::ToolchainSpec>(spec).link);
    }
    // Identified again, as before each job (DIST-002 rule 9), from the kept
    // discovery: neither vswhere.exe nor cl.exe runs (CXX-009 rule 8).
    fake->ForgetRuns();
    auto kept = IdentifyMsvcToolchain(reported[1].path, fake->Machine(), Join(base, "cache"));
    ASSERT_TRUE(std::holds_alternative<WorkerToolchain>(kept)) << std::get<std::string>(kept);
    EXPECT_EQ(std::get<WorkerToolchain>(kept).identity, reported[1].identity);
    EXPECT_FALSE(fake->VswhereRan());
    EXPECT_EQ(fake->ClRuns(), 0u);
}

TEST_F(MsvcWorkerTest, CXX009_AWorkerWithoutVswhereReportsNoMsvc) {
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    EXPECT_TRUE(DetectMsvcToolchains(fake->Machine()).empty());
}

TEST_F(MsvcWorkerTest, CXX009_AListedClOfNoInstallationIsAnError) {
    fake->InstallVswhere();
    fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    fake->Sdk("10.0.22621.0");
    auto id = IdentifyMsvcToolchain(Join(base, "elsewhere/cl.exe"), fake->Machine(), Join(base, "cache"));
    ASSERT_TRUE(std::holds_alternative<std::string>(id));
    EXPECT_NE(std::get<std::string>(id).find("isn't a cl.exe of an installation"), std::string::npos) << std::get<std::string>(id);
}

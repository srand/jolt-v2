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
    fake->InstallVswhere();
    const std::string vs2022 = fake->Install("Microsoft Visual Studio/2022/BuildTools", "14.42.34433", "19.42.34436");
    const std::string vs2019 = fake->Install("Microsoft Visual Studio/2019/Community", "14.29.30133", "19.29.30154");
    fake->Sdk("10.0.22621.0");
    auto detected = DetectMsvcToolchains(fake->Machine());
    ASSERT_EQ(detected.size(), 2u);
    std::vector<WorkerToolchain> reported;
    for (const auto& t : detected) {
        EXPECT_EQ(t.kind, "msvc");
        auto id = IdentifyMsvcToolchain(t.driver, fake->Machine(), Join(base, "cache"));
        ASSERT_TRUE(std::holds_alternative<WorkerToolchain>(id)) << std::get<std::string>(id);
        reported.push_back(std::get<WorkerToolchain>(id));
    }
    EXPECT_EQ(reported[0].kind, "msvc");
    EXPECT_EQ(reported[0].version, "19.42.34436");
    EXPECT_EQ(reported[0].path, Join(vs2022, "VC/Tools/MSVC/14.42.34433/bin/Hostx64/x64/cl.exe"));
    EXPECT_EQ(reported[1].kind, "msvc");
    EXPECT_EQ(reported[1].version, "19.29.30154");
    EXPECT_EQ(reported[1].path, Join(vs2019, "VC/Tools/MSVC/14.29.30133/bin/Hostx64/x64/cl.exe"));
    EXPECT_NE(reported[0].identity, reported[1].identity);
    // Each identity is the one a client computes for the same installation
    // and the machine's architecture (IDENT-001, ADR-0006).
    for (const auto& w : reported) {
        auto spec = jolt::ident::DiscoverMsvc(fake->Machine(), jolt::ident::MsvcRequest{"msvc", "amd64", w.version, ""});
        ASSERT_TRUE(std::holds_alternative<jolt::ident::ToolchainSpec>(spec)) << std::get<std::string>(spec);
        auto id = jolt::ident::ToolchainIdentity(std::get<jolt::ident::ToolchainSpec>(spec));
        ASSERT_TRUE(std::holds_alternative<jolt::ident::Digest>(id));
        EXPECT_EQ(w.identity, std::get<jolt::ident::Digest>(id)) << w.path;
        EXPECT_EQ(w.spec.link, std::get<jolt::ident::ToolchainSpec>(spec).link);
    }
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

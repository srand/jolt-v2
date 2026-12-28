// Tests of how the Linux sandbox's probe of the machine is explained
// (SANDBOX-001: a job never runs without a sandbox, and the error names the
// missing facility; DIST-002-S05; ADR-0008's requirements on the host).
// Diagnose gets the probe's outcome and the host's facts injected.
#include "sandbox/sandbox.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>

using namespace jolt::sandbox;
using Step = ProbeResult::Step;

namespace {

[[maybe_unused]] HostFacts plainHost() {
    HostFacts h;
    h.apparmor_restrict_unprivileged_userns = 0;
    h.max_user_namespaces = 63000;
    h.exe = "/opt/jolt/bin/jolt";
    return h;
}

[[maybe_unused]] HostFacts ubuntuHost() {
    HostFacts h = plainHost();
    h.apparmor_restrict_unprivileged_userns = 1;
    return h;
}

}  // namespace

TEST(SandboxProbe, ASuccessfulProbeIsAvailableWhateverTheSysctlsSay) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: the diagnosis of Linux's sandbox probe (docs/windows-port.md, milestone 2)";
#else
    // Where AppArmor restricts user namespaces but a profile allows them for
    // jolt, the probe succeeds and the sandbox is available.
    EXPECT_EQ(Diagnose(ProbeResult{}, ubuntuHost()), std::nullopt);
    EXPECT_EQ(Diagnose(ProbeResult{}, plainHost()), std::nullopt);
    HostFacts unknown;  // no sysctls readable
    EXPECT_EQ(Diagnose(ProbeResult{}, unknown), std::nullopt);
#endif
}

TEST(SandboxProbe, AppArmorRestrictionNamesTheProfileTheExecutableAndTheCommand) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: the diagnosis of Linux's sandbox probe (docs/windows-port.md, milestone 2)";
#else
    // Under Ubuntu's restriction creating the namespace works and the mount
    // in it is denied.
    auto why = Diagnose(ProbeResult{Step::PrivateMounts, EACCES}, ubuntuHost());
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("unprivileged user namespaces are restricted by AppArmor"), std::string::npos) << *why;
    EXPECT_NE(why->find("no AppArmor profile allows them for /opt/jolt/bin/jolt"), std::string::npos) << *why;
    EXPECT_NE(why->find(std::string("can't make the mounts private in a new mount namespace: ") + std::strerror(EACCES)),
              std::string::npos)
        << *why;
    EXPECT_NE(why->find("packaging/apparmor/jolt"), std::string::npos) << *why;
    EXPECT_NE(why->find("changed to /opt/jolt/bin/jolt"), std::string::npos) << *why;
    EXPECT_NE(why->find("sudo install -m 644 jolt /etc/apparmor.d/jolt && sudo apparmor_parser -r /etc/apparmor.d/jolt"),
              std::string::npos)
        << *why;
    EXPECT_NE(why->find("kernel.apparmor_restrict_unprivileged_userns=0"), std::string::npos) << *why;
#endif
}

TEST(SandboxProbe, EveryFailedStepIsAFailureNamingTheStep) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: the diagnosis of Linux's sandbox probe (docs/windows-port.md, milestone 2)";
#else
    const std::pair<Step, const char*> steps[] = {
        {Step::Fork, "can't start the process that tries the sandbox"},
        {Step::UserNamespace, "can't create a user namespace"},
        {Step::IdMaps, "can't map the user to root in a new user namespace"},
        {Step::Namespaces, "can't create mount, PID, UTS, IPC, cgroup and network namespaces"},
        {Step::PrivateMounts, "can't make the mounts private"},
        {Step::Tmpfs, "can't mount a tmpfs in a new mount namespace"},
        {Step::NestedUserNamespace, "can't create the command's nested user namespace"},
        {Step::NestedIdMaps, "can't map the user in the command's nested user namespace"},
    };
    for (const auto& [step, text] : steps) {
        auto why = Diagnose(ProbeResult{step, EPERM}, plainHost());
        ASSERT_TRUE(why) << text;
        EXPECT_NE(why->find(text), std::string::npos) << *why;
        EXPECT_NE(why->find(std::strerror(EPERM)), std::string::npos) << *why;
        EXPECT_NE(why->find("user namespaces"), std::string::npos) << *why;
        // Without the restriction, no AppArmor advice.
        EXPECT_EQ(why->find("AppArmor"), std::string::npos) << *why;
    }
#endif
}

TEST(SandboxProbe, DisabledUserNamespacesSayHowToEnableThem) {
#if !defined(__linux__)
    GTEST_SKIP() << "Linux only: the diagnosis of Linux's sandbox probe (docs/windows-port.md, milestone 2)";
#else
    HostFacts h = plainHost();
    h.max_user_namespaces = 0;
    auto why = Diagnose(ProbeResult{Step::UserNamespace, ENOSPC}, h);
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("user namespaces are disabled"), std::string::npos) << *why;
    EXPECT_NE(why->find("set user.max_user_namespaces to a positive value"), std::string::npos) << *why;
    EXPECT_NE(why->find("can't create a user namespace"), std::string::npos) << *why;

    HostFacts debian = plainHost();
    debian.unprivileged_userns_clone = 0;
    why = Diagnose(ProbeResult{Step::UserNamespace, EPERM}, debian);
    ASSERT_TRUE(why);
    EXPECT_NE(why->find("unprivileged user namespaces are disabled"), std::string::npos) << *why;
    EXPECT_NE(why->find("set kernel.unprivileged_userns_clone=1"), std::string::npos) << *why;
#endif
}

TEST(SandboxProbe, UnavailableIsTheDiagnosisOfTheProbeOnThisMachine) {
    // The cached answer is what probing again gives.
    EXPECT_EQ(Unavailable(), Diagnose(Probe(), ReadHostFacts()));
    EXPECT_EQ(Unavailable(), Unavailable());
}

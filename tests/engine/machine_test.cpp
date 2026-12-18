// Tests of what a machine offers jobs with capabilities: the client's
// machine file (SANDBOX-006), /dev/kvm (SANDBOX-005), device locks
// (SANDBOX-006), secrets and their redaction (SANDBOX-007), and the names a
// worker registers with (DIST-002).
#include "engine/machine.hpp"
#include "files/acl.hpp"
#include "files/acl_helper.hpp"
#include "files/paths.hpp"

#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#include <gopp/path/filepath.hpp>
#include <gtest/gtest.h>

#include <string>
#include <variant>
#include <vector>

using namespace jolt::engine;
namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

namespace {

class MachineTest : public ::testing::Test {
protected:
    std::string dir;
    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-machine-" + std::to_string(os::Getpid()) + "-" +
                                                ::testing::UnitTest::GetInstance()->current_test_info()->name())
                  .str();
        os::RemoveAll(dir);
        os::MkdirAll(dir, 0777);
    }
    void TearDown() override { os::RemoveAll(dir); }

    std::string at(std::string_view rel) const { return filepath::Join(dir, rel).str(); }
    std::string write(const std::string& name, const std::string& text, gopp::uint32 mode = 0600) {
        std::string p = at(name);
        os::MkdirAll(filepath::Dir(p), 0777);
        os::WriteFile(p, text, 0666);
        os::Chmod(p, mode);
        return p;
    }
    std::variant<MachineFile, std::string> load(const std::string& text) { return LoadMachineFile(write("machine.conf", text)); }
};

// caps as this OS's machines offer them: on Windows never kvm nor a
// device (SANDBOX-006 rule 7).
std::vector<std::string> onThisOs(std::vector<std::string> caps) {
#if defined(_WIN32)
    std::erase_if(caps, [](const std::string& c) { return c == "kvm" || c.starts_with("device."); });
#endif
    return caps;
}

}  // namespace

// ---- the machine file (SANDBOX-006, SANDBOX-007)

TEST(SANDBOX006, TheMachineFileIsInXdgConfigHome) {
#if defined(_WIN32)
    // %APPDATA%\jolt\machine.conf, in Jolt's form (DSL-002 rule 10).
    auto [appdata, ok] = os::LookupEnv("APPDATA");
    ASSERT_TRUE(ok);
    EXPECT_EQ(DefaultMachineFile(), filepath::FromOS(appdata.view()).str() + "/jolt/machine.conf");
    return;
#endif
    auto [saved, old] = os::LookupEnv("XDG_CONFIG_HOME");
    os::Setenv("XDG_CONFIG_HOME", "/x/config");
    EXPECT_EQ(DefaultMachineFile(), "/x/config/jolt/machine.conf");
    os::Unsetenv("XDG_CONFIG_HOME");
    auto [home, hasHome] = os::LookupEnv("HOME");
    EXPECT_EQ(DefaultMachineFile(), filepath::Join(hasHome ? home.view() : ".", ".config/jolt/machine.conf").str());
    if (old) os::Setenv("XDG_CONFIG_HOME", saved);
}

TEST_F(MachineTest, SANDBOX006_AMissingMachineFileSetsNothing) {
    auto r = LoadMachineFile(at("none.conf"));
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    const auto& m = std::get<MachineFile>(r);
    EXPECT_FALSE(m.cpus);
    EXPECT_TRUE(m.devices.empty());
    EXPECT_FALSE(m.secrets_dir);
}

TEST_F(MachineTest, SANDBOX006_TheMachineBlockSetsCpusDevicesAndTheSecretsDirectory) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: Windows machines offer no devices (SANDBOX-006 rule 7, S06)";
#endif
    auto r = load("machine {\n  cpus = 2\n  devices {\n    board1 = \"/dev/ttyUSB0\"\n    board2 = \"/dev/ttyUSB1\"\n  }\n  secrets_dir = \"secrets\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    const auto& m = std::get<MachineFile>(r);
    EXPECT_EQ(m.cpus, 2);
    ASSERT_EQ(m.devices.size(), 2u);
    EXPECT_EQ(m.devices.at("board1"), "/dev/ttyUSB0");
    EXPECT_EQ(m.devices.at("board2"), "/dev/ttyUSB1");
    // Relative to the file's directory.
    EXPECT_EQ(m.secrets_dir, filepath::Join(filepath::Abs(dir).first, "secrets").str());
}

TEST_F(MachineTest, SANDBOX006_TheBackgroundsOneLineFileDeclaresTheDevice) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: Windows machines offer no devices (SANDBOX-006 rule 7, S06)";
#endif
    auto r = load("machine { devices { board1 = \"/dev/ttyUSB0\" } }\n");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<MachineFile>(r).devices.at("board1"), "/dev/ttyUSB0");
}

TEST_F(MachineTest, SANDBOX006_ACpusOfLessThan1IsAnErrorNamingTheFileItsLineAndTheValue) {
    for (const std::string v : {"0"}) {
        auto r = load("machine {\n  cpus = " + v + "\n}\n");
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << v;
        const std::string& e = std::get<std::string>(r);
        EXPECT_NE(e.find(at("machine.conf") + ":2:"), std::string::npos) << e;
        EXPECT_NE(e.find("cpus = " + v + " isn't an integer of at least 1"), std::string::npos) << e;
    }
}

TEST_F(MachineTest, SANDBOX006_ACpusThatIsntAnIntegerIsAnError) {
    auto r = load("machine {\n  cpus = \"two\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string& e = std::get<std::string>(r);
    EXPECT_NE(e.find("machine.conf:2:"), std::string::npos) << e;
    EXPECT_NE(e.find("two"), std::string::npos) << e;
    EXPECT_NE(e.find("isn't an integer of at least 1"), std::string::npos) << e;
}

TEST_F(MachineTest, SANDBOX006_AnUnknownSettingIsAnError) {
    auto r = load("machine {\n  gpus = 2\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("unknown setting \"gpus\""), std::string::npos) << std::get<std::string>(r);
}

TEST_F(MachineTest, SANDBOX006_ADeviceDeclaredTwiceIsAnError) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: Windows machines offer no devices (SANDBOX-006 rule 7, S06)";
#endif
    auto r = load("machine {\n  devices {\n    b = \"/dev/a\"\n    b = \"/dev/b\"\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("machine.conf:4:"), std::string::npos) << std::get<std::string>(r);
}

TEST_F(MachineTest, SANDBOX006_S06_OnWindowsADevicesBlockInTheMachineFileIsAnError) {
#if !defined(_WIN32)
    GTEST_SKIP() << "Windows only: Linux machines offer devices";
#else
    // The Scenario's file, with the devices block on line 3, and the
    // one-line form; the cpus and secrets_dir settings alone are fine.
    auto r = load("machine {\n  cpus = 2\n  devices { probe = \"COM3\" }\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    std::string e = std::get<std::string>(r);
    EXPECT_NE(e.find(at("machine.conf") + ":3:"), std::string::npos) << e;
    EXPECT_NE(e.find("Windows machines offer no devices"), std::string::npos) << e;
    r = load("machine { devices { board1 = \"COM4\" } }\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("machine.conf:1:"), std::string::npos) << std::get<std::string>(r);
    r = load("machine {\n  cpus = 2\n  secrets_dir = \"secrets\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<MachineFile>(r).secrets_dir, filepath::Join(filepath::Abs(dir).first, "secrets").str());
#endif
}

// ---- kvm (SANDBOX-005)

TEST_F(MachineTest, SANDBOX005_AMachineOffersKvmOnlyIfItsDeviceIsReadableAndWritable) {
    Machine m;
    m.kvm = at("no-kvm");
    EXPECT_FALSE(OffersKvm(m));
    m.kvm = write("kvm", "", 0600);
#if defined(_WIN32)
    // Windows has no /dev/kvm: never offered (SANDBOX-006 rule 7).
    EXPECT_FALSE(OffersKvm(m));
    return;
#endif
    EXPECT_TRUE(OffersKvm(m));
    if (os::Geteuid() != 0) {
        os::Chmod(m.kvm, 0400);
        EXPECT_FALSE(OffersKvm(m)) << "read-only isn't usable";
    }
}

// ---- secrets (SANDBOX-007)

TEST(SANDBOX007, TheVariableIsTheNameInUpperCase) { EXPECT_EQ(SecretVariable("signing_key"), "JOLT_SECRET_SIGNING_KEY"); }

TEST_F(MachineTest, SANDBOX007_TheEnvironmentGoesBeforeTheSecretsDirectory) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    write("secrets/signing_key", "from-file");
    Machine m;
    m.name = "m1";
    m.secrets_dir = at("secrets");
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "from-env"}};
    EXPECT_EQ(LookUpSecret(m, "signing_key").value, "from-env");
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    EXPECT_EQ(LookUpSecret(m, "signing_key").value, "from-file");
}

TEST_F(MachineTest, SANDBOX007_AMissingSecretNamesItAndWhereItWasLookedFor) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    Machine m;
    m.name = "m1";
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("signing_key"), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("JOLT_SECRET_SIGNING_KEY"), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("secrets_dir"), std::string::npos) << v.error;
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    m.secrets_dir = at("secrets");
    v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find(at("secrets/signing_key")), std::string::npos) << v.error;
}

TEST_F(MachineTest, SANDBOX007_ASecretsDirectoryOthersCanReadIsRefused) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux's and macOS's mode bits; on Windows the ACL is checked (SANDBOX007_S06)";
#endif
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0755);
    write("secrets/signing_key", "v");
    Machine m;
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    m.secrets_dir = at("secrets");
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("chmod 700 " + at("secrets")), std::string::npos) << v.error;
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::string>(caps));
    EXPECT_NE(std::get<std::string>(caps).find("chmod 700"), std::string::npos);
}

TEST_F(MachineTest, SANDBOX007_ASecretFileOthersCanReadIsRefused) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux's and macOS's mode bits; on Windows the ACL is checked (SANDBOX007_S06)";
#endif
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    std::string f = write("secrets/signing_key", "v", 0644);
    Machine m;
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    m.secrets_dir = at("secrets");
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("chmod 600 " + f), std::string::npos) << v.error;
}

#if defined(_WIN32)
// SANDBOX-007 S06: on Windows a secret file whose ACL grants BUILTIN\Users
// read access is refused, naming the file and the group and saying to
// remove the entry with icacls.
TEST_F(MachineTest, SANDBOX007_S06_OnWindowsASecretFileTheUsersGroupCanReadIsRefused) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    os::MkdirAll(at("secrets"), 0777);
    const std::string f = write("secrets/deploy_key", "v");
    Machine m;
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    m.secrets_dir = at("secrets");
    // Its owner's alone: accepted.
    auto ok = LookUpSecret(m, "deploy_key");
    ASSERT_TRUE(ok.value) << ok.error;
    // BUILTIN\Users may read it.
    ASSERT_TRUE(jolt::testing::GrantUsersRead(f));
    auto v = LookUpSecret(m, "deploy_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find(f), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("BUILTIN\\Users"), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("icacls " + f + " /inheritance:r /grant:r "), std::string::npos) << v.error;
}
#endif

TEST(SANDBOX007, EveryOccurrenceOfAValueIsRedacted) {
    EXPECT_EQ(Redact("k=s3cr3t-key and s3cr3t-key\n", {"s3cr3t-key"}), "k=**** and ****\n");
    // The longest first: nothing of a value inside another is left.
    EXPECT_EQ(Redact("abcdef abc", {"abc", "abcdef"}), "**** ****");
    // An empty value redacts nothing.
    EXPECT_EQ(Redact("text", {""}), "text");
    EXPECT_EQ(Redact("text", {}), "text");
    // A value that contains ****.
    EXPECT_EQ(Redact("a**b a**b", {"a**b"}), "**** ****");
}

// ---- what a worker offers (DIST-002)

TEST_F(MachineTest, DIST002_AWorkerOffersKvmItsDevicesAndTheNamesOfItsSecretsSorted) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    write("secrets/release_token", "never-offered-value");
    write("secrets/Not-A-Name", "x");
    Machine m;
    m.kvm = write("kvm", "", 0600);
    m.binfmt_dir = at("no-binfmt");
    m.devices = {{"board1", "/dev/ttyUSB0"}};
    m.secrets_dir = at("secrets");
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "s3cr3t-key"}, {"PATH", "/bin"}};
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps)) << std::get<std::string>(caps);
    EXPECT_EQ(std::get<std::vector<std::string>>(caps),
              onThisOs({"device.board1", "kvm", "secret.release_token", "secret.signing_key"}));
}

// A worker offers credential.<host> for each entry whose secret it has,
// never the value (DOWNLOAD-003 rule 7).
TEST_F(MachineTest, DOWNLOAD003_AMachineOffersTheHostsOfTheCredentialsWhoseSecretsItHas) {
    Machine m;
    m.kvm = at("no-kvm");
    m.binfmt_dir = at("no-binfmt");
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_NPM_TOKEN", "s3cr3t-npm"}};
    jolt::download::Credential has, lacks;
    has.host = "npm.example.com";
    has.secret = "npm_token";
    lacks.host = "git.example.com:8443";
    lacks.secret = "git_token";
    m.credentials = {has, lacks};
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps)) << std::get<std::string>(caps);
    EXPECT_EQ(std::get<std::vector<std::string>>(caps), (std::vector<std::string>{"credential.npm.example.com", "secret.npm_token"}));
    // And its lookup resolves the entry's secret (SANDBOX-007).
    auto creds = MachineCredentials(m);
    auto r = creds->Resolve("https://npm.example.com/a.tgz");
    ASSERT_TRUE(r.entry);
    EXPECT_EQ(r.value, "s3cr3t-npm");
    auto missing = creds->Resolve("https://git.example.com:8443/r.git");
    ASSERT_TRUE(missing.error);
    EXPECT_NE(missing.error->find("JOLT_SECRET_GIT_TOKEN"), std::string::npos) << *missing.error;
}

TEST_F(MachineTest, DIST002_AMachineWithNothingOffersNothing) {
    Machine m;
    m.kvm = at("no-kvm");
    m.binfmt_dir = at("no-binfmt");
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps));
    EXPECT_TRUE(std::get<std::vector<std::string>>(caps).empty());
}

// SANDBOX-010 rule 6: binfmt_misc with an enabled registration offers
// caps.emulation; with none enabled, or disabled, it doesn't.
TEST_F(MachineTest, SANDBOX010_AMachineWithAnEnabledBinfmtRegistrationOffersEmulation) {
    Machine m;
    m.kvm = at("no-kvm");
    m.binfmt_dir = at("binfmt_misc");
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    write("binfmt_misc/status", "enabled\n");
    write("binfmt_misc/register", "");
    write("binfmt_misc/off", "disabled\ninterpreter /usr/bin/off\nflags: \noffset 0\nmagic 4f4646\n");
    EXPECT_FALSE(OffersEmulation(m));
    write("binfmt_misc/qemu-arm", "enabled\ninterpreter /usr/bin/qemu-arm\nflags: F\noffset 0\nmagic 7f454c46\n");
    EXPECT_TRUE(OffersEmulation(m));
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps));
    EXPECT_EQ(std::get<std::vector<std::string>>(caps), std::vector<std::string>{"emulation"});
    write("binfmt_misc/status", "disabled\n");
    EXPECT_FALSE(OffersEmulation(m));
}

// A worker notices when its capabilities change while it runs: /dev/kvm
// appears or becomes unusable, or a secret is added to or removed from its
// secrets directory (DIST-002 rule 13, DIST-002-S14).
TEST_F(MachineTest, DIST002_S14_ACapsWatchNoticesWhenTheCapabilitiesChange) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    write("secrets/deploy", "v");
    Machine m;
    m.kvm = write("kvm", "", 0600);
    m.binfmt_dir = at("no-binfmt");
    m.secrets_dir = at("secrets");
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "k"}};
    auto first = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(first));
    CapsWatch w(m, std::get<std::vector<std::string>>(first));
    using L [[maybe_unused]] = std::vector<std::string>;
    EXPECT_EQ(w.Caps(), onThisOs({"kvm", "secret.deploy", "secret.signing_key"}));
    // Nothing changed.
    EXPECT_FALSE(w.Check());
    // A secret removed from the directory.
    os::Remove(at("secrets/deploy"));
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), onThisOs({"kvm", "secret.signing_key"}));
    EXPECT_FALSE(w.Check());
    // A secret added to it.
    write("secrets/release", "r");
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), onThisOs({"kvm", "secret.release", "secret.signing_key"}));
#if !defined(_WIN32)
    // The KVM device disappears, and appears again.
    os::Remove(at("kvm"));
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"secret.release", "secret.signing_key"}));
    write("kvm", "", 0600);
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"kvm", "secret.release", "secret.signing_key"}));
#endif
    // A file that isn't a secret's name changes nothing.
    write("secrets/Not-A-Name", "x");
    EXPECT_FALSE(w.Check());
}

TEST_F(MachineTest, DIST002_ACapsWatchKeepsItsListWhenTheSecretsCantBeRead) {
    JOLT_OWNER_ONLY_OR_SKIP(dir);
    os::MkdirAll(at("secrets"), 0777);
    os::Chmod(at("secrets"), 0700);
    write("secrets/deploy", "v");
    Machine m;
    m.kvm = at("no-kvm");
    m.binfmt_dir = at("no-binfmt");
    m.secrets_dir = at("secrets");
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    CapsWatch w(m, {"secret.deploy"});
    // A secret others can read is refused (SANDBOX-007): the list stays.
    write("secrets/other", "o", 0644);
    std::string error;
    EXPECT_FALSE(w.Check(&error));
    EXPECT_NE(error.find("chmod 600"), std::string::npos) << error;
    EXPECT_EQ(w.Caps(), std::vector<std::string>{"secret.deploy"});
    os::Chmod(at("secrets/other"), 0600);
    EXPECT_TRUE(w.Check(&error));
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(w.Caps(), (std::vector<std::string>{"secret.deploy", "secret.other"}));
}

// ---- device locks (SANDBOX-006)

TEST_F(MachineTest, SANDBOX006_ADeviceIsHeldByOneJobAtATime) {
    std::string locks = at("locks"), dev = write("ttyUSB0", "");
    auto first = DeviceLock::TryAcquire(locks, dev);
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(first));
    // Another holder, as another build or worker of the machine, through a
    // lock file of its own: it waits.
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, dev)));
    // Through another path to the same device, too.
    os::Symlink(dev, at("board1"));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, at("board1"))));
    // Another device is free.
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(DeviceLock::TryAcquire(locks, write("ttyUSB1", ""))));
    first = std::monostate{};  // released
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(DeviceLock::TryAcquire(locks, dev)));
}

// The other process of the test below: this test program again, running
// only this test, with the environment naming the device. It takes the
// device, writes 'y' (or 'n' if it can't) to descriptor 3, and holds the
// device until it reads from descriptor 4. Without the environment, as in
// a run of the tests, it does nothing.
TEST_F(MachineTest, SANDBOX006_HelperProcessHoldsTheDevice) {
    auto [locks, isHelper] = os::LookupEnv("JOLT_TEST_DEVICE_LOCKS");
    if (!isHelper) return;
    auto l = DeviceLock::TryAcquire(locks.str(), os::Getenv("JOLT_TEST_DEVICE").str());
    gopp::byte c = std::holds_alternative<DeviceLock>(l) ? 'y' : 'n';
    os::NewFile(3, "ready")->Write(std::span<const gopp::byte>(&c, 1));
    os::NewFile(4, "release")->Read(std::span<gopp::byte>(&c, 1));
}

TEST_F(MachineTest, SANDBOX006_AcrossProcessesTheDeviceWaitsUntilItIsFree) {
    std::string locks = at("locks"), dev = write("ttyUSB0", "");
    auto [readyR, readyW, err1] = os::Pipe();
    ASSERT_FALSE(err1);
    auto [releaseR, releaseW, err2] = os::Pipe();
    ASSERT_FALSE(err2);
    auto [exe, eerr] = os::Executable();
    ASSERT_FALSE(eerr);
    auto child = gopp::os::exec::Command(exe.view(), "--gtest_filter=MachineTest.SANDBOX006_HelperProcessHoldsTheDevice");
    child->Env = gopp::append(os::Environ(), gopp::string("JOLT_TEST_DEVICE_LOCKS=" + locks), gopp::string("JOLT_TEST_DEVICE=" + dev));
    child->ExtraFiles = {readyW, releaseR};
    ASSERT_FALSE(child->Start());
    readyW->Close();
    releaseR->Close();
    gopp::byte c = 0;
    ASSERT_EQ(readyR->Read(std::span<gopp::byte>(&c, 1)).first, 1);
    ASSERT_EQ(c, 'y');
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, dev)));
    releaseW->Write(gopp::as_bytes("x"));
    auto l = DeviceLock::Acquire(locks, dev);
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(l));
    child->Wait();
    readyR->Close();
    releaseW->Close();
}

TEST_F(MachineTest, SANDBOX006_AWaitThatIsStoppedEndsWithAnError) {
    std::string locks = at("locks"), dev = write("ttyUSB0", "");
    auto held = DeviceLock::TryAcquire(locks, dev);
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(held));
    auto l = DeviceLock::Acquire(locks, dev, [] { return true; });
    ASSERT_TRUE(std::holds_alternative<std::string>(l));
    EXPECT_NE(std::get<std::string>(l).find(dev), std::string::npos);
}

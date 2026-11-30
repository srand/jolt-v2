// Tests of what a machine offers jobs with capabilities: the client's
// machine file (SANDBOX-006), /dev/kvm (SANDBOX-005), device locks
// (SANDBOX-006), secrets and their redaction (SANDBOX-007), and the names a
// worker registers with (DIST-002).
#include "engine/machine.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <variant>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

class MachineTest : public ::testing::Test {
protected:
    fs::path dir;
    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-machine-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    fs::path write(const std::string& name, const std::string& text, mode_t mode = 0600) {
        fs::path p = dir / name;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
        ::chmod(p.c_str(), mode);
        return p;
    }
    std::variant<MachineFile, std::string> load(const std::string& text) { return LoadMachineFile(write("machine.conf", text)); }
};

}  // namespace

// ---- the machine file (SANDBOX-006, SANDBOX-007)

TEST(SANDBOX006, TheMachineFileIsInXdgConfigHome) {
    const char* old = std::getenv("XDG_CONFIG_HOME");
    std::string saved = old ? old : "";
    ::setenv("XDG_CONFIG_HOME", "/x/config", 1);
    EXPECT_EQ(DefaultMachineFile(), fs::path("/x/config/jolt/machine.conf"));
    ::unsetenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    EXPECT_EQ(DefaultMachineFile(), fs::path(home ? home : ".") / ".config/jolt/machine.conf");
    if (old) ::setenv("XDG_CONFIG_HOME", saved.c_str(), 1);
}

TEST_F(MachineTest, SANDBOX006_AMissingMachineFileSetsNothing) {
    auto r = LoadMachineFile(dir / "none.conf");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    const auto& m = std::get<MachineFile>(r);
    EXPECT_FALSE(m.cpus);
    EXPECT_TRUE(m.devices.empty());
    EXPECT_FALSE(m.secrets_dir);
}

TEST_F(MachineTest, SANDBOX006_TheMachineBlockSetsCpusDevicesAndTheSecretsDirectory) {
    auto r = load("machine {\n  cpus = 2\n  devices {\n    board1 = \"/dev/ttyUSB0\"\n    board2 = \"/dev/ttyUSB1\"\n  }\n  secrets_dir = \"secrets\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    const auto& m = std::get<MachineFile>(r);
    EXPECT_EQ(m.cpus, 2);
    ASSERT_EQ(m.devices.size(), 2u);
    EXPECT_EQ(m.devices.at("board1"), fs::path("/dev/ttyUSB0"));
    EXPECT_EQ(m.devices.at("board2"), fs::path("/dev/ttyUSB1"));
    // Relative to the file's directory.
    EXPECT_EQ(m.secrets_dir, fs::absolute(dir) / "secrets");
}

TEST_F(MachineTest, SANDBOX006_TheBackgroundsOneLineFileDeclaresTheDevice) {
    auto r = load("machine { devices { board1 = \"/dev/ttyUSB0\" } }\n");
    ASSERT_TRUE(std::holds_alternative<MachineFile>(r)) << std::get<std::string>(r);
    EXPECT_EQ(std::get<MachineFile>(r).devices.at("board1"), fs::path("/dev/ttyUSB0"));
}

TEST_F(MachineTest, SANDBOX006_ACpusOfLessThan1IsAnErrorNamingTheFileItsLineAndTheValue) {
    for (const std::string v : {"0"}) {
        auto r = load("machine {\n  cpus = " + v + "\n}\n");
        ASSERT_TRUE(std::holds_alternative<std::string>(r)) << v;
        const std::string& e = std::get<std::string>(r);
        EXPECT_NE(e.find((dir / "machine.conf").string() + ":2:"), std::string::npos) << e;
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
    auto r = load("machine {\n  devices {\n    b = \"/dev/a\"\n    b = \"/dev/b\"\n  }\n}\n");
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_NE(std::get<std::string>(r).find("machine.conf:4:"), std::string::npos) << std::get<std::string>(r);
}

// ---- kvm (SANDBOX-005)

TEST_F(MachineTest, SANDBOX005_AMachineOffersKvmOnlyIfItsDeviceIsReadableAndWritable) {
    Machine m;
    m.kvm = dir / "no-kvm";
    EXPECT_FALSE(OffersKvm(m));
    m.kvm = write("kvm", "", 0600);
    EXPECT_TRUE(OffersKvm(m));
    if (::geteuid() != 0) {
        ::chmod(m.kvm.c_str(), 0400);
        EXPECT_FALSE(OffersKvm(m)) << "read-only isn't usable";
    }
}

// ---- secrets (SANDBOX-007)

TEST(SANDBOX007, TheVariableIsTheNameInUpperCase) { EXPECT_EQ(SecretVariable("signing_key"), "JOLT_SECRET_SIGNING_KEY"); }

TEST_F(MachineTest, SANDBOX007_TheEnvironmentGoesBeforeTheSecretsDirectory) {
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    write("secrets/signing_key", "from-file");
    Machine m;
    m.name = "m1";
    m.secrets_dir = dir / "secrets";
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "from-env"}};
    EXPECT_EQ(LookUpSecret(m, "signing_key").value, "from-env");
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    EXPECT_EQ(LookUpSecret(m, "signing_key").value, "from-file");
}

TEST_F(MachineTest, SANDBOX007_AMissingSecretNamesItAndWhereItWasLookedFor) {
    Machine m;
    m.name = "m1";
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("signing_key"), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("JOLT_SECRET_SIGNING_KEY"), std::string::npos) << v.error;
    EXPECT_NE(v.error.find("secrets_dir"), std::string::npos) << v.error;
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    m.secrets_dir = dir / "secrets";
    v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find((dir / "secrets" / "signing_key").string()), std::string::npos) << v.error;
}

TEST_F(MachineTest, SANDBOX007_ASecretsDirectoryOthersCanReadIsRefused) {
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0755);
    write("secrets/signing_key", "v");
    Machine m;
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    m.secrets_dir = dir / "secrets";
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("chmod 700 " + (dir / "secrets").string()), std::string::npos) << v.error;
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::string>(caps));
    EXPECT_NE(std::get<std::string>(caps).find("chmod 700"), std::string::npos);
}

TEST_F(MachineTest, SANDBOX007_ASecretFileOthersCanReadIsRefused) {
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    fs::path f = write("secrets/signing_key", "v", 0644);
    Machine m;
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    m.secrets_dir = dir / "secrets";
    auto v = LookUpSecret(m, "signing_key");
    EXPECT_FALSE(v.value);
    EXPECT_NE(v.error.find("chmod 600 " + f.string()), std::string::npos) << v.error;
}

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
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    write("secrets/release_token", "never-offered-value");
    write("secrets/Not-A-Name", "x");
    Machine m;
    m.kvm = write("kvm", "", 0600);
    m.devices = {{"board1", "/dev/ttyUSB0"}};
    m.secrets_dir = dir / "secrets";
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "s3cr3t-key"}, {"PATH", "/bin"}};
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps)) << std::get<std::string>(caps);
    EXPECT_EQ(std::get<std::vector<std::string>>(caps),
              (std::vector<std::string>{"device.board1", "kvm", "secret.release_token", "secret.signing_key"}));
}

TEST_F(MachineTest, DIST002_AMachineWithNothingOffersNothing) {
    Machine m;
    m.kvm = dir / "no-kvm";
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    auto caps = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(caps));
    EXPECT_TRUE(std::get<std::vector<std::string>>(caps).empty());
}

// A worker notices when its capabilities change while it runs: /dev/kvm
// appears or becomes unusable, or a secret is added to or removed from its
// secrets directory (DIST-002 rule 13, DIST-002-S14).
TEST_F(MachineTest, DIST002_S14_ACapsWatchNoticesWhenTheCapabilitiesChange) {
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    write("secrets/deploy", "v");
    Machine m;
    m.kvm = write("kvm", "", 0600);
    m.secrets_dir = dir / "secrets";
    m.environment = std::vector<std::pair<std::string, std::string>>{{"JOLT_SECRET_SIGNING_KEY", "k"}};
    auto first = OfferedCaps(m);
    ASSERT_TRUE(std::holds_alternative<std::vector<std::string>>(first));
    CapsWatch w(m, std::get<std::vector<std::string>>(first));
    using L = std::vector<std::string>;
    EXPECT_EQ(w.Caps(), (L{"kvm", "secret.deploy", "secret.signing_key"}));
    // Nothing changed.
    EXPECT_FALSE(w.Check());
    // A secret removed from the directory.
    fs::remove(dir / "secrets" / "deploy");
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"kvm", "secret.signing_key"}));
    EXPECT_FALSE(w.Check());
    // A secret added to it.
    write("secrets/release", "r");
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"kvm", "secret.release", "secret.signing_key"}));
    // The KVM device disappears, and appears again.
    fs::remove(dir / "kvm");
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"secret.release", "secret.signing_key"}));
    write("kvm", "", 0600);
    EXPECT_TRUE(w.Check());
    EXPECT_EQ(w.Caps(), (L{"kvm", "secret.release", "secret.signing_key"}));
    // A file that isn't a secret's name changes nothing.
    write("secrets/Not-A-Name", "x");
    EXPECT_FALSE(w.Check());
}

TEST_F(MachineTest, DIST002_ACapsWatchKeepsItsListWhenTheSecretsCantBeRead) {
    fs::create_directories(dir / "secrets");
    ::chmod((dir / "secrets").c_str(), 0700);
    write("secrets/deploy", "v");
    Machine m;
    m.kvm = dir / "no-kvm";
    m.secrets_dir = dir / "secrets";
    m.environment = std::vector<std::pair<std::string, std::string>>{};
    CapsWatch w(m, {"secret.deploy"});
    // A secret others can read is refused (SANDBOX-007): the list stays.
    write("secrets/other", "o", 0644);
    std::string error;
    EXPECT_FALSE(w.Check(&error));
    EXPECT_NE(error.find("chmod 600"), std::string::npos) << error;
    EXPECT_EQ(w.Caps(), std::vector<std::string>{"secret.deploy"});
    ::chmod((dir / "secrets" / "other").c_str(), 0600);
    EXPECT_TRUE(w.Check(&error));
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(w.Caps(), (std::vector<std::string>{"secret.deploy", "secret.other"}));
}

// ---- device locks (SANDBOX-006)

TEST_F(MachineTest, SANDBOX006_ADeviceIsHeldByOneJobAtATime) {
    fs::path locks = dir / "locks", dev = write("ttyUSB0", "");
    auto first = DeviceLock::TryAcquire(locks, dev);
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(first));
    // Another holder, as another build or worker of the machine, through a
    // lock file of its own: it waits.
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, dev)));
    // Through another path to the same device, too.
    fs::create_symlink(dev, dir / "board1");
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, dir / "board1")));
    // Another device is free.
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(DeviceLock::TryAcquire(locks, write("ttyUSB1", ""))));
    first = std::monostate{};  // released
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(DeviceLock::TryAcquire(locks, dev)));
}

TEST_F(MachineTest, SANDBOX006_AcrossProcessesTheDeviceWaitsUntilItIsFree) {
    fs::path locks = dir / "locks", dev = write("ttyUSB0", "");
    int ready[2], release[2];
    ASSERT_EQ(::pipe(ready), 0);
    ASSERT_EQ(::pipe(release), 0);
    pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        auto l = DeviceLock::TryAcquire(locks, dev);
        char c = std::holds_alternative<DeviceLock>(l) ? 'y' : 'n';
        (void)!::write(ready[1], &c, 1);
        (void)!::read(release[0], &c, 1);
        ::_exit(0);
    }
    char c = 0;
    ASSERT_EQ(::read(ready[0], &c, 1), 1);
    ASSERT_EQ(c, 'y');
    EXPECT_TRUE(std::holds_alternative<std::monostate>(DeviceLock::TryAcquire(locks, dev)));
    (void)!::write(release[1], "x", 1);
    auto l = DeviceLock::Acquire(locks, dev);
    EXPECT_TRUE(std::holds_alternative<DeviceLock>(l));
    int status = 0;
    ::waitpid(child, &status, 0);
    for (int fd : {ready[0], ready[1], release[0], release[1]}) ::close(fd);
}

TEST_F(MachineTest, SANDBOX006_AWaitThatIsStoppedEndsWithAnError) {
    fs::path locks = dir / "locks", dev = write("ttyUSB0", "");
    auto held = DeviceLock::TryAcquire(locks, dev);
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(held));
    auto l = DeviceLock::Acquire(locks, dev, [] { return true; });
    ASSERT_TRUE(std::holds_alternative<std::string>(l));
    EXPECT_NE(std::get<std::string>(l).find(dev.string()), std::string::npos);
}

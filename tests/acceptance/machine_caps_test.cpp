// End-to-end tests of the capabilities a machine offers (SANDBOX-005,
// SANDBOX-006, SANDBOX-007) and of the client's machine file: /dev/kvm,
// named devices one job at a time, secrets redacted and never
// fingerprinted, and the machine's CPU limit (ENGINE-005). The devices are
// pseudo-terminals and FIFOs the test creates; the jobs run the test
// program (tests/sandbox/helper.hpp).
#include "cli/main.hpp"
#include "engine/machine.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

using namespace jolt::engine;
namespace fs = std::filesystem;

namespace {

const std::string secretValue = "s3cr3t-key";

class MachineCapsTest : public ::testing::Test {
protected:
    fs::path base, ws, cache;
    std::string printed;
    std::vector<std::pair<std::string, std::string>> env;  // the client's environment

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        jolt::testing::HelperOnPath();
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".cache" / "jolt-tests" /
               ("mcaps-" + std::to_string(::getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(base);
        ws = base / "ws";
        cache = base / "cache";
        fs::create_directories(ws);
        write("jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)");
        write("rules/hosts.rules", "host jolttest\n");
        // The client's environment: this process's, without secrets.
        for (char** e = environ; *e; ++e) {
            std::string kv = *e;
            auto eq = kv.find('=');
            if (eq == std::string::npos || kv.starts_with("JOLT_SECRET_")) continue;
            env.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
        machine("");
    }
    void TearDown() override {
        std::error_code ec;
        if (!base.empty()) fs::remove_all(base, ec);
    }

    void write(const std::string& rel, const std::string& text) {
        fs::create_directories((ws / rel).parent_path());
        std::ofstream(ws / rel, std::ios::binary) << text;
    }
    // The client's machine file.
    void machine(const std::string& text) { std::ofstream(base / "machine.conf", std::ios::binary) << text; }
    static std::string read(const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }
    // A job that runs the helper command with the arguments, writing its
    // output.
    static std::string job(const std::string& output, const std::vector<std::string>& args) {
        std::string run = "[\"${host.jolttest}\", \"__jolt-test\"";
        for (const auto& a : args) run += ", \"" + a + "\"";
        return "  job {\n    outputs = [\"" + output + "\"]\n    run     = " + run + "]\n  }\n";
    }
    static std::string rule(const std::string& name, const std::string& caps, const std::string& jobs) {
        return "rule " + name + " {\n  use host.jolttest\n" + caps + jobs + "  export out { files = outputs(\"\") }\n}\n";
    }
    SessionOptions options(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.machine_file = base / "machine.conf";
        o.device_locks_dir = base / "locks";
        o.cpu_slots_dir = base / "cpus";  // not the machine's (ENGINE-005)
        o.environment = env;
        o.print = [this](const std::string& s) { printed += s; };
        return o;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        return RunSession(options(std::move(requests)));
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    fs::path out(const std::string& task, const std::string& file) const { return ws / ".jolt/out/linux-amd64-gcc" / task / "out" / file; }
    void secret(const std::string& value) {
        std::erase_if(env, [](const auto& kv) { return kv.first == "JOLT_SECRET_SIGNING_KEY"; });
        if (!value.empty()) env.emplace_back("JOLT_SECRET_SIGNING_KEY", value);
    }
    // Every file below dir that contains text.
    static std::vector<std::string> filesContaining(const fs::path& dir, const std::string& text) {
        std::vector<std::string> found;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec) && read(it->path()).find(text) != std::string::npos) found.push_back(it->path().string());
        }
        return found;
    }
};

// A pseudo-terminal: the job uses its slave as the device, the test its
// master.
struct Pty {
    int master = -1;
    std::string slave;
    Pty() {
        master = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master < 0 || ::grantpt(master) != 0 || ::unlockpt(master) != 0) return;
        if (const char* n = ::ptsname(master)) slave = n;
    }
    ~Pty() {
        if (master >= 0) ::close(master);
    }
    bool Ok() const { return !slave.empty(); }
    std::string Drain() const {
        std::string s;
        ::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL) | O_NONBLOCK);
        char buf[256];
        for (ssize_t n; (n = ::read(master, buf, sizeof buf)) > 0;) s.append(buf, static_cast<std::size_t>(n));
        return s;
    }
};

// When an interval job slept: its start and end, in nanoseconds.
std::pair<long long, long long> interval(const fs::path& p) {
    std::ifstream f(p);
    long long a = 0, b = 0;
    f >> a >> b;
    return {a, b};
}

}  // namespace

// ---------------------------------------------------------------- SANDBOX-005

TEST_F(MachineCapsTest, SANDBOX005_S01_AJobWithCapsKvmUsesDevKvm) {
    if (::access("/dev/kvm", R_OK | W_OK) != 0) GTEST_SKIP() << "the machine has no /dev/kvm the user can read and write";
    write("rules/vm.rules", rule("vm.test", "  use caps.kvm\n", job("kvm.txt", {"open", "/dev/kvm", "${out}/kvm.txt"})) +
                                rule("plain", "", job("nokvm.txt", {"open", "/dev/kvm", "${out}/nokvm.txt"})));
    write("img/jolt.build", "task img.test {\n  use rule.vm.test\n}\ntask img.plain {\n  use rule.plain\n}\n");
    auto r = run({"img.test", "img.plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(out("img.test", "kvm.txt")), "opened\n");
    // A job without the capability has no /dev/kvm.
    EXPECT_EQ(read(out("img.plain", "nokvm.txt")), "error: " + std::string(std::strerror(ENOENT)) + "\n");
}

TEST_F(MachineCapsTest, SANDBOX005_S02_AMachineWithoutKvmCantRunTheJob) {
    write("rules/vm.rules", rule("vm.test", "  use caps.kvm\n", job("kvm.txt", {"open", "/dev/kvm", "${out}/kvm.txt"})));
    write("img/jolt.build", "task img.test {\n  use rule.vm.test\n}\n");
    auto o = options({"img.test"});
    o.kvm_device = base / "no-kvm";
    printed.clear();
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("img.test@linux-amd64-gcc job kvm.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("caps.kvm"), std::string::npos) << e;
    EXPECT_NE(e.find("has no usable " + (base / "no-kvm").string()), std::string::npos) << e;
    EXPECT_FALSE(fs::exists(out("img.test", "kvm.txt")));
}

// ---------------------------------------------------------------- SANDBOX-006

TEST_F(MachineCapsTest, SANDBOX006_S01_AJobWithCapsDeviceUsesTheDeviceAndNoOther) {
    Pty board1, board2;
    if (!board1.Ok() || !board2.Ok()) GTEST_SKIP() << "can't open pseudo-terminals";
    machine("machine { devices { board1 = \"" + board1.slave + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n",
                                  job("flash.txt", {"open", board1.slave, "${out}/flash.txt", "firmware"}) + job("dev.txt", {"open", board1.slave, "${out}/dev.txt"}) +
                                      job("other.txt", {"open", board2.slave, "${out}/other.txt"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto r = run({"fw.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // It wrote to the device, and can read and write it...
    EXPECT_NE(board1.Drain().find("firmware"), std::string::npos);
    EXPECT_EQ(read(out("fw.test", "dev.txt")), "opened\n");
    // ...and no other device: the other pseudo-terminal isn't there.
    EXPECT_EQ(read(out("fw.test", "other.txt")), "error: " + std::string(std::strerror(ENOENT)) + "\n");
}

TEST_F(MachineCapsTest, SANDBOX006_S02_ADeviceIsUsedByOneJobAtATime) {
    ASSERT_EQ(::mkfifo((base / "board1").c_str(), 0600), 0);
    machine("machine {\n  cpus = 8\n  devices {\n    board1 = \"" + (base / "board1").string() + "\"\n  }\n}\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n",
                                  job("a.txt", {"interval", "${out}/a.txt", "0.4"}) + job("b.txt", {"interval", "${out}/b.txt", "0.4"})) +
                                 rule("hil.boot", "  use caps.device.board1\n", job("c.txt", {"interval", "${out}/c.txt", "0.4"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\ntask boot.test {\n  use rule.hil.boot\n}\n");
    auto r = run({"fw.test", "boot.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::pair<long long, long long>> spans = {interval(out("fw.test", "a.txt")), interval(out("fw.test", "b.txt")),
                                                          interval(out("boot.test", "c.txt"))};
    std::sort(spans.begin(), spans.end());
    for (std::size_t k = 1; k < spans.size(); ++k) {
        EXPECT_LE(spans[k - 1].second, spans[k].first) << "two jobs that use board1 ran at the same time";
    }
}

TEST_F(MachineCapsTest, SANDBOX006_S02_AJobWaitsForADeviceAnotherBuildHolds) {
    // Another build or worker of the machine holds board1 for a while: the
    // job starts only once it is free.
    ASSERT_EQ(::mkfifo((base / "board1").c_str(), 0600), 0);
    machine("machine { devices { board1 = \"" + (base / "board1").string() + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("a.txt", {"interval", "${out}/a.txt", "0"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto held = DeviceLock::TryAcquire(base / "locks", base / "board1");
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(held));
    timespec ts;
    int fds[2];
    ASSERT_EQ(::pipe(fds), 0);
    pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        // Releases it after 1 s, in another process.
        ::close(fds[0]);
        ::usleep(1000000);
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        long long t = static_cast<long long>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
        (void)!::write(fds[1], &t, sizeof t);
        ::_exit(0);
    }
    held = std::monostate{};  // the child's copy of the lock file still holds it
    ::close(fds[1]);
    auto r = run({"fw.test"});
    long long released = 0;
    ASSERT_EQ(::read(fds[0], &released, sizeof released), static_cast<ssize_t>(sizeof released));
    ::close(fds[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(interval(out("fw.test", "a.txt")).first, released);
}

TEST_F(MachineCapsTest, SANDBOX006_S03_ADeviceTheMachineDoesntDeclareCantBeUsed) {
    machine("machine { devices { board2 = \"/dev/null\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("flash.txt", {"write", "${out}/flash.txt", "x"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto r = run({"fw.test"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("fw.test@linux-amd64-gcc job flash.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("caps.device.board1"), std::string::npos) << e;
    EXPECT_NE(e.find("declares no device board1"), std::string::npos) << e;
    EXPECT_FALSE(fs::exists(out("fw.test", "flash.txt")));
}

TEST_F(MachineCapsTest, SANDBOX006_ADeviceWhosePathDoesntExistFailsTheJobNamingItThePathAndTheMachine) {
    machine("machine { devices { board1 = \"" + (base / "ttyUSB9").string() + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("flash.txt", {"write", "${out}/flash.txt", "x"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto r = run({"fw.test"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    char host[256] = {};
    ::gethostname(host, sizeof(host) - 1);
    EXPECT_NE(e.find("board1"), std::string::npos) << e;
    EXPECT_NE(e.find((base / "ttyUSB9").string()), std::string::npos) << e;
    EXPECT_NE(e.find(std::string("on the machine ") + host), std::string::npos) << e;
}

TEST_F(MachineCapsTest, SANDBOX006_TheDevicesPathIsntFingerprinted) {
    Pty a, b;
    if (!a.Ok() || !b.Ok()) GTEST_SKIP() << "can't open pseudo-terminals";
    machine("machine { devices { board1 = \"" + a.slave + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("flash.txt", {"write", "${out}/flash.txt", "x"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    ASSERT_EQ(run({"fw.test"}).exit_code, 0) << printed;
    machine("machine { devices { board1 = \"" + b.slave + "\" } }\n");
    auto r = run({"fw.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed, "") << "found in the cache";
}

TEST_F(MachineCapsTest, SANDBOX006_S05_TheMachineFileSetsTheMachinesCpuLimit) {
    machine("machine { cpus = 2 }\n");
    std::string jobs;
    for (int k = 0; k < 6; ++k) jobs += job("i" + std::to_string(k) + ".txt", {"interval", "${out}/i" + std::to_string(k) + ".txt", "0.3"});
    write("rules/many.rules", rule("many", "", jobs));
    write("many/jolt.build", "task many {\n  use rule.many\n}\n");
    auto r = run({"many"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    std::vector<std::pair<long long, int>> events;
    for (int k = 0; k < 6; ++k) {
        auto [s, e] = interval(out("many", "i" + std::to_string(k) + ".txt"));
        ASSERT_GT(e, s);
        events.emplace_back(s, 1);
        events.emplace_back(e, -1);
    }
    std::sort(events.begin(), events.end());  // an end before a start at the same time
    int now = 0, most = 0;
    for (const auto& [t, d] : events) most = std::max(most, now += d);
    EXPECT_LE(most, 2);
    EXPECT_GE(most, 1);
}

TEST_F(MachineCapsTest, SANDBOX006_ACpusThatIsntAnIntegerOfAtLeast1StopsTheBuildBeforeItStarts) {
    machine("machine {\n  cpus = 0\n}\n");
    write("rules/many.rules", rule("many", "", job("i.txt", {"write", "${out}/i.txt", "x"})));
    write("many/jolt.build", "task many {\n  use rule.many\n}\n");
    auto r = run({"many"});
    EXPECT_EQ(r.exit_code, 2);
    std::string e = errors(r);
    EXPECT_NE(e.find((base / "machine.conf").string() + ":2:"), std::string::npos) << e;
    EXPECT_NE(e.find("cpus = 0"), std::string::npos) << e;
    EXPECT_FALSE(fs::exists(out("many", "i.txt")));
}

// ---------------------------------------------------------------- SANDBOX-007

namespace {

// The Background's rule.sign.binary, with jobs that show what they got.
std::string signRules(const std::string& jobs) {
    return "rule sign.binary {\n  use host.jolttest\n  use caps.secret.signing_key\n" + jobs + "  export out { files = outputs(\"\") }\n}\n";
}

}  // namespace

TEST_F(MachineCapsTest, SANDBOX007_S01_AJobGetsItsSecretAsAnEnvironmentVariableAndAFile) {
    secret(secretValue);
    write("rules/sign.rules", signRules(job("env.txt", {"getenv", "JOLT_SECRET_SIGNING_KEY", "${out}/env.txt"}) +
                                        job("file.txt", {"copy", "/tmp/secrets/signing_key", "${out}/file.txt"}) +
                                        job("other.txt", {"getenv", "JOLT_SECRET_OTHER", "${out}/other.txt"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    env.emplace_back("JOLT_SECRET_OTHER", "not-granted");
    auto r = run({"app.signed"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(out("app.signed", "env.txt")), secretValue);
    EXPECT_EQ(read(out("app.signed", "file.txt")), secretValue);
    // Nothing else of the machine's secrets.
    EXPECT_EQ(read(out("app.signed", "other.txt")), "unset");
}

TEST_F(MachineCapsTest, SANDBOX007_S01_ASecretFromTheSecretsDirectory) {
    fs::create_directories(base / "secrets");
    ::chmod((base / "secrets").c_str(), 0700);
    std::ofstream(base / "secrets" / "signing_key") << "from-the-file";
    ::chmod((base / "secrets" / "signing_key").c_str(), 0600);
    machine("machine { secrets_dir = \"" + (base / "secrets").string() + "\" }\n");
    write("rules/sign.rules", signRules(job("env.txt", {"getenv", "JOLT_SECRET_SIGNING_KEY", "${out}/env.txt"}) + job("print.txt", {"env", "${out}/print.txt"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto r = run({"app.signed"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(out("app.signed", "env.txt")), "from-the-file");
    EXPECT_NE(printed.find("JOLT_SECRET_SIGNING_KEY=****"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("from-the-file"), std::string::npos) << printed;
}

TEST_F(MachineCapsTest, SANDBOX007_S02_TheSecretsValueIsRedactedFromOutputAndLogs) {
    secret(secretValue);
    // The job prints its environment, and its value once more.
    write("rules/sign.rules", signRules(job("print.txt", {"env", "${out}/print.txt"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto o = options({"app.signed"});
    o.verbosity = 2;  // -vv
    printed.clear();
    auto r = RunSession(o);
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The output shows **** where the value would be...
    EXPECT_NE(printed.find("JOLT_SECRET_SIGNING_KEY=****"), std::string::npos) << printed;
    EXPECT_EQ(printed.find(secretValue), std::string::npos) << printed;
    // ...and so do the logs; the value is in no file of the workspace's
    // .jolt (logs, outputs) or of the local cache (artifacts, the output
    // stored with them, the digest index).
    // The build's jolt.log and its job's log (ENGINE-006).
    std::string logs;
    std::error_code lec;
    for (auto it = fs::recursive_directory_iterator(ws / ".jolt/log", lec); !lec && it != fs::recursive_directory_iterator(); it.increment(lec)) {
        if (it->is_regular_file(lec)) logs += read(it->path());
    }
    EXPECT_GE(filesContaining(ws / ".jolt/log", "JOLT_SECRET_SIGNING_KEY=****").size(), 2u) << "jolt.log and the job's log";
    EXPECT_NE(logs.find("JOLT_SECRET_SIGNING_KEY=****"), std::string::npos) << logs;
    EXPECT_EQ(filesContaining(ws / ".jolt", secretValue), std::vector<std::string>{});
    EXPECT_EQ(filesContaining(cache, secretValue), std::vector<std::string>{});
    // Nor in any fingerprint...
    for (const auto& i : r.instances) {
        for (const auto& f : i.fingerprints) EXPECT_EQ(f.find(secretValue), std::string::npos);
    }
    // ...or jolt inspect's output, which names only the capability.
    ::setenv("JOLT_SECRET_SIGNING_KEY", secretValue.c_str(), 1);
    gopp::bytes::Buffer iout, ierr;
    int code = jolt::cli::Main({"inspect", "app.signed"}, ws, iout, ierr);
    ::unsetenv("JOLT_SECRET_SIGNING_KEY");
    std::string inspected = iout.String().str() + ierr.String().str();
    EXPECT_EQ(code, 0) << inspected;
    EXPECT_EQ(inspected.find(secretValue), std::string::npos) << inspected;
}

TEST_F(MachineCapsTest, SANDBOX007_S03_AMissingSecretFailsTheBuildBeforeItStarts) {
    secret("");
    write("rules/sign.rules", signRules(job("sig.txt", {"write", "${out}/sig.txt", "signed"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto r = run({"app.signed"});
    EXPECT_NE(r.exit_code, 0) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("signing_key"), std::string::npos) << e;
    EXPECT_NE(e.find("JOLT_SECRET_SIGNING_KEY"), std::string::npos) << e;
    EXPECT_NE(e.find("secrets_dir"), std::string::npos) << e;
    // No job ran.
    EXPECT_EQ(printed.find("succeeded"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("failed app.signed"), std::string::npos) << printed;
    EXPECT_FALSE(fs::exists(out("app.signed", "sig.txt")));
}

TEST_F(MachineCapsTest, SANDBOX007_S04_ChangingTheSecretsValueDoesntChangeTheFingerprint) {
    secret(secretValue);
    write("rules/sign.rules", signRules(job("sig.txt", {"write", "${out}/sig.txt", "signed"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto first = run({"app.signed"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    secret("another-value");
    auto r = run({"app.signed"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(printed, "") << "found in the cache";
    ASSERT_EQ(r.instances.size(), first.instances.size());
    EXPECT_EQ(r.instances.at(0).fingerprints, first.instances.at(0).fingerprints);
}

TEST_F(MachineCapsTest, SANDBOX007_ASecretsDirectoryOthersCanReadIsRefused) {
    fs::create_directories(base / "secrets");
    ::chmod((base / "secrets").c_str(), 0755);
    std::ofstream(base / "secrets" / "signing_key") << "v";
    machine("machine { secrets_dir = \"" + (base / "secrets").string() + "\" }\n");
    secret("");
    write("rules/sign.rules", signRules(job("sig.txt", {"write", "${out}/sig.txt", "signed"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto r = run({"app.signed"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("chmod 700 " + (base / "secrets").string()), std::string::npos) << errors(r);
}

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
#include <gopp/bufio.hpp>
#include <gopp/os.hpp>
#include <gopp/os/exec.hpp>
#if !defined(_WIN32)
#include <gopp/pty.hpp>
#endif
#if !defined(_WIN32)
#include <gopp/sys/unix.hpp>
#endif
#include <gopp/syscall.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <sstream>
#include <vector>


extern char** environ;

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const std::string secretValue = "s3cr3t-key";

class MachineCapsTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::vector<std::pair<std::string, std::string>> env;  // the client's environment

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!jolt::testing::OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        jolt::testing::HelperOnPath();
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests", "mcaps-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        MkdirAll(ws);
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
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text) {
        WriteFile(Join(ws, rel), text);
    }
    // The client's machine file.
    void machine(const std::string& text) { WriteFile(Join(base, "machine.conf"), text); }
    static std::string read(const std::string& p) {
        return ReadFile(p);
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
        // No stage line, however loaded the machine is (ENGINE-006).
        o.stage_after = std::chrono::hours(1);
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.machine_file = Join(base, "machine.conf");
        o.device_locks_dir = Join(base, "locks");
        o.cpu_slots_dir = Join(base, "cpus");  // not the machine's (ENGINE-005)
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
    std::string out(const std::string& task, const std::string& file) const { return Join(ws, ".jolt/out/linux-amd64-gcc", task, "out", file); }
    void secret(const std::string& value) {
        std::erase_if(env, [](const auto& kv) { return kv.first == "JOLT_SECRET_SIGNING_KEY"; });
        if (!value.empty()) env.emplace_back("JOLT_SECRET_SIGNING_KEY", value);
    }
    // Every file below dir that contains text.
    static std::vector<std::string> filesContaining(const std::string& dir, const std::string& text) {
        std::vector<std::string> found;
        for (const auto& rel : WalkTree(dir)) {
            std::string p = Join(dir, rel);
            if (IsRegular(p) && read(p).find(text) != std::string::npos) found.push_back(p);
        }
        return found;
    }
};

// A pseudo-terminal: the job uses its slave as the device, the test its
// master.
#if !defined(_WIN32)
struct Pty {
    gopp::ptr<gopp::os::File> master;
    std::string slave;
    Pty() {
        auto [m, tty, err] = gopp::pty::Open();
        if (err) return;
        master = m;
        slave = tty->Name().view();
        tty->Close();  // only the job opens the slave
    }
    ~Pty() {
        if (master) master->Close();
    }
    bool Ok() const { return !slave.empty(); }
    // What the master holds now, without waiting for more: its descriptor
    // is non-blocking (it is on the poller).
    std::string Drain() const {
        std::string s;
        auto [rc, err] = master->SyscallConn();
        if (err) return s;
        rc->Control([&](gopp::uintptr fd) {
            std::array<gopp::byte, 256> buf{};
            for (int n; (n = gopp::syscall::Read(static_cast<int>(fd), buf).first) > 0;) s.append(gopp::asStringView(std::span<const gopp::byte>(buf.data(), static_cast<std::size_t>(n))));
        });
        return s;
    }
};
#endif

// When an interval job slept: its start and end, in nanoseconds.
std::pair<long long, long long> interval(const std::string& p) {
    std::istringstream f(ReadFile(p));
    long long a = 0, b = 0;
    f >> a >> b;
    return {a, b};
}

}  // namespace

// ---------------------------------------------------------------- SANDBOX-005

TEST_F(MachineCapsTest, SANDBOX005_S01_AJobWithCapsKvmUsesDevKvm) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices and /dev/kvm (docs/windows-port.md)";
#else
    if (gopp::unix::Access("/dev/kvm", gopp::unix::R_OK_ | gopp::unix::W_OK_)) GTEST_SKIP() << "the machine has no /dev/kvm the user can read and write";
    write("rules/vm.rules", rule("vm.test", "  use caps.kvm\n", job("kvm.txt", {"open", "/dev/kvm", "${out}/kvm.txt"})) +
                                rule("plain", "", job("nokvm.txt", {"open", "/dev/kvm", "${out}/nokvm.txt"})));
    write("img/jolt.build", "task img.test {\n  use rule.vm.test\n}\ntask img.plain {\n  use rule.plain\n}\n");
    auto r = run({"img.test", "img.plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(read(out("img.test", "kvm.txt")), "opened\n");
    // A job without the capability has no /dev/kvm.
    EXPECT_EQ(read(out("img.plain", "nokvm.txt")), "error: " + std::string(std::strerror(ENOENT)) + "\n");
#endif
}

TEST_F(MachineCapsTest, SANDBOX005_S02_AMachineWithoutKvmCantRunTheJob) {
    write("rules/vm.rules", rule("vm.test", "  use caps.kvm\n", job("kvm.txt", {"open", "/dev/kvm", "${out}/kvm.txt"})));
    write("img/jolt.build", "task img.test {\n  use rule.vm.test\n}\n");
    auto o = options({"img.test"});
    o.kvm_device = Join(base, "no-kvm");
    printed.clear();
    auto r = RunSession(o);
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    EXPECT_NE(e.find("img.test@linux-amd64-gcc job kvm.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("caps.kvm"), std::string::npos) << e;
    EXPECT_NE(e.find("has no usable " + Join(base, "no-kvm")), std::string::npos) << e;
    EXPECT_FALSE(Exists(out("img.test", "kvm.txt")));
}

// ---------------------------------------------------------------- SANDBOX-006

TEST_F(MachineCapsTest, SANDBOX006_S01_AJobWithCapsDeviceUsesTheDeviceAndNoOther) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices and /dev/kvm (docs/windows-port.md)";
#else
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
#endif
}

TEST_F(MachineCapsTest, SANDBOX006_S02_ADeviceIsUsedByOneJobAtATime) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices and /dev/kvm (docs/windows-port.md)";
#else
    ASSERT_FALSE(gopp::syscall::Mkfifo(Join(base, "board1"), 0600));
    machine("machine {\n  cpus = 8\n  devices {\n    board1 = \"" + Join(base, "board1") + "\"\n  }\n}\n");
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
#endif
}

TEST_F(MachineCapsTest, SANDBOX006_S02_AJobWaitsForADeviceAnotherBuildHolds) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices and /dev/kvm (docs/windows-port.md)";
#else
    // Another build or worker of the machine holds board1 for a while: the
    // job starts only once it is free.
    ASSERT_FALSE(gopp::syscall::Mkfifo(Join(base, "board1"), 0600));
    machine("machine { devices { board1 = \"" + Join(base, "board1") + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("a.txt", {"interval", "${out}/a.txt", "0"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto held = DeviceLock::TryAcquire(Join(base, "locks"), Join(base, "board1"));
    ASSERT_TRUE(std::holds_alternative<DeviceLock>(held));
    held = std::monostate{};
    // Another process takes it, and releases it after 1 s: the test
    // program's hold-device, which prints "held", then when it released it.
    auto holder = gopp::os::exec::Command(jolt::testing::HelperProgram(), jolt::testing::helperArg, "hold-device", Join(base, "locks"),
                                          Join(base, "board1"), "1");
    auto [pipe, perr] = holder->StdoutPipe();
    ASSERT_FALSE(perr);
    ASSERT_FALSE(holder->Start());
    gopp::bufio::Reader lines(pipe);
    auto [first, ferr] = lines.ReadString('\n');
    ASSERT_EQ(first, "held\n") << (ferr ? ferr.Error().view() : "");
    auto r = run({"fw.test"});
    auto [last, lerr] = lines.ReadString('\n');
    ASSERT_FALSE(lerr) << lerr.Error().view();
    long long released = std::stoll(std::string(last.view()));
    holder->Wait();
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_GE(interval(out("fw.test", "a.txt")).first, released);
#endif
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
    EXPECT_FALSE(Exists(out("fw.test", "flash.txt")));
}

TEST_F(MachineCapsTest, SANDBOX006_ADeviceWhosePathDoesntExistFailsTheJobNamingItThePathAndTheMachine) {
    machine("machine { devices { board1 = \"" + Join(base, "ttyUSB9") + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("flash.txt", {"write", "${out}/flash.txt", "x"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    auto r = run({"fw.test"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    std::string e = errors(r);
    auto [host, herr] = gopp::os::Hostname();
    EXPECT_NE(e.find("board1"), std::string::npos) << e;
    EXPECT_NE(e.find(Join(base, "ttyUSB9")), std::string::npos) << e;
    EXPECT_NE(e.find("on the machine " + host.str()), std::string::npos) << e;
}

TEST_F(MachineCapsTest, SANDBOX006_TheDevicesPathIsntFingerprinted) {
#if defined(_WIN32)
    GTEST_SKIP() << "Linux only: devices and /dev/kvm (docs/windows-port.md)";
#else
    Pty a, b;
    if (!a.Ok() || !b.Ok()) GTEST_SKIP() << "can't open pseudo-terminals";
    machine("machine { devices { board1 = \"" + a.slave + "\" } }\n");
    write("rules/hil.rules", rule("hil.flash", "  use caps.device.board1\n", job("flash.txt", {"write", "${out}/flash.txt", "x"})));
    write("fw/jolt.build", "task fw.test {\n  use rule.hil.flash\n}\n");
    ASSERT_EQ(run({"fw.test"}).exit_code, 0) << printed;
    machine("machine { devices { board1 = \"" + b.slave + "\" } }\n");
    auto r = run({"fw.test"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(WithoutClientWork(printed), "") << "found in the cache";
#endif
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
    EXPECT_NE(e.find(Join(base, "machine.conf") + ":2:"), std::string::npos) << e;
    EXPECT_NE(e.find("cpus = 0"), std::string::npos) << e;
    EXPECT_FALSE(Exists(out("many", "i.txt")));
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
    MkdirAll(Join(base, "secrets"));
    Chmod(Join(base, "secrets"), 0700);
    WriteFile(Join(base, "secrets", "signing_key"), "from-the-file");
    Chmod(Join(base, "secrets", "signing_key"), 0600);
    machine("machine { secrets_dir = \"" + Join(base, "secrets") + "\" }\n");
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
    for (const auto& rel : WalkTree(Join(ws, ".jolt/log"))) {
        if (IsRegular(Join(ws, ".jolt/log", rel))) logs += read(Join(ws, ".jolt/log", rel));
    }
    EXPECT_GE(filesContaining(Join(ws, ".jolt/log"), "JOLT_SECRET_SIGNING_KEY=****").size(), 2u) << "jolt.log and the job's log";
    EXPECT_NE(logs.find("JOLT_SECRET_SIGNING_KEY=****"), std::string::npos) << logs;
    EXPECT_EQ(filesContaining(Join(ws, ".jolt"), secretValue), std::vector<std::string>{});
    EXPECT_EQ(filesContaining(cache, secretValue), std::vector<std::string>{});
    // Nor in any fingerprint...
    for (const auto& i : r.instances) {
        for (const auto& f : i.fingerprints) EXPECT_EQ(f.find(secretValue), std::string::npos);
    }
    // ...or jolt inspect's output, which names only the capability.
    gopp::os::Setenv("JOLT_SECRET_SIGNING_KEY", secretValue);
    gopp::bytes::Buffer iout, ierr;
    int code = jolt::cli::Main({"inspect", "app.signed"}, ws, iout, ierr);
    gopp::os::Unsetenv("JOLT_SECRET_SIGNING_KEY");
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
    EXPECT_EQ(WithoutClientWork(printed).find("succeeded"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("failed app.signed"), std::string::npos) << printed;
    EXPECT_FALSE(Exists(out("app.signed", "sig.txt")));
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
    EXPECT_EQ(WithoutClientWork(printed), "") << "found in the cache";
    ASSERT_EQ(r.instances.size(), first.instances.size());
    EXPECT_EQ(r.instances.at(0).fingerprints, first.instances.at(0).fingerprints);
}

TEST_F(MachineCapsTest, SANDBOX007_ASecretsDirectoryOthersCanReadIsRefused) {
    MkdirAll(Join(base, "secrets"));
    Chmod(Join(base, "secrets"), 0755);
    WriteFile(Join(base, "secrets", "signing_key"), "v");
    machine("machine { secrets_dir = \"" + Join(base, "secrets") + "\" }\n");
    secret("");
    write("rules/sign.rules", signRules(job("sig.txt", {"write", "${out}/sig.txt", "signed"})));
    write("app/jolt.build", "task app.signed {\n  use rule.sign.binary\n}\n");
    auto r = run({"app.signed"});
    EXPECT_NE(r.exit_code, 0);
    EXPECT_NE(errors(r).find("chmod 700 " + Join(base, "secrets")), std::string::npos) << errors(r);
}

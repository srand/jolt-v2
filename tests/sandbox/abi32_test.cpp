// Tests of 32-bit programs and registered emulators in a job's sandbox
// (SANDBOX-010, ADR-0008): the seccomp filter accepts the 32-bit ABI the
// CPU runs, with its own numbers, and the supervisor reports its path and
// network calls as it does the machine's own; binfmt_misc's registrations,
// and a program whose emulator isn't in the sandbox.
#include "sandbox/sandbox.hpp"

#include "ident/run.hpp"
#include "sandbox/elf32.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/record.hpp"
#include "sandbox/seccomp.hpp"

#include <gopp/os.hpp>
#include <gopp/sys/unix.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>

using namespace jolt::sandbox;
using jolt::testing::Join;
using jolt::testing::ReadFile;
using jolt::testing::WriteFile;
namespace os = gopp::os;
namespace unix = gopp::unix;

namespace {

// ---- the filter, run on calls as the kernel runs it

constexpr gopp::uint32 allow = unix::SECCOMP_RET_ALLOW_, notify = unix::SECCOMP_RET_USER_NOTIF_,
                       enosys = unix::SECCOMP_RET_ERRNO_ | static_cast<gopp::uint32>(ENOSYS);
constexpr gopp::uint32 archArm = 0x40000028;

// What the classic BPF program returns for a call of arch numbered nr
// whose first argument is arg0: the instructions the filter uses (loads of
// seccomp_data's words, jumps, returns).
gopp::uint32 verdict(const std::vector<unix::SockFilter>& p, gopp::uint32 arch, gopp::uint32 nr, gopp::uint64 arg0 = 0) {
    unix::SeccompData d;
    d.Nr = static_cast<gopp::int32>(nr);
    d.Arch = arch;
    d.Args[0] = arg0;
    const auto* words = reinterpret_cast<const unsigned char*>(&d);
    gopp::uint32 a = 0;
    for (std::size_t pc = 0; pc < p.size(); ++pc) {
        const auto& f = p[pc];
        switch (f.Code) {
        case unix::BPF_LD_ | unix::BPF_W_ | unix::BPF_ABS_: std::memcpy(&a, words + f.K, 4); break;
        case unix::BPF_JMP_ | unix::BPF_JEQ_ | unix::BPF_K_: pc += a == f.K ? f.Jt : f.Jf; break;
        case unix::BPF_JMP_ | unix::BPF_JGE_ | unix::BPF_K_: pc += a >= f.K ? f.Jt : f.Jf; break;
        case unix::BPF_JMP_ | unix::BPF_JA_: pc += f.K; break;
        case unix::BPF_RET_ | unix::BPF_K_: return f.K;
        default: ADD_FAILURE() << "an instruction the test doesn't know: " << f.Code; return 0;
        }
    }
    ADD_FAILURE() << "the program ran off its end";
    return 0;
}

// Whether the machine runs i386 programs: the test program runs the i386
// one, outside any sandbox.
std::string i386Program(const std::string& dir) {
    const std::string p = Join(dir, "hello32");
    WriteFile(p, jolt::testing::I386Program(), 0755);
    return p;
}

bool runsI386(const std::string& prog) { return jolt::ident::Output({prog}).value_or("") == "hello\n"; }

class Abi32Test : public ::testing::Test {
protected:
    std::string dir, prog;

    void SetUp() override {
#if !defined(__x86_64__)
        GTEST_SKIP() << "the i386 program runs on x86-64";
#endif
        if (auto why = Unavailable()) GTEST_SKIP() << *why;
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home = os::Getenv("HOME").str();
        dir = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                   "abi32-" + std::to_string(os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        jolt::testing::RemoveAll(dir);
        for (const char* d : {"ws/bin", "ws/gen", "out", "tmp", "home", "scratch"}) jolt::testing::MkdirAll(Join(dir, d));
        WriteFile(Join(dir, "ws/gen/secret.txt"), "secret\n");
        prog = i386Program(Join(dir, "ws/bin"));
        if (!runsI386(prog)) GTEST_SKIP() << "the kernel doesn't run i386 programs (no IA32 emulation)";
    }
    void TearDown() override {
        if (!dir.empty()) jolt::testing::RemoveAll(dir);
    }

    Spec spec(std::vector<std::string> args) {
        Spec s;
        s.argv = {prog};
        s.argv.insert(s.argv.end(), args.begin(), args.end());
        s.env = {{"PATH", "/nonexistent"}, {"HOME", Join(dir, "home")}, {"TMPDIR", Join(dir, "tmp")}};
        s.cwd = Join(dir, "out");
        s.mounts = {Mount{prog, false}, Mount{Join(dir, "out"), true}};
        s.tmp = Join(dir, "tmp");
        s.home = Join(dir, "home");
        s.scratch = Join(dir, "scratch");
        s.watched = {Join(dir, "ws")};
        s.timeout = std::chrono::seconds(30);
        return s;
    }
    static std::string listed(const Result& r) {
        std::string s;
        for (const auto& v : r.violations) s += v.access + " " + v.target + "\n";
        return s;
    }
};

}  // namespace

TEST(SANDBOX010, TheFilterAcceptsTheMachinesAbiAndThe32BitOne) {
    const auto p = seccomp::Program(false, true);
#if defined(__x86_64__)
    constexpr gopp::uint32 x64 = unix::AUDIT_ARCH_X86_64_, i386 = unix::AUDIT_ARCH_I386_;
    // x86-64: openat (257) and connect (42) to the listener, write (1)
    // allowed, io_uring_setup (425) and open_by_handle_at (304) refused, and
    // x32's numbers (bit 30) refused.
    EXPECT_EQ(verdict(p, x64, 257), notify);
    EXPECT_EQ(verdict(p, x64, 42), notify);
    EXPECT_EQ(verdict(p, x64, 1), allow);
    EXPECT_EQ(verdict(p, x64, 425), enosys);
    EXPECT_EQ(verdict(p, x64, 304), enosys);
    EXPECT_EQ(verdict(p, x64, 0x40000000 | 257), enosys);
    EXPECT_EQ(verdict(p, x64, 0x40000000 | 1), enosys);
    // i386, by its own numbers: open (5), stat64 (195), openat (295),
    // execve (11), connect (362), sendto (369), sendmsg (370) to the
    // listener; write (4), brk (45), set_thread_area (243) and mmap2 (192)
    // allowed; io_uring_setup (425) and open_by_handle_at (342) refused.
    for (gopp::uint32 nr : {5u, 195u, 295u, 11u, 362u, 369u, 370u, 345u, 300u, 383u, 437u}) EXPECT_EQ(verdict(p, i386, nr), notify) << nr;
    for (gopp::uint32 nr : {4u, 45u, 243u, 192u, 1u, 3u}) EXPECT_EQ(verdict(p, i386, nr), allow) << nr;
    EXPECT_EQ(verdict(p, i386, 425), enosys);
    EXPECT_EQ(verdict(p, i386, 342), enosys);
    // socketcall (102): connect (3), sendto (11), sendmsg (16) and sendmmsg
    // (20) to the listener; socket (1), bind (2), recv (10) allowed.
    for (gopp::uint64 c : {3u, 11u, 16u, 20u}) EXPECT_EQ(verdict(p, i386, 102, c), notify) << c;
    for (gopp::uint64 c : {1u, 2u, 10u}) EXPECT_EQ(verdict(p, i386, 102, c), allow) << c;
    // Any other architecture's calls are refused.
    EXPECT_EQ(verdict(p, archArm, 4), enosys);
    EXPECT_EQ(verdict(p, unix::AUDIT_ARCH_AARCH64_, 64), enosys);
#elif defined(__aarch64__)
    constexpr gopp::uint32 a64 = unix::AUDIT_ARCH_AARCH64_;
    // AArch64: openat (56) and connect (203) to the listener, write (64)
    // allowed, io_uring_setup (425) and open_by_handle_at (265) refused.
    EXPECT_EQ(verdict(p, a64, 56), notify);
    EXPECT_EQ(verdict(p, a64, 203), notify);
    EXPECT_EQ(verdict(p, a64, 64), allow);
    EXPECT_EQ(verdict(p, a64, 425), enosys);
    EXPECT_EQ(verdict(p, a64, 265), enosys);
    // AArch32: open (5), openat (322), stat64 (195), connect (283) to the
    // listener; write (4) allowed; io_uring_setup (425) and
    // open_by_handle_at (371) refused.
    for (gopp::uint32 nr : {5u, 322u, 195u, 283u, 290u, 296u}) EXPECT_EQ(verdict(p, archArm, nr), notify) << nr;
    EXPECT_EQ(verdict(p, archArm, 4), allow);
    EXPECT_EQ(verdict(p, archArm, 425), enosys);
    EXPECT_EQ(verdict(p, archArm, 371), enosys);
    EXPECT_EQ(verdict(p, unix::AUDIT_ARCH_I386_, 4), enosys);
#endif
}

TEST(SANDBOX010, WithTheMachinesNetworkThe32BitNetworkCallsAreAllowed) {
    const auto p = seccomp::Program(true, true);
#if defined(__x86_64__)
    constexpr gopp::uint32 i386 = unix::AUDIT_ARCH_I386_;
    EXPECT_EQ(verdict(p, i386, 362), allow);
    EXPECT_EQ(verdict(p, i386, 102, 3), allow);
    EXPECT_EQ(verdict(p, i386, 5), notify);
    EXPECT_EQ(verdict(p, unix::AUDIT_ARCH_X86_64_, 42), allow);
#endif
}

// SANDBOX-010 rule 2: a job with caps.sandbox has no listener, and its
// filter accepts the same ABIs, refusing what each refuses.
TEST(SANDBOX010, WithoutDetectionThe32BitAbiRunsAndRefusesWhatTheMachinesDoes) {
    const auto p = seccomp::Program(false, false);
#if defined(__x86_64__)
    constexpr gopp::uint32 i386 = unix::AUDIT_ARCH_I386_, x64 = unix::AUDIT_ARCH_X86_64_;
    for (gopp::uint32 nr : {5u, 4u, 45u, 362u}) EXPECT_EQ(verdict(p, i386, nr), allow) << nr;
    EXPECT_EQ(verdict(p, i386, 102, 3), allow);
    EXPECT_EQ(verdict(p, i386, 425), enosys);
    EXPECT_EQ(verdict(p, i386, 342), enosys);
    EXPECT_EQ(verdict(p, x64, 257), allow);
    EXPECT_EQ(verdict(p, x64, 425), enosys);
    EXPECT_EQ(verdict(p, x64, 0x40000000 | 1), enosys);
#endif
}

TEST(SANDBOX010, TheRecordingFilterSendsThe32BitListingsToo) {
    const auto p = seccomp::RecordProgram();
#if defined(__x86_64__)
    constexpr gopp::uint32 i386 = unix::AUDIT_ARCH_I386_;
    for (gopp::uint32 nr : {141u, 220u, 89u, 5u, 195u}) EXPECT_EQ(verdict(p, i386, nr), notify) << nr;
    // With the machine's network: no socket call goes to the listener.
    EXPECT_EQ(verdict(p, i386, 102, 3), allow);
    EXPECT_EQ(verdict(p, i386, 362), allow);
    EXPECT_EQ(verdict(p, unix::AUDIT_ARCH_X86_64_, 217), notify);
#endif
}

// ---- binfmt_misc's registrations

TEST(SANDBOX010, TheRegistrationsOfBinfmtMiscAreRead) {
    const std::string dir = Join(jolt::testing::TempDir(), "binfmt-" + std::to_string(os::Getpid()));
    jolt::testing::RemoveAll(dir);
    WriteFile(Join(dir, "status"), "enabled\n");
    WriteFile(Join(dir, "register"), "");
    WriteFile(Join(dir, "qemu-arm"), "enabled\ninterpreter /usr/bin/qemu-arm\nflags: POF\noffset 0\n"
                                     "magic 7f454c4601010100000000000000000002002800\nmask ffffffffffffff00fffffffffffffffffeffffff\n");
    WriteFile(Join(dir, "wine"), "enabled\ninterpreter /usr/bin/wine\nflags: \nextension .exe\n");
    WriteFile(Join(dir, "off"), "disabled\ninterpreter /usr/bin/off\nflags: F\noffset 0\nmagic 4f4646\n");
    auto e = Emulators(dir);
    ASSERT_EQ(e.size(), 2u);
    std::sort(e.begin(), e.end(), [](const Emulator& a, const Emulator& b) { return a.name < b.name; });
    EXPECT_EQ(e[0].name, "qemu-arm");
    EXPECT_EQ(e[0].interpreter, "/usr/bin/qemu-arm");
    EXPECT_TRUE(e[0].fixed);
    EXPECT_EQ(e[0].magic.size(), 20u);
    EXPECT_EQ(e[1].name, "wine");
    EXPECT_FALSE(e[1].fixed);
    EXPECT_EQ(e[1].extension, "exe");
    // What each runs.
    const std::string arm = jolt::testing::ArmProgram();
    EXPECT_TRUE(Runs(e[0], "test-arm", arm));
    EXPECT_FALSE(Runs(e[0], "hello32", jolt::testing::I386Program()));
    EXPECT_FALSE(Runs(e[0], "short", arm.substr(0, 10)));
    EXPECT_TRUE(Runs(e[1], "setup.exe", "MZ"));
    EXPECT_FALSE(Runs(e[1], "setup.exe.txt", "MZ"));
    // binfmt_misc disabled, or not mounted: none.
    WriteFile(Join(dir, "status"), "disabled\n");
    EXPECT_TRUE(Emulators(dir).empty());
    EXPECT_TRUE(Emulators(Join(dir, "nothing")).empty());
    jolt::testing::RemoveAll(dir);
}

// ---- i386 programs in the sandbox

TEST_F(Abi32Test, SANDBOX010_S01_AnI386ProgramRunsInTheSandbox) {
    Result r = jolt::sandbox::Run(spec({}));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "hello\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // Its own file, which it may read, it opens.
    r = jolt::sandbox::Run(spec({prog}));
    EXPECT_EQ(r.output, "found\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(Abi32Test, SANDBOX010_S02_AnI386ProgramReadingAHiddenFileIsReportedLikeA64BitOne) {
    const std::string secret = Join(dir, "ws/gen/secret.txt");
    Result r = jolt::sandbox::Run(spec({secret}));
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "missing\n");
    EXPECT_EQ(r.violations, (std::vector<Violation>{{"read", secret}})) << listed(r);
    // Relative to its working directory too.
    Spec s = spec({"../ws/gen/secret.txt"});
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "missing\n");
    EXPECT_EQ(r.violations, (std::vector<Violation>{{"read", secret}})) << listed(r);
}

TEST_F(Abi32Test, SANDBOX010_S03_AnI386ProgramConnectingIsReportedLikeA64BitOne) {
    // socketcall's SYS_CONNECT, SYS_SENDTO and SYS_SENDMSG (a 32-bit
    // msghdr), and the call connect.
    for (std::vector<std::string> args : {std::vector<std::string>{"a", "b"}, std::vector<std::string>{"a", "b", "c"},
                                          std::vector<std::string>{"a", "b", "c", "d"}, std::vector<std::string>{"a", "b", "c", "d", "e"}}) {
        Result r = jolt::sandbox::Run(spec(args));
        ASSERT_FALSE(r.error) << *r.error;
        EXPECT_EQ(r.output, "unreachable\n") << args.size();
        EXPECT_EQ(r.violations, (std::vector<Violation>{{"connect", "93.184.216.34:80"}})) << args.size() << ": " << listed(r);
    }
}

TEST_F(Abi32Test, SANDBOX010_WithTheMachinesNetworkAnI386ProgramsConnectionIsNoViolation) {
    Spec s = spec({"a", "b", "c"});  // a UDP datagram, which needs no answer
    s.network = true;
    s.watched.clear();
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

TEST_F(Abi32Test, SANDBOX010_S01_WithCapsSandboxAnI386ProgramRunsToo) {
    Spec s = spec({});
    s.detect = false;
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.output, "hello\n");
    s = spec({Join(dir, "ws/gen/secret.txt")});
    s.detect = false;
    r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.output, "missing\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
}

// DIST-005: the recorder records an i386 program's paths as a 64-bit one's.
TEST_F(Abi32Test, SANDBOX010_TheRecorderRecordsAnI386ProgramsPaths) {
    const std::string secret = Join(dir, "ws/gen/secret.txt");
    std::vector<std::string> seen;
    auto run = RunRecording(prog, {secret}, dir, {{"PATH", "/nonexistent"}}, [&](const seccomp::PathUse& u) { seen.push_back(u.path); });
    if (!run.recorded) GTEST_SKIP() << "can't record: " << run.why;
    EXPECT_EQ(run.out.value_or(""), "found\n");
    EXPECT_NE(std::find(seen.begin(), seen.end(), secret), seen.end());
}

// ---- emulators (SANDBOX-010 rules 3 to 5)

// A program a registration without the F flag runs, whose interpreter
// isn't in the sandbox, is reported with its emulator; with the
// interpreter in the sandbox it isn't. The registration is the test's:
// the kernel has none for it, so the program fails to run either way.
TEST_F(Abi32Test, SANDBOX010_S06_AProgramWhoseEmulatorIsntInTheSandboxIsNamedWithIt) {
    const std::string emu = Join(dir, "emu/fake-emulator");
    WriteFile(emu, "#!/bin/false\n", 0755);
    const std::string program = Join(dir, "ws/bin/test-fake");
    WriteFile(program, "JOLTFAKE\n", 0755);
    Emulator e{.name = "fake", .interpreter = emu, .fixed = false, .offset = 0, .magic = "JOLTFAKE", .mask = "", .extension = ""};
    Spec s = spec({});
    s.argv = {program};
    s.mounts.push_back(Mount{program, false});
    s.emulators = {e};
    Result r = jolt::sandbox::Run(s);
    EXPECT_EQ(r.missing_emulators, (std::vector<Result::MissingEmulator>{{program, emu}}));
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    // A script whose interpreter is that program: the kernel runs it
    // without another execve.
    const std::string script = Join(dir, "ws/bin/run-fake");
    WriteFile(script, "#! " + program + " -x\n", 0755);
    Spec viaScript = s;
    viaScript.argv = {script};
    viaScript.mounts.push_back(Mount{script, false});
    r = jolt::sandbox::Run(viaScript);
    EXPECT_EQ(r.missing_emulators, (std::vector<Result::MissingEmulator>{{program, emu}}));
    // With its interpreter there, as caps.emulation shows it.
    s.mounts.push_back(Mount{emu, false});
    r = jolt::sandbox::Run(s);
    EXPECT_TRUE(r.missing_emulators.empty());
    // With the F flag, whatever the sandbox holds.
    s = spec({});
    s.argv = {program};
    s.mounts.push_back(Mount{program, false});
    e.fixed = true;
    s.emulators = {e};
    r = jolt::sandbox::Run(s);
    EXPECT_TRUE(r.missing_emulators.empty());
}

// SANDBOX-010-S04: an ARM program runs through qemu-arm registered with the
// F flag, in any sandbox.
TEST_F(Abi32Test, SANDBOX010_S04_AnArmProgramRunsThroughAnEmulatorRegisteredWithF) {
    const std::string arm = Join(dir, "ws/bin/test-arm");
    WriteFile(arm, jolt::testing::ArmProgram(), 0755);
    bool fixed = false;
    for (const auto& e : Emulators()) fixed = fixed || (e.fixed && Runs(e, "test-arm", jolt::testing::ArmProgram()));
    if (!fixed) GTEST_SKIP() << "no emulator of ARM programs is registered with binfmt_misc with the F flag";
    Spec s = spec({});
    s.argv = {arm};
    s.mounts.push_back(Mount{arm, false});
    s.emulators = Emulators();
    Result r = jolt::sandbox::Run(s);
    ASSERT_FALSE(r.error) << *r.error;
    EXPECT_EQ(r.exit_code, 0) << r.output;
    EXPECT_EQ(r.output, "hello arm\n");
    EXPECT_TRUE(r.violations.empty()) << listed(r);
    EXPECT_TRUE(r.missing_emulators.empty());
}

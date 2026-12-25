// End-to-end tests of 32-bit programs and emulated programs in jobs
// (SANDBOX-010): an i386 program from the workspace runs in its job's
// sandbox and is checked like a 64-bit one; caps.emulation shows binfmt_misc's
// interpreters in the sandbox, and a program whose emulator isn't there
// fails its job naming it. The tests register nothing with the kernel:
// those of emulation use a binfmt_misc directory of their own
// (SessionOptions::binfmt_dir), or skip without a matching registration.
#include "engine/session.hpp"
#include "sandbox/elf32.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include "ident/run.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

class EmulationTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    std::optional<std::string> binfmt;  // the session's binfmt_misc directory; the machine's if unset

    void SetUp() override {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
        if (!OnPath("g++")) GTEST_SKIP() << "no g++ for the configuration's toolchain";
        if (!OnPath("sh")) GTEST_SKIP() << "no sh on PATH";
        HelperOnPath();
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "emu-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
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
        // A rule that runs a program of the workspace with arguments,
        // keeping what it prints in out.txt.
        write("rules/run.rules", R"(host sh

rule run.program {
  param prog: path
  param args: list<string> = []
  use host.sh
  job {
    inputs  = [prog]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "\"$0\" \"$@\" > ${out}/out.txt", prog] + args
  }
  export out { files = outputs(".txt") }
}

rule run.emulated {
  param prog: path
  use host.sh
  use caps.emulation
  job {
    inputs  = [prog]
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "\"$0\" > ${out}/out.txt", prog]
  }
  export out { files = outputs(".txt") }
}

rule run.check {
  param file: string
  use host.sh
  use caps.emulation
  job {
    outputs = ["out.txt"]
    run     = ["${host.sh}", "-c", "if test -r \"$0\"; then echo readable; else echo missing; fi > ${out}/out.txt", file]
  }
  export out { files = outputs(".txt") }
}
)");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }

    void write(const std::string& rel, const std::string& text, unsigned perm = 0666) { WriteFile(Join(ws, rel), text, perm); }
    // jolt build --audit (SANDBOX-011): a test that expects a sandbox
    // violation asks for an audit.
    std::optional<bool> audit;
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.audit = audit;
        o.stage_after = std::chrono::hours(1);
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.cpu_slots_dir = Join(base, "cpus");
        o.binfmt_dir = binfmt;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string out(const std::string& task) const { return Join(ws, ".jolt/out/linux-amd64-gcc", task, "out/out.txt"); }
    // bin/hello32, if the machine runs i386 programs.
    bool i386() {
        write("bin/hello32", I386Program(), 0755);
        return jolt::ident::Output({Join(ws, "bin/hello32")}).value_or("") == "hello\n";
    }
    // A binfmt_misc directory of the test's with one enabled registration
    // of programs that start with JOLTFAKE, flags as given, whose
    // interpreter is a file of the test's outside the workspace.
    std::string fakeBinfmt(const std::string& flags) {
        const std::string dir = Join(base, "binfmt_misc"), emu = Join(base, "emu", "qemu-fake");
        WriteFile(emu, "fake emulator\n", 0755);
        WriteFile(Join(dir, "status"), "enabled\n");
        WriteFile(Join(dir, "register"), "");
        WriteFile(Join(dir, "qemu-fake"), "enabled\ninterpreter " + emu + "\nflags: " + flags + "\noffset 0\nmagic 4a4f4c5446414b45\n");
        binfmt = dir;
        return emu;
    }
};

}  // namespace

TEST_F(EmulationTest, SANDBOX010_S01_AnI386ProgramRunsInAJobsSandbox) {
#if !defined(__x86_64__)
    GTEST_SKIP() << "the i386 program runs on x86-64";
#endif
    if (!i386()) GTEST_SKIP() << "the kernel doesn't run i386 programs (no IA32 emulation)";
    write("t/jolt.build", "task t {\n  use rule.run.program { prog = \"../bin/hello32\" }\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("t")), "hello\n");
}

TEST_F(EmulationTest, SANDBOX010_S02_AnI386ProgramReadingAFileOutsideItsInputsIsReported) {
    audit = true;
#if !defined(__x86_64__)
    GTEST_SKIP() << "the i386 program runs on x86-64";
#endif
    if (!i386()) GTEST_SKIP() << "the kernel doesn't run i386 programs (no IA32 emulation)";
    write("secret/id_rsa", "secret\n");
    const std::string secret = Join(ws, "secret/id_rsa");
    write("t/jolt.build", "task t {\n  use rule.run.program {\n    prog = \"../bin/hello32\"\n    args = [\"" + secret + "\"]\n  }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the sandbox forbids what it tried: read " + secret), std::string::npos) << e;
    EXPECT_FALSE(Exists(out("t")));
}

TEST_F(EmulationTest, SANDBOX010_S03_AnI386ProgramConnectingThroughSocketcallIsReported) {
    audit = true;
#if !defined(__x86_64__)
    GTEST_SKIP() << "the i386 program runs on x86-64";
#endif
    if (!i386()) GTEST_SKIP() << "the kernel doesn't run i386 programs (no IA32 emulation)";
    write("t/jolt.build", "task t {\n  use rule.run.program {\n    prog = \"../bin/hello32\"\n    args = [\"a\", \"b\"]\n  }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("the sandbox forbids what it tried: connect to 93.184.216.34:80"), std::string::npos) << e;
}

// With the machine's own registrations: an ARM program and qemu-arm.
TEST_F(EmulationTest, SANDBOX010_S04_AnArmProgramRunsThroughAnEmulatorRegisteredWithF) {
    const std::string arm = ArmProgram();
    bool fixed = false;
    for (const auto& e : jolt::sandbox::Emulators()) fixed = fixed || (e.fixed && jolt::sandbox::Runs(e, "test-arm", arm));
    if (!fixed) GTEST_SKIP() << "no emulator of ARM programs is registered with binfmt_misc with the F flag";
    write("bin/test-arm", arm, 0755);
    write("armtest/jolt.build", "task armtest {\n  use rule.run.program { prog = \"../bin/test-arm\" }\n}\n");
    auto r = run({"armtest"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("armtest")), "hello arm\n");
}

TEST_F(EmulationTest, SANDBOX010_S05_WithCapsEmulationAnEmulatorRegisteredWithoutFRuns) {
    const std::string arm = ArmProgram();
    bool unfixed = false, fixed = false;
    for (const auto& e : jolt::sandbox::Emulators()) {
        if (!jolt::sandbox::Runs(e, "test-arm", arm)) continue;
        (e.fixed ? fixed : unfixed) = true;
    }
    if (!unfixed || fixed) GTEST_SKIP() << "no emulator of ARM programs is registered with binfmt_misc without the F flag (and none with it)";
    write("bin/test-arm", arm, 0755);
    write("armtest/jolt.build", "task armtest {\n  use rule.run.emulated { prog = \"../bin/test-arm\" }\n}\n");
    auto r = run({"armtest"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("armtest")), "hello arm\n");
}

// The test's registration, without F: a job with caps.emulation reads its
// interpreter at its path, which isn't one of its inputs; one without it
// doesn't have it.
TEST_F(EmulationTest, SANDBOX010_S05_WithCapsEmulationTheInterpreterIsInTheSandboxAndNoInput) {
    audit = true;
    const std::string emu = fakeBinfmt("");
    write("t/jolt.build", "task t {\n  use rule.run.check { file = \"" + emu + "\" }\n}\n");
    auto r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("t")), "readable\n");
    // The emulator's identity isn't fingerprinted (rule 7): changing it
    // runs nothing.
    WriteFile(emu, "another fake emulator\n", 0755);
    r = run({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(WithoutClientWork(printed), "");
    // Without the capability it isn't there: below the user's home, as the
    // test's files are, checking it is a violation (SANDBOX-001).
    write("rules/plain.rules", "rule plain.check {\n  param file: string\n  use host.sh\n  job {\n    outputs = [\"out.txt\"]\n"
                               "    run     = [\"${host.sh}\", \"-c\", \"if test -r \\\"$0\\\"; then echo readable; else echo missing; fi > ${out}/out.txt\", file]\n"
                               "  }\n  export out { files = outputs(\".txt\") }\n}\n");
    write("p/jolt.build", "task p {\n  use rule.plain.check { file = \"" + emu + "\" }\n}\n");
    r = run({"p"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find("the sandbox forbids what it tried: read " + emu), std::string::npos) << errors(r);
}

// The test's registration, without F, of programs that start with
// JOLTFAKE: the job runs one without caps.emulation.
TEST_F(EmulationTest, SANDBOX010_S06_WithoutCapsEmulationTheEmulatorIsNamedInTheError) {
    audit = true;
    const std::string emu = fakeBinfmt("PO");
    write("bin/test-arm", "JOLTFAKE\n", 0755);
    write("armtest/jolt.build", "task armtest {\n  use rule.run.program { prog = \"../bin/test-arm\" }\n}\n");
    auto r = run({"armtest"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("armtest@linux-amd64-gcc job out.txt"), std::string::npos) << e;
    EXPECT_NE(e.find("bin/test-arm runs through the emulator " + emu), std::string::npos) << e;
    EXPECT_NE(e.find("caps.emulation"), std::string::npos) << e;
    // Registered with F, the kernel opened it: no such error.
    fakeBinfmt("F");
    r = run({"armtest"});
    EXPECT_EQ(errors(r).find("runs through the emulator"), std::string::npos) << errors(r);
}

TEST_F(EmulationTest, SANDBOX010_S07_ACapsEmulationJobOnAMachineWithoutEmulatorsFailsBeforeItRuns) {
    binfmt = Join(base, "no-binfmt");
    write("t/jolt.build", "task t {\n  use rule.run.check { file = \"/\" }\n}\n");
    auto r = run({"t"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    const std::string e = errors(r);
    EXPECT_NE(e.find("t@linux-amd64-gcc job out.txt: caps.emulation: no emulator is registered with binfmt_misc"), std::string::npos) << e;
    EXPECT_FALSE(Exists(out("t")));
    // Nor with binfmt_misc mounted and nothing enabled in it.
    MkdirAll(*binfmt);
    WriteFile(Join(*binfmt, "status"), "enabled\n");
    WriteFile(Join(*binfmt, "register"), "");
    WriteFile(Join(*binfmt, "off"), "disabled\ninterpreter /usr/bin/off\nflags: F\noffset 0\nmagic 4f4646\n");
    r = run({"t"});
    EXPECT_EQ(r.exit_code, 1) << printed;
    EXPECT_NE(errors(r).find("no emulator is registered with binfmt_misc"), std::string::npos) << errors(r);
}

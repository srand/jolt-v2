// End-to-end tests of rule.zig.executable, rule.zig.library and
// rule.zig.test (ZIG-001, ZIG-002), with the zig on PATH (ZIG-001 rule 1,
// SANDBOX-001 rule 3). They skip with a message on a machine without zig;
// nix-shell provides zig 0.14 (shell.nix). S09, the workers' zig toolchains,
// is in cluster_test.cpp.
#include "acceptance/compose.hpp"
#include "engine/session.hpp"
#include "ident/run.hpp"
#include "ident/rust.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <regex>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

// An argument as text: its text, ${placeholder} and path segments.
std::string plain(const jolt::dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

class ZigTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;
    // What the jobs' commands wrote to stdout and to stderr (ENGINE-006
    // rules 7 and 28).
    std::string jobStdout, jobStderr;
    std::string version;  // the zig on PATH's, as 0.14.1
    std::string minor;    // as 0.14

    void SetUp() override {
        auto v = jolt::ident::Output({"zig", "version"});
        if (!v || v->empty() || !std::isdigit(static_cast<unsigned char>((*v)[0]))) GTEST_SKIP() << "no zig on PATH: the Zig rules aren't tested (ZIG-001)";
        version = v->substr(0, v->find_first_of(" \n"));
        minor = version.substr(0, version.find('.', version.find('.') + 1));
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "zig-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        workspace("[\"gcc\", \"zig014\"]");
        write("hello/jolt.build", "task hello {\n  use rule.zig.executable { name = \"hello\" }\n}\n");
        write("hello/main.zig", "const std = @import(\"std\");\nconst util = @import(\"util.zig\");\n\npub fn main() void {\n    std.debug.print(\"{s}\\n\", .{util.greeting});\n}\n");
        write("hello/util.zig", "pub const greeting = \"hello\";\n");
    }
    void TearDown() override {
        if (base.empty()) return;
        MakeTreeWritable(base);
        RemoveAll(base);
    }

    // The workspace of the Background: the toolchain zig014 of the zig on
    // PATH's version, and linux-amd64 with the toolchains given.
    void workspace(const std::string& toolchain, const std::string& more = "", const std::string& definitions = "") {
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64\n  rules          = \"rules\"\n}\n\nconfig linux-amd64 {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = " +
                                    toolchain + "\n}\n" + more);
        write("rules/toolchains.rules", "toolchain zig014 : zig { version = \"" + minor + "\" }\n" + definitions);
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    int verbosity = 0;
    bool force = false;
    SessionResult run(std::vector<std::string> requests, const std::string& in = {}) {
        printed.clear();
        jobStdout.clear();
        jobStderr.clear();
        SessionOptions o;
        o.verbosity = verbosity;
        o.cwd = in.empty() ? ws : in;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.run_jobs = true;
        o.force = force;
        o.print = [this](const std::string& s) { printed += s; };
        o.print_job = [this](const std::string& line, const std::vector<jolt::sandbox::OutputPart>& output) {
            printed += line + jolt::sandbox::JoinOutput(output);
            for (const auto& p : output) (p.to_stderr ? jobStderr : jobStdout) += p.data;
        };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    static bool ranOne(const SessionResult& r, const std::string& part) {
        return std::any_of(r.jobs.begin(), r.jobs.end(), [&](const auto& j) { return j.kind == "job" && j.name.find(part) != std::string::npos; });
    }
    // The run arguments of the jobs of a kind, as text, one per line.
    static std::string command(const SessionResult& r, const std::string& kind) {
        std::string out;
        for (const auto& i : r.instances) {
            for (const auto& j : i.jobs) {
                if (j.kind != kind) continue;
                for (const auto& a : j.run) out += plain(a) + "\n";
            }
        }
        return out;
    }
    static std::vector<std::string> fingerprints(const SessionResult& r, const std::string& kind) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) {
            for (std::size_t k = 0; k < i.jobs.size() && k < i.fingerprints.size(); ++k) {
                if (i.jobs[k].kind == kind) out.push_back(i.fingerprints[k]);
            }
        }
        return out;
    }
    std::string out(const std::string& rel, const std::string& config = "linux-amd64") const { return Join(ws, ".jolt/out/" + config + "/" + rel); }
    std::string runProgram(const std::string& p) { return jolt::ident::Output({p}).value_or("(failed)"); }

    // The tests of ZIG-002's Background.
    void testTask() {
        write("parse/jolt.build", "task parse.test {\n  param filter: string = \"\"\n  use rule.zig.test { filter = filter }\n}\n");
        writeTests("try std.testing.expect(parse(\"42\") == 42);");
    }
    void writeTests(const std::string& number) {
        write("parse/main.zig", "const std = @import(\"std\");\n\nfn parse(s: []const u8) u32 {\n    return std.fmt.parseInt(u32, s, 10) catch 0;\n}\n\n"
                                "test \"parse empty input\" {\n    try std.testing.expect(parse(\"\") == 0);\n}\n\n"
                                "test \"parse number\" {\n    " + number + "\n}\n");
    }
};

}  // namespace

TEST_F(ZigTest, ZIG001_S01_AZigProgramIsBuiltAndPublishedAsTheTasksProgram) {
    auto r = run({"hello@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "zig.build");
    for (const char* s : {"build-exe\nhello/main.zig\n--name\nhello\n", "-O\nDebug\n", "-target\nx86_64-linux\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    EXPECT_EQ(std::count_if(r.jobs.begin(), r.jobs.end(), [](const auto& j) { return j.kind == "job" && j.name.find("zig.build") != std::string::npos; }), 1)
        << printed;
    EXPECT_EQ(runProgram(out("hello/bin/hello")), "hello\n");
    // The zig toolchain's library directory is read without breaking a
    // sandbox rule (SANDBOX-001 rule 3).
    EXPECT_EQ(printed.find("sandbox"), std::string::npos) << printed;
}

// ENGINE-006 rules 7 and 28: zig's compile error, on its stderr, reaches
// the client as the job's stderr, through Jolt's Zig helper.
TEST_F(ZigTest, ENGINE006_ACompileErrorOfZigIsTheJobsStderr) {
    write("hello/util.zig", "pub const greeting: u32 = \"hello\";\n");
    auto r = run({"hello@linux-amd64"});
    ASSERT_NE(r.exit_code, 0) << printed;
    EXPECT_NE(jobStderr.find("error:"), std::string::npos) << "stderr:\n" << jobStderr << "\nstdout:\n" << jobStdout;
    EXPECT_EQ(jobStdout.find("error:"), std::string::npos) << jobStdout;
}

TEST_F(ZigTest, ZIG001_S02_OnlyAFileBelowTheRootsDirectoryBuildsTheProgramAgain) {
    ASSERT_EQ(run({"hello@linux-amd64"}).exit_code, 0) << printed;
    write("hello/util.zig", "pub const greeting = \"edited\";\n");
    auto r = run({"hello@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(ranOne(r, "zig.build")) << printed;
    EXPECT_EQ(runProgram(out("hello/bin/hello")), "edited\n");
    write("README.md", "# a workspace\n");
    auto again = run({"hello@linux-amd64"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_FALSE(ranOne(again, "zig.build")) << printed;
}

TEST_F(ZigTest, ZIG001_S03_AConfigurationWithoutAZigToolchainCantBuildZig) {
    workspace("\"gcc\"");
    auto r = run({"hello@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"\"hello\"", "rule.zig.executable", "\"linux-amd64\"", "names no zig toolchain"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

// S04: a definition of another version than the zig on PATH's (here 0.13,
// which no machine of the tests has, rather than a zig 0.13.0 on PATH).
TEST_F(ZigTest, ZIG001_S04_AZigOfAnotherVersionIsNotUsed) {
    workspace("[\"gcc\", \"zig013\"]", "", "toolchain zig013 : zig { version = \"0.13\" }\n");
    if (version.starts_with("0.13")) GTEST_SKIP() << "the zig on PATH is 0.13";
    auto r = run({"hello@linux-amd64"});
    EXPECT_EQ(r.exit_code, 2);
    const std::string e = errors(r);
    for (const std::string& s : {std::string("\"zig013\""), std::string("0.13"), version}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_FALSE(ranOne(r, "zig.build")) << printed;
}

TEST_F(ZigTest, ZIG001_S05_TheConfigurationsArchCrossCompilesTheProgram) {
    workspace("[\"gcc\", \"zig014\"]",
              "\nconfig linux-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = [\"zig014\"]\n  exec {\n    os   = \"linux\"\n"
              "    arch = \"amd64\"\n  }\n}\n");
    auto r = run({"hello@linux-arm64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(command(r, "zig.build").find("-target\naarch64-linux\n"), std::string::npos) << command(r, "zig.build");
    const std::string elf = ReadFile(out("hello/bin/hello", "linux-arm64"));
    ASSERT_GT(elf.size(), 20u);
    EXPECT_EQ(elf.substr(0, 4), "\x7f" "ELF");
    EXPECT_EQ(static_cast<unsigned char>(elf[18]) | (static_cast<unsigned char>(elf[19]) << 8), 0xB7);  // EM_AARCH64
}

TEST_F(ZigTest, ZIG001_S06_WithCcAZigProgramCallsACLibraryOfADependency) {
    auto machine = jolt::ident::Output({"gcc", "-dumpmachine"});
    ASSERT_TRUE(machine);
    const std::string abi = jolt::ident::TripleEnvironment(machine->substr(0, machine->find('\n')));
    ASSERT_FALSE(abi.empty()) << *machine;
    write("crc/jolt.build", "task crc {\n  use rule.cxx.library\n  cxx.sources = [\"crc.c\"]\n  cxx.headers = [\"include/crc.h\"]\n"
                            "  export headers { incpaths = [\"include\"] }\n}\n");
    write("crc/include/crc.h", "unsigned crc32(unsigned x);\n");
    write("crc/crc.c", "#include \"crc.h\"\nunsigned crc32(unsigned x) { return x * 7u; }\n");
    write("hello/jolt.build", "task hello {\n  requires = [crc]\n  use rule.zig.executable { name = \"hello\" }\n  zig.cc = true\n}\n");
    write("hello/main.zig", "const std = @import(\"std\");\nconst c = @cImport(@cInclude(\"crc.h\"));\n\npub fn main() void {\n"
                            "    std.debug.print(\"{d}\\n\", .{c.crc32(6)});\n}\n");
    auto r = run({"hello@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "zig.build");
    for (const std::string& s : {std::string("-target\nx86_64-linux${zig.abi}\n"), std::string("-I\ncrc/include\n"), std::string("libcrc.a\n"), std::string("-lc\n")}) {
        EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    }
    EXPECT_EQ(runProgram(out("hello/bin/hello")), "42\n");
    // Built for the C/C++ toolchain's abi: for musl, a static program with
    // no dynamic loader of glibc's.
    if (abi == "musl") {
        EXPECT_EQ(ReadFile(out("hello/bin/hello")).find("ld-linux"), std::string::npos);
    }
}

TEST_F(ZigTest, ZIG001_S07_ACProgramLinksAZigLibrary) {
    write("zcrc/jolt.build", "task zcrc {\n  use rule.zig.library { root = \"crc.zig\" }\n  export headers {\n    files    = [\"zcrc.h\"]\n    incpaths = [\".\"]\n  }\n}\n");
    write("zcrc/crc.zig", "export fn crc32(x: c_uint) c_uint {\n    return x *% 7;\n}\n");
    write("zcrc/zcrc.h", "unsigned crc32(unsigned x);\n");
    write("tool/jolt.build", "task tool {\n  requires = [zcrc]\n  use rule.cxx.executable\n  cxx.sources = [\"tool.c\"]\n}\n");
    write("tool/tool.c", "#include <stdio.h>\n#include \"zcrc.h\"\nint main(void) { printf(\"%u\\n\", crc32(6)); return 0; }\n");
    auto r = run({"zcrc@linux-amd64", "tool@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(IsRegular(out("zcrc/archive/libcrc.a"))) << printed;
    EXPECT_EQ(printed.find("undefined"), std::string::npos) << printed;
    EXPECT_EQ(runProgram(out("tool/bin/tool")), "42\n");
}

TEST_F(ZigTest, ZIG001_S08_NoZigCacheOutlivesAJob) {
    std::string home(gopp::os::Getenv("HOME").view());
    const std::string userCache = Join(home, ".cache", "zig");
    const bool had = IsDir(userCache);
    const auto before = had ? WalkTree(userCache) : std::vector<std::string>{};
    force = true;
    auto first = run({"hello@linux-amd64"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(ranOne(first, "zig.build")) << printed;
    auto second = run({"hello@linux-amd64"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_TRUE(ranOne(second, "zig.build")) << printed;
    const std::string cmd = command(second, "zig.build");
    for (const char* s : {"--cache-dir\n${tmp}/zig-cache\n", "--global-cache-dir\n${tmp}/zig-global-cache\n"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    // The user's global cache is untouched.
    EXPECT_EQ(IsDir(userCache), had);
    if (had) {
        EXPECT_EQ(WalkTree(userCache), before);
    }
}

TEST_F(ZigTest, ZIG001_S10_AnEmbeddedArchNeedsATargetInTheZigToolchainsDefinition) {
    workspace("[\"gcc\", \"zig014\"]",
              "\nconfig mcu {\n  os        = \"none\"\n  arch      = \"armv7m\"\n  toolchain = [\"zig014\"]\n  exec {\n    os   = \"linux\"\n"
              "    arch = \"amd64\"\n  }\n}\n");
    auto r = run({"hello@mcu"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"\"hello\"", "\"mcu\"", "\"armv7m\"", "define a zig toolchain with target"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(ZigTest, ZIG001_S13_ARootFileThatDoesntExistIsAnEvaluationError) {
    write("hello/jolt.build", "task hello {\n  use rule.zig.executable { root = \"src/missing.zig\" }\n}\n");
    auto r = run({"hello@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"hello/src/missing.zig", "the task \"hello\"", "doesn't exist"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    // No job runs.
    EXPECT_TRUE(std::none_of(r.jobs.begin(), r.jobs.end(), [](const auto& j) { return j.kind == "job"; })) << printed;
}

TEST_F(ZigTest, ZIG001_S14_CcWithATaskProvidedCToolchainNeedsAZigTarget) {
    workspace("[\"gcc\", \"zig014\"]",
              "\nconfig linux-amd64-sdk {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"sdk\", \"zig014\"]\n}\n",
              "toolchain sdk : gcc { task = sdk }\n");
    write("rules/sdk.rules", "host sh\n\nrule sdk {\n  use host.sh\n  job {\n    outputs = [\"bin/x-gcc\", \"bin/x-g++\", \"bin/x-ar\"]\n"
                             "    run     = [\"${host.sh}\", \"-c\", \"true\"]\n  }\n}\n");
    write("sdk/jolt.build", "task sdk {\n  use rule.sdk\n  export toolchain {\n    kind = \"gcc\"\n    cc   = \"bin/x-gcc\"\n    cxx  = \"bin/x-g++\"\n    ar   = \"bin/x-ar\"\n  }\n}\n");
    write("hello/jolt.build", "task hello {\n  use rule.zig.executable { cc = true }\n}\n");
    auto r = run({"hello@linux-amd64-sdk"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"the task \"hello\"", "\"linux-amd64-sdk\"", "define a zig toolchain with target"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_TRUE(std::none_of(r.jobs.begin(), r.jobs.end(), [](const auto& j) { return j.kind == "job"; })) << printed;
    // With a definition's target, the task is evaluated (its build then
    // needs the sdk task's toolchain, which this one doesn't build).
    workspace("[\"gcc\", \"zig014\"]",
              "\nconfig linux-amd64-sdk {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = [\"sdk\", \"zigsdk\"]\n}\n",
              "toolchain sdk : gcc { task = sdk }\ntoolchain zigsdk : zig { version = \"" + minor + "\"\n  target = \"x86_64-linux-musl\" }\n");
    r = run({"hello@linux-amd64-sdk"});
    EXPECT_EQ(errors(r).find("define a zig toolchain with target"), std::string::npos) << errors(r);
}

TEST_F(ZigTest, ZIG001_S11_BuildZigIsNotUsed) {
    write("hello/build.zig", "this isn't Zig; zig build would fail on it\n");
    write("hello/build.zig.zon", ".{\n    .name = .hello,\n    .version = \"0.0.0\",\n    .dependencies = .{\n        .dep = .{\n"
                                 "            .url = \"https://zig.invalid/dep.tar.gz\",\n            .hash = \"1220aaaa\",\n        },\n    },\n}\n");
    auto r = run({"hello@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "zig.build");
    EXPECT_NE(cmd.find("build-exe\n"), std::string::npos) << cmd;
    // zig build-exe, never zig build (the helper's own first argument is
    // its mode, not a zig command).
    EXPECT_EQ(cmd.find("--\nbuild\n"), std::string::npos) << cmd;
    EXPECT_EQ(runProgram(out("hello/bin/hello")), "hello\n");
}

TEST_F(ZigTest, ZIG001_S12_TwoWorkspacesAtDifferentPathsGiveTheSameFingerprintNotTheSameBytes) {
    auto first = run({"hello@linux-amd64"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    const auto fpA = fingerprints(first, "zig.build");
    const std::string a = ReadFile(out("hello/bin/hello"));
    // The same files at another path, with an empty cache.
    const std::string wsA = ws;
    ws = Join(base, "other", "ws");
    cache = Join(base, "other", "cache");
    workspace("[\"gcc\", \"zig014\"]");
    write("hello/jolt.build", ReadFile(Join(wsA, "hello/jolt.build")));
    write("hello/main.zig", ReadFile(Join(wsA, "hello/main.zig")));
    write("hello/util.zig", ReadFile(Join(wsA, "hello/util.zig")));
    auto second = run({"hello@linux-amd64"});
    ASSERT_EQ(second.exit_code, 0) << errors(second) << printed;
    EXPECT_TRUE(ranOne(second, "zig.build")) << printed;
    EXPECT_EQ(fingerprints(second, "zig.build"), fpA);
    ASSERT_FALSE(fpA.empty());
    const std::string b = ReadFile(out("hello/bin/hello"));
    EXPECT_NE(a.find(wsA), std::string::npos);
    EXPECT_NE(b.find(ws), std::string::npos);
}

// ---- ZIG-002

TEST_F(ZigTest, ZIG002_S01_TheTestsRunAndTheirReportIsPublished) {
    testTask();
    auto r = run({"parse.test@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string cmd = command(r, "zig.test");
    EXPECT_NE(cmd.find("--\ntest\nparse/main.zig\n"), std::string::npos) << cmd;
    const std::string report = ReadFile(out("parse.test/report/parse.test.xml"));
    for (const char* s : {"name=\"main.test.parse empty input\"", "name=\"main.test.parse number\""}) EXPECT_NE(report.find(s), std::string::npos) << s << "\n" << report;
    EXPECT_EQ(report.find("<failure"), std::string::npos) << report;
}

TEST_F(ZigTest, ZIG002_S02_AFailedTestFailsTheBuildAndIsNamed) {
    testTask();
    writeTests("try std.testing.expect(parse(\"42\") == 41);");
    auto r = run({"parse.test@linux-amd64"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"parse.test", "parse number"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(e.find("parse empty input"), std::string::npos) << e;
}

TEST_F(ZigTest, ZIG002_S03_AFilterForwardedFromTheCommandLineSelectsTests) {
    testTask();
    auto r = run({"parse.test:filter='number'@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_NE(command(r, "zig.test").find("--test-filter\nnumber\n"), std::string::npos) << command(r, "zig.test");
    const std::string report = ReadFile(out("parse.test+filter=number/report/parse.test.xml"));
    EXPECT_NE(report.find("name=\"main.test.parse number\""), std::string::npos) << report;
    EXPECT_EQ(report.find("parse empty input"), std::string::npos) << report;
}

TEST_F(ZigTest, ZIG002_S04_APassingRunIsFoundInTheCache) {
    testTask();
    auto first = run({"parse.test@linux-amd64"});
    ASSERT_EQ(first.exit_code, 0) << errors(first) << printed;
    EXPECT_TRUE(ranOne(first, "zig.test")) << printed;
    auto again = run({"parse.test@linux-amd64"});
    ASSERT_EQ(again.exit_code, 0) << errors(again) << printed;
    EXPECT_FALSE(ranOne(again, "zig.test")) << printed;
    // --force runs it again (ENGINE-007).
    force = true;
    auto forced = run({"parse.test@linux-amd64"});
    ASSERT_EQ(forced.exit_code, 0) << errors(forced) << printed;
    EXPECT_TRUE(ranOne(forced, "zig.test")) << printed;
}

TEST_F(ZigTest, ZIG002_S05_TestsCantRunForAnotherPlatformThanTheExecutionPlatform) {
    testTask();
    workspace("[\"gcc\", \"zig014\"]",
              "\nconfig linux-arm64 {\n  os        = \"linux\"\n  arch      = \"arm64\"\n  toolchain = [\"zig014\"]\n  exec {\n    os   = \"linux\"\n"
              "    arch = \"amd64\"\n  }\n}\n");
    auto r = run({"parse.test@linux-arm64"});
    EXPECT_NE(r.exit_code, 0);
    const std::string e = errors(r);
    for (const char* s : {"\"parse.test\"", "\"linux-arm64\"", "Zig tests run only for the execution platform"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
}

TEST_F(ZigTest, ZIG002_S06_ASkippedTestIsReportedAsSkipped) {
    testTask();
    writeTests("return error.SkipZigTest;");
    auto r = run({"parse.test@linux-amd64"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string report = ReadFile(out("parse.test/report/parse.test.xml"));
    EXPECT_TRUE(std::regex_search(report, std::regex("name=\"main\\.test\\.parse number\"[^>]*>\\s*<skipped"))) << report;
}

// Unit tests of the Zig primitives (ZIG-001, ZIG-002): the target, the
// commands of zig.build and zig.test, zig env's lib_dir, and the helper's
// reading of zig test's output and its JUnit report. The end-to-end tests
// are in tests/acceptance/zig_test.cpp.
#include "cxx/googletest.hpp"
#include "ident/rust.hpp"
#include "ident/zig.hpp"
#include "zig/primitives.hpp"

#include <gtest/gtest.h>

using namespace jolt;

namespace {

cxx::Context context(const std::string& os = "linux", const std::string& arch = "amd64") {
    cxx::Context c;
    c.target_os = os;
    c.target_arch = arch;
    c.exec_os = "linux";
    c.exec_arch = "amd64";
    c.task_name = "hello";
    c.config_name = "linux-amd64";
    return c;
}

std::string plain(const dsl::Value& v) {
    std::string s;
    for (const auto& seg : v.segments) {
        if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
        else s += seg.text;
    }
    return s;
}

std::string command(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) s += plain(a) + " ";
    return s;
}

cxx::FieldValues fields(const std::string& root = "hello/main.zig") {
    cxx::FieldValues f;
    f["root"] = dsl::Value::Path(root);
    return f;
}

cxx::Command translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx) {
    auto r = zig::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

constexpr const char* testOutput =
    "1/4 main.test.parse empty input...OK\n"
    "2/4 main.test.parse number...FAIL (TestUnexpectedResult)\n"
    "/zig/lib/std/testing.zig:580:14: 0x104891f in expect (test)\n"
    "    if (!ok) return error.TestUnexpectedResult;\n"
    "             ^\n"
    "3/4 main.test.skipped one...SKIP\n"
    "4/4 main.test.prints...hello from test\n"
    "OK\n"
    "2 passed; 1 skipped; 1 failed.\n"
    "error: the following test command failed with exit code 1:\n"
    "c/o/a5c1efa365736bea38a587bde9dc3bc4/test --seed=0xd6813865\n";

}  // namespace

// ZIG-001 rule 5: the configuration's arch and os, without an abi.
TEST(ZIG001, S01_TheTargetIsTheConfigurationsArchAndOs) {
    auto t = zig::Target(context());
    ASSERT_EQ(t.index(), 0u);
    EXPECT_EQ(std::get<0>(t), "x86_64-linux");
    EXPECT_EQ(std::get<0>(zig::Target(context("macos", "arm64"))), "aarch64-macos");
    EXPECT_EQ(std::get<0>(zig::Target(context("none", "riscv32"))), "riscv32-freestanding");
    EXPECT_EQ(std::get<0>(zig::Target(context("windows", "amd64"))), "x86_64-windows");
    auto c = context();
    c.zig_target = "x86_64-linux-musl";
    EXPECT_EQ(std::get<0>(zig::Target(c)), "x86_64-linux-musl");
}

// ZIG-001 S05: another arch cross-compiles.
TEST(ZIG001, S05_TheConfigurationsArchIsTheTarget) {
    auto c = translate("zig.build", fields(), context("linux", "arm64"));
    EXPECT_NE(command(c).find("-target aarch64-linux "), std::string::npos) << command(c);
}

// ZIG-001 S10: an embedded arch needs a target in the definition.
TEST(ZIG001, S10_AnEmbeddedArchNeedsATargetInTheZigToolchainsDefinition) {
    for (const char* arch : {"armv6m", "armv7m", "armv7em", "armv8m.main", "xtensa"}) {
        auto ctx = context("none", arch);
        ctx.config_name = "mcu";
        auto t = zig::Target(ctx);
        ASSERT_EQ(t.index(), 1u) << arch;
        const std::string e = std::get<1>(t);
        for (const std::string& s : {std::string("\"hello\""), std::string("\"mcu\""), std::string("\"") + arch + "\"", std::string("define a zig toolchain with target")}) {
            EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
        }
        ctx.zig_target = "thumb-freestanding-eabi";
        EXPECT_EQ(std::get<0>(zig::Target(ctx)), "thumb-freestanding-eabi");
    }
}

// ZIG-001 rules 4 and 8, S01, S08: zig build-exe with its name, optimize
// mode, target, caches in the job's temp directory, and the program in
// ${out}.
TEST(ZIG001, S01_S08_TheCommandOfAProgram) {
    auto f = fields();
    f["name"] = dsl::Value::String("hello");
    auto c = translate("zig.build", f, context());
    const std::string cmd = command(c);
    for (const char* s : {"${zig.helper} build --zig=${zig} --tmp=${tmp} -- build-exe hello/main.zig --name hello -O Debug -target x86_64-linux ",
                          "--cache-dir ${tmp}/zig-cache --global-cache-dir ${tmp}/zig-global-cache ", "-femit-bin=${out}/hello "}) {
        EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    }
    EXPECT_EQ(cmd.find("-lc"), std::string::npos) << cmd;
    ASSERT_EQ(c.outputs.size(), 1u);
    EXPECT_EQ(c.outputs[0], "hello");
    // The default name is the root's stem; .exe for windows.
    auto w = translate("zig.build", fields(), context("windows", "amd64"));
    EXPECT_EQ(w.outputs[0], "main.exe");
}

// ZIG-001 rule 6: a workspace root's declared inputs are the files below
// its directory.
TEST(ZIG001, S02_TheInputsAreTheFilesBelowTheRootsDirectory) {
    auto ctx = context();
    std::string asked;
    ctx.files_below = [&](const std::string& dir) {
        asked = dir;
        return std::vector<std::string>{"hello/main.zig", "hello/util.zig"};
    };
    auto c = translate("zig.build", fields(), ctx);
    EXPECT_EQ(asked, "hello");
    ASSERT_EQ(c.inputs.size(), 2u);
    EXPECT_EQ(c.inputs[1].text, "hello/util.zig");
    // A root in a job's output is that input.
    cxx::FieldValues g;
    g["root"] = dsl::Value::Generated("gen#0", "src/main.zig");
    auto d = translate("zig.build", g, ctx);
    ASSERT_EQ(d.inputs.size(), 1u);
    EXPECT_EQ(d.inputs[0].producer, "gen#0");
}

// ZIG-001 rule 3, S13: a workspace root that doesn't exist is an error
// naming it and the task; one that exists only through a link is found by
// reading it.
TEST(ZIG001, S13_ARootFileThatDoesntExistIsAnError) {
    auto ctx = context();
    ctx.files_below = [](const std::string&) { return std::vector<std::string>{"hello/src/main.zig"}; };
    ctx.read_file = [](const std::string& p) -> std::optional<std::string> {
        if (p == "hello/src/linked.zig") return std::string("pub fn main() void {}\n");
        return std::nullopt;
    };
    auto r = zig::Translate("zig.build", fields("hello/src/missing.zig"), ctx);
    ASSERT_EQ(r.index(), 1u);
    const std::string e = std::get<1>(r);
    for (const char* s : {"\"hello/src/missing.zig\"", "the task \"hello\"", "doesn't exist"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    EXPECT_EQ(zig::Translate("zig.test", fields("hello/src/missing.zig"), ctx).index(), 1u);
    EXPECT_EQ(zig::Translate("zig.build", fields("hello/src/main.zig"), ctx).index(), 0u);
    EXPECT_EQ(zig::Translate("zig.build", fields("hello/src/linked.zig"), ctx).index(), 0u);
    // A root a job produces isn't a workspace file.
    cxx::FieldValues g;
    g["root"] = dsl::Value::Generated("gen#0", "src/missing.zig");
    EXPECT_EQ(zig::Translate("zig.build", g, ctx).index(), 0u);
}

// ZIG-001 rule 5, S14: cc = true with a C/C++ toolchain a task provides
// needs the zig definition's target.
TEST(ZIG001, S14_CcWithATaskProvidedCToolchainNeedsAZigTarget) {
    auto g = fields();
    g["cc"] = dsl::Value::Bool(true);
    auto ctx = context();
    ctx.config_name = "linux-amd64-sdk";
    ctx.has_cxx_toolchain = true;
    ctx.cxx_task_toolchain = "sdk";
    auto r = zig::Translate("zig.build", g, ctx);
    ASSERT_EQ(r.index(), 1u);
    const std::string e = std::get<1>(r);
    for (const char* s : {"the task \"hello\"", "\"linux-amd64-sdk\"", "\"sdk\"", "define a zig toolchain with target"}) {
        EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    }
    EXPECT_EQ(zig::Translate("zig.test", g, ctx).index(), 1u);
    // Without cc, or with the definition's target, it builds.
    EXPECT_EQ(zig::Translate("zig.build", fields(), ctx).index(), 0u);
    ctx.zig_target = "x86_64-linux-musl";
    EXPECT_NE(command(translate("zig.build", g, ctx)).find("-target x86_64-linux-musl "), std::string::npos);
}

// ZIG-001 rules 7 and 8: libraries' names and outputs, and cc's flags.
TEST(ZIG001, S06_S07_LibrariesAndCc) {
    auto f = fields("zcrc/crc.zig");
    f["library"] = dsl::Value::Bool(true);
    auto a = translate("zig.build", f, context());
    EXPECT_EQ(a.outputs[0], "libcrc.a");
    EXPECT_NE(command(a).find("-- build-lib zcrc/crc.zig --name crc -fcompiler-rt "), std::string::npos) << command(a);
    f["shared"] = dsl::Value::Bool(true);
    auto s = translate("zig.build", f, context());
    EXPECT_EQ(s.outputs[0], "libcrc.so");
    EXPECT_NE(command(s).find(" -dynamic "), std::string::npos) << command(s);
    EXPECT_EQ(translate("zig.build", f, context("macos", "arm64")).outputs[0], "libcrc.dylib");
    EXPECT_EQ(translate("zig.build", f, context("windows", "amd64")).outputs[0], "crc.dll");
    f["shared"] = dsl::Value::Bool(false);
    EXPECT_EQ(translate("zig.build", f, context("windows", "amd64")).outputs[0], "crc.lib");

    auto g = fields();
    g["cc"] = dsl::Value::Bool(true);
    g["incpaths"] = dsl::Value::List({dsl::Value::Generated("crc#0", "include")});
    g["defines"] = dsl::Value::List({dsl::Value::String("CRC=1")});
    g["archives"] = dsl::Value::List({dsl::Value::Generated("crc#1", "libcrc.a")});
    g["libs"] = dsl::Value::List({dsl::Value::String("m")});
    auto ctx = context();
    ctx.has_cxx_toolchain = true;
    auto c = translate("zig.build", g, ctx);
    const std::string cmd = command(c);
    for (const char* s : {"-target x86_64-linux${zig.abi} ", "-I include -DCRC=1 libcrc.a -lm -lc"}) EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    // Without a C/C++ toolchain, or with a definition's target, no abi.
    ctx.has_cxx_toolchain = false;
    EXPECT_NE(command(translate("zig.build", g, ctx)).find("-target x86_64-linux "), std::string::npos);
    ctx.has_cxx_toolchain = true;
    ctx.zig_target = "x86_64-linux-gnu";
    EXPECT_NE(command(translate("zig.build", g, ctx)).find("-target x86_64-linux-gnu "), std::string::npos);
    // The environment of the C/C++ toolchain's target (RUST-001 rule 8's reading).
    EXPECT_EQ(ident::TripleEnvironment("x86_64-unknown-linux-musl"), "musl");
    EXPECT_EQ(ident::TripleEnvironment("x86_64-linux-gnu"), "gnu");
    EXPECT_EQ(ident::TripleEnvironment("x86_64-redhat-linux"), "gnu");
    EXPECT_EQ(ident::TripleEnvironment("x86_64-pc-windows-msvc"), "msvc");
    EXPECT_EQ(ident::TripleEnvironment(""), "");
}

// ZIG-002 rules 1 and 2, S03: zig test with its filter and the report.
TEST(ZIG002, S03_TheCommandOfTheTests) {
    auto f = fields("parse/main.zig");
    f["filter"] = dsl::Value::String("number");
    auto ctx = context();
    ctx.task_name = "parse.test";
    auto c = translate("zig.test", f, ctx);
    const std::string cmd = command(c);
    for (const char* s : {"${zig.helper} test --zig=${zig} --tmp=${tmp} --suite=parse.test --report=${out}/parse.test.xml -- test parse/main.zig -O Debug",
                          "--test-filter number"}) {
        EXPECT_NE(cmd.find(s), std::string::npos) << s << "\n" << cmd;
    }
    ASSERT_EQ(c.outputs.size(), 1u);
    EXPECT_EQ(c.outputs[0], "parse.test.xml");
    f["filter"] = dsl::Value::String("");
    EXPECT_EQ(command(translate("zig.test", f, ctx)).find("--test-filter"), std::string::npos);
}

// ZIG-002 rule 5, S05: tests run only for the execution platform.
TEST(ZIG002, S05_TestsCantRunForAnotherPlatformThanTheExecutionPlatform) {
    auto ctx = context("linux", "arm64");
    ctx.task_name = "parse.test";
    ctx.config_name = "linux-arm64";
    auto r = zig::Translate("zig.test", fields(), ctx);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    const std::string e = std::get<std::string>(r);
    for (const char* s : {"\"parse.test\"", "\"linux-arm64\"", "Zig tests run only for the execution platform"}) EXPECT_NE(e.find(s), std::string::npos) << s << "\n" << e;
    // A definition's target for another arch, too.
    auto other = context();
    other.zig_target = "aarch64-linux-musl";
    EXPECT_TRUE(std::holds_alternative<std::string>(zig::Translate("zig.test", fields(), other)));
    other.zig_target = "x86_64-linux-musl";
    EXPECT_TRUE(std::holds_alternative<cxx::Command>(zig::Translate("zig.test", fields(), other)));
}

// ZIG-001 rule 1: zig env's lib_dir, in JSON (0.14) and ZON (later).
TEST(ZIG001, ZigEnvsLibDir) {
    EXPECT_EQ(ident::ZigLibDir("{\n \"zig_exe\": \"/z/bin/zig\",\n \"lib_dir\": \"/z/lib/zig\",\n \"std_dir\": \"/z/lib/zig/std\"\n}\n"), "/z/lib/zig");
    EXPECT_EQ(ident::ZigLibDir(".{\n    .zig_exe = \"/z/bin/zig\",\n    .lib_dir = \"/z/lib/zig\",\n}\n"), "/z/lib/zig");
    EXPECT_EQ(ident::ZigLibDir("{\"lib_dir\": \"C:\\\\zig\\\\lib\"}"), "C:\\zig\\lib");
    EXPECT_FALSE(ident::ZigLibDir("{}").has_value());
}

// ZIG-002 rule 3: the tests zig test's output names, passed, failed with
// the error and its stack trace, or skipped, whatever a test printed.
TEST(ZIG002, S01_S02_S06_TheTestsOfZigTestsOutput) {
    auto t = zig::ParseTestOutput(testOutput);
    ASSERT_EQ(t.size(), 4u);
    EXPECT_EQ(t[0].name, "main.test.parse empty input");
    EXPECT_EQ(t[0].status, zig::TestResult::Status::passed);
    EXPECT_EQ(t[1].name, "main.test.parse number");
    EXPECT_EQ(t[1].status, zig::TestResult::Status::failed);
    EXPECT_EQ(t[1].error, "TestUnexpectedResult");
    EXPECT_NE(t[1].output.find("testing.zig:580:14"), std::string::npos) << t[1].output;
    EXPECT_EQ(t[2].status, zig::TestResult::Status::skipped);
    EXPECT_EQ(t[3].name, "main.test.prints");
    EXPECT_EQ(t[3].status, zig::TestResult::Status::passed);
    // A test that crashed failed.
    auto crashed = zig::ParseTestOutput("1/2 main.test.a...OK\n2/2 main.test.b...thread 1 panic: reached unreachable code\n");
    ASSERT_EQ(crashed.size(), 2u);
    EXPECT_EQ(crashed[1].status, zig::TestResult::Status::failed);
    EXPECT_NE(crashed[1].output.find("panic"), std::string::npos);
    // A compile that failed ran none.
    EXPECT_TRUE(zig::ParseTestOutput("main.zig:3:5: error: use of undeclared identifier 'x'\n").empty());
}

// ZIG-002 rules 3 and 4: the report, and the failure that names the
// failed tests.
TEST(ZIG002, S02_TheReportAndTheFailureNameTheFailedTests) {
    const std::string xml = zig::JUnit("parse.test", zig::ParseTestOutput(testOutput));
    auto parsed = cxx::googletest::ParseReport(xml);
    ASSERT_TRUE(std::holds_alternative<std::vector<cxx::googletest::Suite>>(parsed)) << std::get<std::string>(parsed);
    const auto& suites = std::get<std::vector<cxx::googletest::Suite>>(parsed);
    ASSERT_EQ(suites.size(), 1u);
    EXPECT_EQ(suites[0].name, "parse.test");
    EXPECT_EQ(suites[0].failures, 1);
    EXPECT_EQ(suites[0].skipped, 1);
    ASSERT_EQ(suites[0].cases.size(), 4u);
    EXPECT_NE(xml.find("<skipped"), std::string::npos);
    dsl::DeclaredJob job;
    job.kind = "zig.test";
    const std::string e = zig::Failure(job, 1, xml, "");
    EXPECT_NE(e.find("main.test.parse number"), std::string::npos) << e;
    EXPECT_EQ(e.find("parse empty input"), std::string::npos) << e;
    // Without a report, zig's output.
    const std::string c = zig::Failure(job, 1, std::nullopt, "main.zig:3:5: error: use of undeclared identifier 'x'\n");
    EXPECT_NE(c.find("use of undeclared identifier"), std::string::npos) << c;
}

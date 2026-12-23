// End-to-end tests of the builtin rules' enum params (DSL-042): the params
// whose values are a fixed set of names have an enum type (DSL-041) and are
// set with bare names, and the value none of cxx.optimize and
// oci.compression is named off.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

class BuiltinEnumTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "builtin-enum-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n"
                                "  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n");
        write("rules/.keep", "");
        write("lib/a.cpp", "int a() { return 1; }\n");
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }
    // The Background's task lib, with more lines in its block.
    void lib(const std::string& lines) { write("lib/jolt.build", "task lib {\n  use rule.cxx.library\n  cxx.sources = [\"a.cpp\"]\n\n" + lines + "}\n"); }

    SessionResult evaluate(std::vector<std::string> requests) {
        SessionOptions o;
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = false;
        return RunSession(o);
    }
    std::pair<int, std::string> cli(std::vector<std::string> args) {
        gopp::bytes::Buffer out, err;
        int code = jolt::cli::Main(std::move(args), ws, out, err);
        return {code, out.String().str() + err.String().str()};
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    // The arguments of the instance's compile of a.cpp.
    static std::vector<std::string> compileArgs(const SessionResult& r, const std::string& instance = "lib@linux-amd64-gcc") {
        for (const auto& i : r.instances) {
            if (i.name != instance) continue;
            for (const auto& j : i.jobs) {
                if (j.kind != "cxx.compile") continue;
                std::vector<std::string> out;
                for (const auto& a : j.run) {
                    std::string s;
                    for (const auto& seg : a.segments) s += seg.kind == jolt::dsl::Segment::Kind::text ? seg.text : "<" + seg.text + ">";
                    out.push_back(s);
                }
                return out;
            }
        }
        return {"(no compile of " + instance + ")"};
    }
    static bool has(const std::vector<std::string>& args, const std::string& arg) { return std::find(args.begin(), args.end(), arg) != args.end(); }
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0) << errors(r);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
};

}  // namespace

TEST_F(BuiltinEnumTest, DSL042_S01_ABuiltinEnumParamIsSetWithABareName) {
    lib("  cxx.warnings = error\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto args = compileArgs(r);
    for (const char* a : {"-Wall", "-Wextra", "-Werror"}) EXPECT_TRUE(has(args, a)) << a << ::testing::PrintToString(args);
}

TEST_F(BuiltinEnumTest, DSL042_S01_EveryBuiltinEnumParamTakesItsNames) {
    // In a use block, by the short names, and each of rule 1's cxx params.
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library {\n    sources     = [\"a.cpp\"]\n    warnings    = strict\n    optimize    = size\n    debug_info  = true\n"
                            "    debug_level = lines\n    visibility  = hidden\n  }\n}\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto args = compileArgs(r);
    for (const char* a : {"-Wall", "-Werror", "-Os", "-g1", "-fvisibility=hidden"}) EXPECT_TRUE(has(args, a)) << a << ::testing::PrintToString(args);
}

TEST_F(BuiltinEnumTest, DSL042_S02_TheQuotedFormIsATypeErrorThatSaysToDropTheQuotes) {
    lib("  cxx.warnings = \"all\"\n");
    auto r = evaluate({"lib"});
    failsNaming(r, {"lib/jolt.build:5:", "expected enum { default, all, error, strict }, found string", "all", "without the quotes"});
    // In a use block, a preset and a requires entry's binding too.
    write("lib/jolt.build", "task lib {\n  use rule.cxx.library {\n    sources  = [\"a.cpp\"]\n    warnings = \"all\"\n  }\n}\n");
    failsNaming(evaluate({"lib"}), {"lib/jolt.build:4:", "expected enum { default, all, error, strict }, found string", "without the quotes"});
    write("lib/jolt.build", "preset loud {\n  cxx.warnings = \"all\"\n}\n\ntask lib {\n  use rule.cxx.library\n  use preset.loud\n  cxx.sources = [\"a.cpp\"]\n}\n");
    failsNaming(evaluate({"lib"}), {"lib/jolt.build:2:", "expected enum { default, all, error, strict }, found string", "without the quotes"});
}

TEST_F(BuiltinEnumTest, DSL042_S03_ANameTheParamDoesntListIsAnErrorNamingItsNames) {
    lib("  cxx.visibility = internal\n");
    auto r = evaluate({"lib"});
    failsNaming(r, {"lib/jolt.build:5:20", "cxx.visibility", "internal", "default, hidden"});
}

TEST_F(BuiltinEnumTest, DSL042_S04_AParamWhoseValuesArentAllNamesStaysAQuotedString) {
    lib("  cxx.std      = \"c++23\"\n  cxx.c_std    = \"c17\"\n  cxx.language = \"c++\"\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compileArgs(r), "-std=c++23")) << ::testing::PrintToString(compileArgs(r));
    // Written as a name, cxx.c_std is no enum: c17 is a name nothing defines.
    lib("  cxx.c_std = c17\n");
    failsNaming(evaluate({"lib"}), {"lib/jolt.build:5:", "c17"});
}

TEST_F(BuiltinEnumTest, DSL042_S05_ABuiltinPresetSetsAnEnumParam) {
    lib("  use preset.cxx.strict\n");
    auto [code, text] = cli({"inspect", "lib"});
    ASSERT_EQ(code, 0) << text;
    auto at = text.find("cxx.warnings = strict");
    ASSERT_NE(at, std::string::npos) << text;
    const std::string line = text.substr(at, text.find('\n', at) - at);
    EXPECT_NE(line.find("cxx.strict"), std::string::npos) << line;
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_TRUE(has(compileArgs(r), "-Werror")) << ::testing::PrintToString(compileArgs(r));
}

TEST_F(BuiltinEnumTest, DSL042_S06_ARequestBindsABuiltinEnumParamByName) {
    write("lib/jolt.build", "task lib {\n  param level: enum { default, all, error, strict } = default\n  use rule.cxx.library\n  cxx.sources  = [\"a.cpp\"]\n"
                            "  cxx.warnings = level\n}\n");
    auto r = evaluate({"lib:level=all"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto args = compileArgs(r, "lib:level=all@linux-amd64-gcc");
    EXPECT_TRUE(has(args, "-Wall")) << ::testing::PrintToString(args);
    EXPECT_TRUE(has(args, "-Wextra")) << ::testing::PrintToString(args);
    EXPECT_FALSE(has(args, "-Werror")) << ::testing::PrintToString(args);
}

TEST_F(BuiltinEnumTest, DSL042_S07_JoltInspectJsonShowsTheEnumTypeAndTheValueAsAString) {
    lib("  cxx.warnings = all\n");
    auto [code, text] = cli({"inspect", "--json", "lib"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("\"name\":\"cxx.warnings\",\"value\":\"all\""), std::string::npos) << text;
    // The param's type and allowed values, in the rule's definition.
    auto [rcode, rule] = cli({"inspect", "--json", "rule.cxx.library"});
    ASSERT_EQ(rcode, 0) << rule;
    EXPECT_NE(rule.find("\"name\":\"cxx.warnings\",\"type\":\"enum { default, all, error, strict }\",\"allowed\":[\"default\",\"all\",\"error\",\"strict\"],\"default\":\"default\""),
              std::string::npos)
        << rule;
    // In text, the type as written.
    auto [tcode, shown] = cli({"inspect", "rule.cxx.library"});
    ASSERT_EQ(tcode, 0) << shown;
    EXPECT_NE(shown.find("warnings: enum { default, all, error, strict } = default"), std::string::npos) << shown;
    EXPECT_NE(shown.find("optimize: enum { off, debug, speed, size } = debug"), std::string::npos) << shown;
    EXPECT_NE(shown.find("std: string in [\"c++17\", \"c++20\", \"c++23\", \"c++26\"] = \"c++20\""), std::string::npos) << shown;
}

TEST_F(BuiltinEnumTest, DSL042_S08_CxxOptimizeTakesOffWhereItTookNone) {
    lib("  cxx.optimize  = off\n  cxx.hardening = true\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto args = compileArgs(r);
    EXPECT_TRUE(has(args, "-O0")) << ::testing::PrintToString(args);
    // No _FORTIFY_SOURCE without optimization (CXX-013 rule 4).
    EXPECT_FALSE(has(args, "-D_FORTIFY_SOURCE=3")) << ::testing::PrintToString(args);
    lib("  cxx.optimize  = speed\n  cxx.hardening = true\n");
    auto fast = evaluate({"lib"});
    ASSERT_EQ(fast.exit_code, 0) << errors(fast);
    EXPECT_TRUE(has(compileArgs(fast), "-D_FORTIFY_SOURCE=3")) << ::testing::PrintToString(compileArgs(fast));
}

TEST_F(BuiltinEnumTest, DSL042_S09_TheOldNameNoneIsNoValueOfCxxOptimize) {
    lib("  cxx.optimize = \"none\"\n");
    auto r = evaluate({"lib"});
    failsNaming(r, {"lib/jolt.build:5:18", "expected enum { off, debug, speed, size }, found string"});
    EXPECT_EQ(errors(r).find("without the quotes"), std::string::npos) << errors(r);
    // The literal none: the param isn't optional (DSL-033 rule 2).
    lib("  cxx.optimize = none\n");
    failsNaming(evaluate({"lib"}), {"lib/jolt.build:5:18", "found none"});
    // A request that gives none to a param of that type names its names.
    write("lib/jolt.build", "task lib {\n  param opt: enum { off, debug, speed, size } = debug\n  use rule.cxx.library\n  cxx.sources  = [\"a.cpp\"]\n  cxx.optimize = opt\n}\n");
    failsNaming(evaluate({"lib:opt=none"}), {"opt", "none", "off", "debug", "speed", "size"});
    auto ok = evaluate({"lib:opt=off"});
    ASSERT_EQ(ok.exit_code, 0) << errors(ok);
    EXPECT_TRUE(has(compileArgs(ok, "lib:opt=off@linux-amd64-gcc"), "-O0"));
}

// Rule 4: a primitive job's fields have the same enum types.
TEST_F(BuiltinEnumTest, DSL042_Rule4_APrimitiveJobsFieldsTakeNamesAndParamsOfAnEnumType) {
    write("rules/own.rules", "rule own {\n  param sources: list<path>\n  param level: enum { all, error } = all\n  for each s in sources {\n    job cxx.compile {\n"
                             "      source   = s\n      warnings = level\n      optimize = off\n    }\n  }\n}\n");
    write("lib/jolt.build", "task lib {\n  use rule.own\n  own.sources = [\"a.cpp\"]\n  own.level   = error\n}\n");
    auto r = evaluate({"lib"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    auto args = compileArgs(r);
    EXPECT_TRUE(has(args, "-Werror")) << ::testing::PrintToString(args);
    EXPECT_TRUE(has(args, "-O0")) << ::testing::PrintToString(args);
    // A string is the type error of rule 2.
    write("rules/own.rules", "rule own {\n  param sources: list<path>\n  for each s in sources {\n    job cxx.compile {\n      source   = s\n      warnings = \"all\"\n    }\n  }\n}\n");
    write("lib/jolt.build", "task lib {\n  use rule.own\n  own.sources = [\"a.cpp\"]\n}\n");
    failsNaming(evaluate({"lib"}), {"rules/own.rules:6:", "expected enum { default, all, error, strict }, found string", "without the quotes"});
    // A name the field's type doesn't list.
    write("rules/own.rules", "rule own {\n  param sources: list<path>\n  for each s in sources {\n    job cxx.compile {\n      source   = s\n      warnings = pedantic\n    }\n  }\n}\n");
    failsNaming(evaluate({"lib"}), {"rules/own.rules:6:", "pedantic", "default, all, error, strict"});
    // A param of an enum type with a name the field's doesn't list.
    write("rules/own.rules", "rule own {\n  param sources: list<path>\n  param level: enum { all, loud } = loud\n  for each s in sources {\n    job cxx.compile {\n"
                             "      source   = s\n      warnings = level\n    }\n  }\n}\n");
    failsNaming(evaluate({"lib"}), {"rules/own.rules:7:", "loud", "default, all, error, strict"});
}

// Rule 1: the other families' params.
TEST_F(BuiltinEnumTest, DSL042_Rule1_TheBuiltinRulesDeclareTheEnumTypes) {
    struct Case {
        const char* rule;
        const char* param;
    };
    for (const Case& c : {Case{"rule.cxx.library", "debug_level: enum { full, lines } = full"}, Case{"rule.cxx.library", "visibility: enum { default, hidden } = default"},
                          Case{"rule.cxx.executable", "warnings: enum { default, all, error, strict } = default"},
                          Case{"rule.cxx.executable", "optimize: enum { off, debug, speed, size } = debug"}, Case{"rule.http.get", "redirect: enum { follow, error } = follow"}, Case{"rule.http.post", "redirect: enum { follow, error } = follow"},
                          Case{"rule.http.put", "auth: enum { bearer, basic, token } = bearer"}, Case{"rule.lint", "mode: enum { check, format } = check"},
                          Case{"rule.sbom", "format: enum { cyclonedx, spdx } = cyclonedx"},
                          Case{"rule.cmake", "build_type: enum { Debug, Release, RelWithDebInfo, MinSizeRel } = Release"},
                          Case{"rule.meson", "buildtype: enum { plain, debug, debugoptimized, release, minsize } = release"},
                          Case{"rule.zig.executable", "optimize: enum { Debug, ReleaseSafe, ReleaseFast, ReleaseSmall } = Debug"},
                          Case{"rule.zig.library", "optimize: enum { Debug, ReleaseSafe, ReleaseFast, ReleaseSmall } = Debug"},
                          Case{"rule.zig.test", "optimize: enum { Debug, ReleaseSafe, ReleaseFast, ReleaseSmall } = Debug"},
                          Case{"rule.oci.build", "compression: enum { off, gz, bz2, xz, zst, lz4 } = off"},
                          // Rule 3: these stay strings.
                          Case{"rule.cxx.library", "c_std: string in [\"c11\", \"c17\", \"c23\"] = \"c17\""},
                          Case{"rule.archive", "format: string in [\"tar\", \"tar.gz\", \"tar.zst\", \"zip\"] = \"tar.gz\""},
                          Case{"rule.cmake", "generator: string in [\"Ninja\", \"Unix Makefiles\"] = \"Ninja\""}}) {
        auto [code, text] = cli({"inspect", c.rule});
        ASSERT_EQ(code, 0) << c.rule << "\n" << text;
        EXPECT_NE(text.find(c.param), std::string::npos) << c.rule << ": " << c.param << "\n" << text;
    }
}

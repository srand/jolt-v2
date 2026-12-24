// End-to-end tests of enum types (DSL-041): a param or a let whose type is
// enum { a, b, ... } takes one of its names, written bare, in recipes, in
// requests and in a switch's cases, and counts as that name in task
// instances, fingerprints and jolt inspect.
#include "cli/main.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>

using namespace jolt::engine;
using jolt::dsl::Value;
using namespace jolt::testing;

namespace {

// The Background of DSL-041.feature: rule warn writes -W<warnings> to
// flags.txt (with the test program, host jolttest, for the shell's echo).
const char* warnRules = R"(host jolttest

rule warn {
  param warnings: enum { default, all, extra } = default
  use host.jolttest
  job {
    outputs = ["flags.txt"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/flags.txt", "-W${warnings}"]
  }
  export doc {
    files = outputs(".txt")
  }
}
)";

class EnumTest : public ::testing::Test {
protected:
    std::string ws, cache;

    void SetUp() override {
        std::string home(gopp::os::Getenv("HOME").view());
        // Not under /tmp, which the sandbox mounts over (see SandboxTest).
        std::string base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                                "enum-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        write("jolt.workspace", workspace());
        write("rules/warn.rules", warnRules);
    }
    void TearDown() override { RemoveAll(Dir(ws)); }

    static std::string workspace(const std::string& extra = "") {
        return "workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n}\n\nconfig linux-amd64-gcc {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n}\n" +
               extra;
    }
    void write(const std::string& rel, const std::string& text) { WriteFile(Join(ws, rel), text); }

    std::string printed;  // by the last session
    SessionResult session(std::vector<std::string> requests, bool jobs, std::vector<std::pair<std::string, std::string>> defaults = {}) {
        printed.clear();
        SessionOptions o;
        o.print = [this](const std::string& s) { printed += s; };
        o.cwd = ws;
        o.cache_dir = cache;
        o.requests = std::move(requests);
        o.run_jobs = jobs;
        o.defaults = std::move(defaults);
        return RunSession(o);
    }
    SessionResult evaluate(std::vector<std::string> requests) { return session(std::move(requests), false); }
    // jolt <args> through the command line, from the workspace.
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
    static const InstanceInfo* instance(const SessionResult& r, const std::string& name) {
        for (const auto& i : r.instances) {
            if (i.name == name) return &i;
        }
        return nullptr;
    }
    static std::vector<std::string> names(const SessionResult& r) {
        std::vector<std::string> out;
        for (const auto& i : r.instances) out.push_back(i.name);
        return out;
    }
    // The last argument of the one job of the instance name: what it writes.
    static std::string flag(const SessionResult& r, const std::string& name) {
        const InstanceInfo* i = instance(r, name);
        if (!i) return "(no instance " + name + " among " + ::testing::PrintToString(names(r)) + ")";
        if (i->jobs.size() != 1 || i->jobs[0].run.empty()) return "(no job)";
        const Value& last = i->jobs[0].run[i->jobs[0].run.size() - 1];
        return last.IsPlainString() ? last.Plain() : last.String();
    }
    // Expects a failure whose errors name each of what.
    static void failsNaming(const SessionResult& r, std::initializer_list<std::string> what) {
        EXPECT_NE(r.exit_code, 0) << errors(r);
        const std::string e = errors(r);
        for (const auto& w : what) EXPECT_NE(e.find(w), std::string::npos) << w << "\n" << e;
    }
};

#define NEED_SANDBOX()                                                              \
    do {                                                                            \
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;          \
        jolt::testing::HelperOnPath();                                              \
    } while (0)

}  // namespace

TEST_F(EnumTest, DSL041_S01_AnEnumParamTakesOneOfItsNamesWrittenBare) {
    NEED_SANDBOX();
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = extra\n}\n");
    auto r = session({"t"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@linux-amd64-gcc"), "-Wextra");
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/linux-amd64-gcc/t/doc/flags.txt")), "-Wextra\n");
}

TEST_F(EnumTest, DSL041_S01_EveryPlaceThatGivesTheParamAValueTakesAName) {
    // A use block, a preset, a condition and a param of the task passed on.
    write("t/jolt.build", "preset loud {\n  warn.warnings = all\n}\n\n"
                          "task a {\n  use rule.warn {\n    warnings = extra\n  }\n}\n\n"
                          "task b {\n  use preset.loud\n  use rule.warn\n}\n\n"
                          "task c {\n  param strict: bool = true\n  use rule.warn\n  warn.warnings = strict ? extra : all\n}\n\n"
                          "task d {\n  param level: enum { all, extra } = all\n  use rule.warn\n  warn.warnings = level\n}\n\n"
                          "task e {\n  use rule.warn\n  let level: enum { default, all, extra } = extra\n  warn.warnings = level\n}\n");
    auto r = evaluate({"a", "b", "c", "c:strict=false", "d", "e"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "a@linux-amd64-gcc"), "-Wextra");
    EXPECT_EQ(flag(r, "b@linux-amd64-gcc"), "-Wall");
    EXPECT_EQ(flag(r, "c@linux-amd64-gcc"), "-Wextra");
    EXPECT_EQ(flag(r, "c:strict=false@linux-amd64-gcc"), "-Wall");
    EXPECT_EQ(flag(r, "d@linux-amd64-gcc"), "-Wall");
    EXPECT_EQ(flag(r, "e@linux-amd64-gcc"), "-Wextra");
}

TEST_F(EnumTest, DSL041_S02_AnEnumParamAtItsDefaultHasTheDefaultsName) {
    write("t/jolt.build", "task t {\n  use rule.warn\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@linux-amd64-gcc"), "-Wdefault");
}

TEST_F(EnumTest, DSL041_S03_ANameTheTypeDoesntListIsAnErrorNamingTheTypesNames) {
    write("t/jolt.build", "task t {\n  use rule.warn\n\n  warn.warnings = pedantic\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"t/jolt.build:4:19", "warn.warnings", "pedantic", "default, all, extra"});
    // In the rule's use block, and from a preset, at that assignment too.
    write("t/jolt.build", "task t {\n  use rule.warn {\n    warnings = pedantic\n  }\n}\n");
    failsNaming(evaluate({"t"}), {"t/jolt.build:3:", "pedantic", "default, all, extra"});
    write("t/jolt.build", "preset loud {\n  warn.warnings = pedantic\n}\n\ntask t {\n  use preset.loud\n  use rule.warn\n}\n");
    failsNaming(evaluate({"t"}), {"t/jolt.build:2:", "warn.warnings", "pedantic", "default, all, extra"});
    // A default outside the type's names, at the default.
    write("rules/bad.rules", "rule bad {\n  param level: enum { a, b } = c\n}\n");
    write("t/jolt.build", "task t {\n  use rule.bad\n}\n");
    failsNaming(evaluate({"t"}), {"rules/bad.rules:2:", "c", "a, b"});
}

TEST_F(EnumTest, DSL041_S04_AStringWhereAnEnumValueIsExpectedIsATypeErrorWithAHint) {
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = \"extra\"\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"t/jolt.build:3:", "expected enum { default, all, extra }, found string", "extra", "without the quotes"});
}

TEST_F(EnumTest, DSL041_S05_ARequestBindsAnEnumParamByName) {
    write("t/jolt.build", "task t {\n  param level: enum { default, all, extra } = default\n  use rule.warn\n  warn.warnings = level\n}\n");
    auto r = evaluate({"t:level=all"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t:level=all@linux-amd64-gcc"), "-Wall");
    // Quoted, the same task instance; at its default, without the param.
    auto q = evaluate({"t:level='all'", "t:level=default"});
    ASSERT_EQ(q.exit_code, 0) << errors(q);
    EXPECT_EQ(flag(q, "t:level=all@linux-amd64-gcc"), "-Wall");
    EXPECT_EQ(flag(q, "t@linux-amd64-gcc"), "-Wdefault");
    // -d binds it the same way.
    auto viaD = session({"t"}, false, {{"-d t:level=extra", "t:level=extra"}});
    ASSERT_EQ(viaD.exit_code, 0) << errors(viaD);
    EXPECT_EQ(flag(viaD, "t:level=extra@linux-amd64-gcc"), "-Wextra");
}

TEST_F(EnumTest, DSL041_S05_ARequiresEntryBindsAnEnumParamByName) {
    write("t/jolt.build", "task t {\n  param level: enum { default, all, extra } = default\n  use rule.warn\n  warn.warnings = level\n}\n\n"
                          "task top {\n  let all = \"something else\"\n  requires = [t { level = all }]\n}\n\n"
                          "task bad {\n  requires = [t { level = pedantic }]\n}\n");
    auto r = evaluate({"top"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t:level=all@linux-amd64-gcc"), "-Wall");
    failsNaming(evaluate({"bad"}), {"t/jolt.build:13:27", "level", "pedantic", "default, all, extra"});
}

TEST_F(EnumTest, DSL041_S06_ARequestWithANameTheTypeDoesntListIsAnError) {
    write("t/jolt.build", "task t {\n  param level: enum { default, all, extra } = default\n  use rule.warn\n  warn.warnings = level\n}\n");
    auto r = evaluate({"t:level=pedantic"});
    failsNaming(r, {"level", "pedantic", "default", "all", "extra"});
    auto viaD = session({"t"}, false, {{"-d t:level=pedantic", "t:level=pedantic"}});
    failsNaming(viaD, {"-d t:level=pedantic", "pedantic", "default", "all", "extra"});
    EXPECT_EQ(viaD.exit_code, 2) << errors(viaD);
}

TEST_F(EnumTest, DSL041_S07_ASwitchOnAnEnumValueTakesItsNamesAsCaseValues) {
    write("rules/pick.rules", "rule pick {\n  param warnings: enum { default, all, extra } = default\n  use host.jolttest\n"
                              "  switch warnings {\n    case all, extra {\n      job {\n        outputs = [\"mode.txt\"]\n"
                              "        run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/mode.txt\", \"strict\"]\n      }\n    }\n"
                              "    default {\n      job {\n        outputs = [\"mode.txt\"]\n"
                              "        run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/mode.txt\", \"lax\"]\n      }\n    }\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.pick\n  pick.warnings = all\n}\n\ntask u {\n  use rule.pick\n}\n\n"
                          "task v {\n  param level: enum { default, all, extra } = extra\n  use rule.pick\n  switch level {\n    case extra {\n      pick.warnings = extra\n    }\n  }\n}\n");
    auto r = evaluate({"t", "u", "v", "v:level=all"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@linux-amd64-gcc"), "strict");
    EXPECT_EQ(flag(r, "u@linux-amd64-gcc"), "lax");
    EXPECT_EQ(flag(r, "v@linux-amd64-gcc"), "strict");
    EXPECT_EQ(flag(r, "v:level=all@linux-amd64-gcc"), "lax");
}

TEST_F(EnumTest, DSL041_S08_ACaseValueThatIsntANameOfTheSubjectsTypeIsAnError) {
    write("rules/pick.rules", "rule pick {\n  param warnings: enum { default, all, extra } = default\n  switch warnings {\n    case pedantic {\n    }\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.pick\n}\n");
    failsNaming(evaluate({"t"}), {"rules/pick.rules:4:10", "pedantic", "warnings", "default, all or extra"});
    // A string case: a type error that says to drop the quotes.
    write("rules/pick.rules", "rule pick {\n  param warnings: enum { default, all, extra } = default\n  switch warnings {\n    case \"all\" {\n    }\n  }\n}\n");
    failsNaming(evaluate({"t"}), {"rules/pick.rules:4:10", "warnings", "without the quotes"});
    // A name in two cases.
    write("rules/pick.rules", "rule pick {\n  param warnings: enum { default, all, extra } = default\n  switch warnings {\n    case all {\n    }\n    case extra, all {\n    }\n  }\n}\n");
    failsNaming(evaluate({"t"}), {"rules/pick.rules:6:", "all", "two cases"});
}

TEST_F(EnumTest, DSL041_S09_EnumNamesHaveNoOrder) {
    write("rules/pick.rules", "rule pick {\n  param warnings: enum { default, all, extra } = default\n  let strict = warnings >= all\n}\n");
    write("t/jolt.build", "task t {\n  use rule.pick\n}\n");
    auto r = evaluate({"t"});
    failsNaming(r, {"rules/pick.rules:3:25"});
}

TEST_F(EnumTest, DSL041_S10_AnEnumNameIsThatValueEvenWhenALocalHasTheSameName) {
    write("t/jolt.build", "task t {\n  use rule.warn\n  let all = \"something else\"\n  warn.warnings = all\n}\n");
    auto r = evaluate({"t"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@linux-amd64-gcc"), "-Wall");
}

TEST_F(EnumTest, DSL041_S11_AMalformedEnumTypeIsAnErrorAtTheType) {
    struct Case {
        const char* type;
        const char* named;
    };
    for (const Case& c : {Case{"enum {}", "lists no name"}, Case{"enum { all, all }", "\"all\" twice"}, Case{"enum { all, none }", "\"none\" is a reserved word"},
                          Case{"enum { all, extra } in [all]", "takes no list of allowed values"}}) {
        write("rules/bad.rules", std::string("rule bad {\n  param p: ") + c.type + " = all\n}\n");
        write("t/jolt.build", "task t {\n  use rule.bad\n}\n");
        failsNaming(evaluate({"t"}), {"rules/bad.rules:2:", c.named});
        // A task's param too.
        write("t/jolt.build", std::string("task t {\n  param p: ") + c.type + " = all\n}\n");
        failsNaming(evaluate({"t"}), {"t/jolt.build:2:", c.named});
    }
}

TEST_F(EnumTest, DSL041_S12_AListOfEnumValuesChecksEachElement) {
    write("rules/san.rules", "rule san {\n  param checks: list<enum { address, undefined, thread }> = []\n}\n");
    write("t/jolt.build", "task t {\n  use rule.san\n  san.checks = [address, memory]\n}\n");
    failsNaming(evaluate({"t"}), {"t/jolt.build:3:26", "san.checks", "memory", "address, undefined, thread"});
    write("t/jolt.build", "task t {\n  use rule.san\n  san.checks  = [address]\n  san.checks += [thread]\n}\n");
    auto r = evaluate({"t"});
    EXPECT_EQ(r.exit_code, 0) << errors(r);
    write("t/jolt.build", "task t {\n  use rule.san\n  san.checks  = [address]\n  san.checks += [memory]\n}\n");
    failsNaming(evaluate({"t"}), {"t/jolt.build:4:", "san.checks", "memory"});
}

TEST_F(EnumTest, DSL041_S13_JoltInspectJsonShowsAnEnumValueAsAStringAndTheTypeAsWritten) {
    write("t/jolt.build", "task t {\n  param level: enum { default, all, extra } = default\n  use rule.warn\n  warn.warnings = extra\n}\n");
    auto [code, out] = cli({"inspect", "--json", "t"});
    ASSERT_EQ(code, 0) << out;
    EXPECT_NE(out.find("warnings\",\"value\":\"extra\""), std::string::npos) << out;
    // A task's own param: its type as written and its names as allowed.
    EXPECT_NE(out.find("\"name\":\"level\",\"type\":\"enum { default, all, extra }\""), std::string::npos) << out;
    EXPECT_NE(out.find("\"allowed\":[\"default\",\"all\",\"extra\"]"), std::string::npos) << out;
    EXPECT_NE(out.find("\"value\":\"default\""), std::string::npos) << out;
    // The rule's param, in the rule's definition.
    auto [rcode, rule] = cli({"inspect", "--json", "rule.warn"});
    ASSERT_EQ(rcode, 0) << rule;
    EXPECT_NE(rule.find("\"type\":\"enum { default, all, extra }\",\"allowed\":[\"default\",\"all\",\"extra\"],\"default\":\"default\""), std::string::npos) << rule;
    // In text, the value is its name and the type lists the names once.
    auto [tcode, text] = cli({"inspect", "t"});
    ASSERT_EQ(tcode, 0) << text;
    EXPECT_NE(text.find("warnings = extra"), std::string::npos) << text;
    EXPECT_NE(text.find("level: enum { default, all, extra } = default"), std::string::npos) << text;
    EXPECT_EQ(text.find("enum { default, all, extra } in "), std::string::npos) << text;
}

TEST_F(EnumTest, DSL041_AnEnumValueCountsInFingerprintsAsItsName) {
    NEED_SANDBOX();
    // The same rule with a string param: the same name, the same fingerprint.
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = extra\n}\n");
    auto first = session({"t"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    ASSERT_TRUE(instance(first, "t@linux-amd64-gcc"));
    std::string text = warnRules;
    const std::string was = "param warnings: enum { default, all, extra } = default";
    text.replace(text.find(was), was.size(), "param warnings: string in [\"default\", \"all\", \"extra\"] = \"default\"");
    write("rules/warn.rules", text);
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = \"extra\"\n}\n");
    auto second = session({"t"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    ASSERT_TRUE(instance(second, "t@linux-amd64-gcc"));
    EXPECT_EQ(instance(first, "t@linux-amd64-gcc")->fingerprints, instance(second, "t@linux-amd64-gcc")->fingerprints);
}

TEST_F(EnumTest, DSL041_AClassParamOfAnEnumType) {
    write("rules/kinds.classes", "class kinds {\n  param level: enum { all, extra } = all\n  task ${name} {\n    use rule.warn\n    warn.warnings = level\n  }\n}\n");
    write("t/jolt.build", "component one {\n  use class.kinds\n}\n\ncomponent two {\n  use class.kinds\n  level = extra\n}\n");
    auto r = evaluate({"one", "two"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "one@linux-amd64-gcc"), "-Wall");
    EXPECT_EQ(flag(r, "two@linux-amd64-gcc"), "-Wextra");
    write("t/jolt.build", "component two {\n  use class.kinds\n  level = pedantic\n}\n");
    failsNaming(evaluate({"two"}), {"t/jolt.build:3:", "level", "pedantic", "all, extra"});
}

// A configuration's own attributes (DSL-041 rule 14).
namespace {

std::string configBlock(const std::string& name, const std::string& lines) {
    return "\nconfig " + name + " {\n  os        = \"linux\"\n  arch      = \"amd64\"\n  toolchain = \"gcc\"\n" + lines + "}\n";
}

}  // namespace

TEST_F(EnumTest, DSL041_S14_AConfigurationsOwnAttributeHoldsAnEnumValueThatATaskPassesToAParam) {
    NEED_SANDBOX();
    write("jolt.workspace", workspace(configBlock("quiet", "  level     = default\n") + configBlock("loud", "  level     = extra\n")));
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level\n}\n");
    auto r = session({"t@loud", "t@quiet"}, true);
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@loud"), "-Wextra");
    EXPECT_EQ(flag(r, "t@quiet"), "-Wdefault");
    EXPECT_EQ(ReadFile(Join(ws, ".jolt/out/loud/t/doc/flags.txt")), "-Wextra\n");
}

TEST_F(EnumTest, DSL041_S14_AConfigurationsEnumValueIsComparedInsertedAndInspectedAsItsName) {
    write("jolt.workspace", workspace(configBlock("quiet", "  level     = default\n") + configBlock("loud", "  level     = extra\n")));
    write("rules/say.rules", "rule say {\n  param text: string = \"\"\n  use host.jolttest\n  job {\n    outputs = [\"flags.txt\"]\n"
                             "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/flags.txt\", text]\n  }\n}\n");
    write("t/jolt.build", "task a {\n  use rule.say\n  say.text = config.level == extra ? \"is-extra\" : \"is-not\"\n}\n\n"
                          "task b {\n  use rule.say\n  say.text = config.level in [default, extra] ? \"level-${config.level}\" : \"\"\n}\n\n"
                          "task c {\n  use rule.say\n  switch config.level {\n    case extra {\n      say.text = \"loud\"\n    }\n"
                          "    case default {\n      say.text = \"quiet\"\n    }\n  }\n}\n");
    auto r = evaluate({"a@loud", "a@quiet", "b@loud", "c@loud", "c@quiet"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "a@loud"), "is-extra");
    EXPECT_EQ(flag(r, "a@quiet"), "is-not");
    EXPECT_EQ(flag(r, "b@loud"), "level-extra");
    EXPECT_EQ(flag(r, "c@loud"), "loud");
    EXPECT_EQ(flag(r, "c@quiet"), "quiet");
    // A string isn't an enum value (rule 5).
    write("t/jolt.build", "task a {\n  use rule.say\n  say.text = config.level == \"extra\" ? \"is-extra\" : \"is-not\"\n}\n");
    failsNaming(evaluate({"a@loud"}), {"t/jolt.build:3:", "without the quotes"});
    // jolt inspect shows the read as the name.
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level\n}\n");
    auto [code, text] = cli({"inspect", "t@loud"});
    ASSERT_EQ(code, 0) << text;
    EXPECT_NE(text.find("reads level = extra"), std::string::npos) << text;
    EXPECT_NE(text.find("warnings = extra"), std::string::npos) << text;
    auto [jcode, json] = cli({"inspect", "--json", "t@loud"});
    ASSERT_EQ(jcode, 0) << json;
    EXPECT_NE(json.find("\"level\":\"extra\""), std::string::npos) << json;
}

TEST_F(EnumTest, DSL041_S15_ASwitchOnAConfigurationsAttributeTakesTheNamesItsConfigurationsGiveIt) {
    write("jolt.workspace", workspace(configBlock("quiet", "  level     = default\n") + configBlock("loud", "  level     = extra\n")));
    write("t/jolt.build", "task t {\n  use rule.warn\n  switch config.level {\n    case extra {\n      warn.warnings = extra\n    }\n"
                          "    case all {\n      warn.warnings = all\n    }\n  }\n}\n");
    failsNaming(evaluate({"t@loud"}), {"t/jolt.build:7:10", "all", "config.level", "default or extra"});
}

TEST_F(EnumTest, DSL041_S18_ComparingAConfigurationsAttributeWithANameNoConfigurationGivesItIsAnError) {
    write("jolt.workspace", workspace(configBlock("quiet", "  level     = default\n") + configBlock("loud", "  level     = extra\n")));
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level == exta ? extra : all\n}\n");
    failsNaming(evaluate({"t@loud"}), {"t/jolt.build:3:35", "exta", "enum { default, extra }"});
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level in [default, exta] ? extra : all\n}\n");
    failsNaming(evaluate({"t@loud"}), {"t/jolt.build:3:", "exta", "enum { default, extra }"});
    // A name of the type compares, in a configuration that has another value too.
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level == extra ? extra : all\n}\n");
    auto r = evaluate({"t@loud", "t@quiet"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    EXPECT_EQ(flag(r, "t@loud"), "-Wextra");
    EXPECT_EQ(flag(r, "t@quiet"), "-Wall");
}

TEST_F(EnumTest, DSL041_S16_AConfigurationsAttributeHoldsAListOfEnumValues) {
    write("jolt.workspace", workspace(configBlock("checked", "  checks    = [address, thread]\n") + configBlock("plain", "  checks    = []\n")));
    write("rules/san.rules", "rule san {\n  param checks: list<enum { address, undefined, thread }> = []\n  use host.jolttest\n  job {\n    outputs = [\"flags.txt\"]\n"
                             "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/flags.txt\"] + [for c in checks: \"-fsanitize=${c}\"]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.san\n  san.checks = config.checks\n}\n");
    auto r = evaluate({"t@checked", "t@plain"});
    ASSERT_EQ(r.exit_code, 0) << errors(r);
    const InstanceInfo* i = instance(r, "t@checked");
    ASSERT_TRUE(i);
    ASSERT_EQ(i->jobs.size(), 1u);
    ASSERT_EQ(i->jobs[0].run.size(), 6u);
    EXPECT_EQ(i->jobs[0].run[4].Plain(), "-fsanitize=address");
    EXPECT_EQ(i->jobs[0].run[5].Plain(), "-fsanitize=thread");
    ASSERT_TRUE(instance(r, "t@plain"));
    EXPECT_EQ(instance(r, "t@plain")->jobs[0].run.size(), 4u);
    // A name the param's type doesn't list.
    write("jolt.workspace", workspace(configBlock("checked", "  checks    = [address, memory]\n")));
    failsNaming(evaluate({"t@checked"}), {"memory", "address, undefined, thread"});
}

TEST_F(EnumTest, DSL041_S17_AConfigurationsNameThatTheParamsTypeDoesntListIsAnError) {
    write("jolt.workspace", workspace(configBlock("loudest", "  level     = everything\n")));
    write("t/jolt.build", "task t {\n  use rule.warn\n  warn.warnings = config.level\n}\n");
    failsNaming(evaluate({"t@loudest"}), {"t/jolt.build:3:", "everything", "default, all, extra"});
}

TEST_F(EnumTest, DSL041_AConfigurationsEnumValueCountsInFingerprintsAsItsName) {
    NEED_SANDBOX();
    // Read as a name or as the string of that text: the same fingerprint (rule 9).
    write("rules/say.rules", "rule say {\n  param text: string = \"\"\n  use host.jolttest\n  job {\n    outputs = [\"flags.txt\"]\n"
                             "    run     = [\"${host.jolttest}\", \"__jolt-test\", \"write\", \"${out}/flags.txt\", text]\n  }\n}\n");
    write("t/jolt.build", "task t {\n  use rule.say\n  say.text = \"-W${config.level}\"\n}\n");
    write("jolt.workspace", workspace(configBlock("loud", "  level     = extra\n")));
    auto first = session({"t@loud"}, true);
    ASSERT_EQ(first.exit_code, 0) << errors(first);
    ASSERT_TRUE(instance(first, "t@loud"));
    write("jolt.workspace", workspace(configBlock("loud", "  level     = \"extra\"\n")));
    auto second = session({"t@loud"}, true);
    ASSERT_EQ(second.exit_code, 0) << errors(second);
    ASSERT_TRUE(instance(second, "t@loud"));
    EXPECT_EQ(instance(first, "t@loud")->fingerprints, instance(second, "t@loud")->fingerprints);
    // Another configuration's name for the attribute changes its type, not the fingerprint.
    write("jolt.workspace", workspace(configBlock("loud", "  level     = extra\n") + configBlock("quiet", "  level     = default\n")));
    auto third = session({"t@loud"}, true);
    ASSERT_EQ(third.exit_code, 0) << errors(third);
    ASSERT_TRUE(instance(third, "t@loud"));
    EXPECT_EQ(instance(first, "t@loud")->fingerprints, instance(third, "t@loud")->fingerprints);
}

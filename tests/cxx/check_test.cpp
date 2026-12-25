// Tests of what a check compiles and how its answer is read (CXX-019): the
// sources of the check functions, the commands of their jobs and the
// answers read from an exit code, an output and an object's bytes. The
// scenarios themselves, with a real toolchain, are in
// tests/acceptance/checks_test.cpp.
#include "cxx/check.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt::cxx;
using jolt::dsl::Segment;
using jolt::dsl::Value;

namespace {

Check call(const std::string& language, const std::string& function, std::vector<std::string> args = {}, std::vector<std::string> includes = {},
           const std::string& prefix = "") {
    Check c;
    c.language = language;
    c.function = function;
    c.args = std::move(args);
    c.includes = std::move(includes);
    c.prefix = prefix;
    return c;
}

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

Context gcc(const std::string& os = "linux") {
    Context c;
    c.toolchain = "gcc";
    c.target_os = os;
    c.target_arch = "amd64";
    c.config_name = os + "-amd64-gcc";
    return c;
}

// An argument as a line shows it: a placeholder as ${name}.
std::string shown(const Value& v) {
    std::string s;
    for (const auto& seg : v.segments) s += seg.kind == Segment::Kind::placeholder ? "${" + seg.text + "}" : seg.text;
    return s;
}

std::vector<std::string> args(const Command& c) {
    std::vector<std::string> out;
    for (const auto& a : c.run) out.push_back(shown(a));
    return out;
}

bool hasArg(const Command& c, const std::string& arg) {
    for (const auto& a : args(c)) {
        if (a == arg) return true;
    }
    return false;
}

Command command(const Check& c, const CheckSettings& s, const Context& ctx) {
    auto r = CheckCommand(c, s, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<Command>(r);
}

CheckSettings c17() {
    CheckSettings s;
    s.std = "c17";
    return s;
}

}  // namespace

// Rule 4: has_header preprocesses the includes, the prefix and the header;
// check_header compiles them.
TEST(CXX019, HasHeaderPreprocessesAndCheckHeaderCompiles) {
    auto p = PlanCheck(call("c", "has_header", {"sys/epoll.h"}, {"stddef.h"}, "#define X 1"), "gcc");
    EXPECT_EQ(p.step, CheckStep::preprocess);
    EXPECT_EQ(p.answer, CheckAnswer::accepted);
    EXPECT_LT(p.source.find("#include <stddef.h>"), p.source.find("#define X 1")) << p.source;
    EXPECT_LT(p.source.find("#define X 1"), p.source.find("#include <sys/epoll.h>")) << p.source;
    auto q = PlanCheck(call("c", "check_header", {"sys/epoll.h"}), "gcc");
    EXPECT_EQ(q.step, CheckStep::compile);
    EXPECT_TRUE(has(q.source, "#include <sys/epoll.h>")) << q.source;
}

// Rule 5: a symbol that is a macro isn't used as an expression.
TEST(CXX019, HasHeaderSymbolUsesTheSymbolUnlessItIsAMacro) {
    auto p = PlanCheck(call("c", "has_header_symbol", {"fcntl.h", "O_CLOEXEC"}), "gcc");
    EXPECT_EQ(p.step, CheckStep::compile);
    EXPECT_TRUE(has(p.source, "#include <fcntl.h>")) << p.source;
    EXPECT_TRUE(has(p.source, "#ifndef O_CLOEXEC")) << p.source;
    EXPECT_TRUE(has(p.source, "(void)O_CLOEXEC;")) << p.source;
}

// Rule 6: without includes and prefix the check declares the function
// itself, with C linkage in C++; with them, they declare it.
TEST(CXX019, HasFunctionDeclaresTheFunctionUnlessTheCallDoes) {
    auto p = PlanCheck(call("c", "has_function", {"strlcpy"}), "gcc");
    EXPECT_EQ(p.step, CheckStep::link);
    EXPECT_TRUE(has(p.source, "char strlcpy(void);")) << p.source;
    // The same source as C++, where the declaration has C linkage.
    EXPECT_TRUE(has(p.source, "#ifdef __cplusplus\nextern \"C\"\n#endif\n")) << p.source;
    EXPECT_EQ(PlanCheck(call("cxx", "has_function", {"strlcpy"}), "gcc").source, p.source);
    auto declared = PlanCheck(call("c", "has_function", {"strlcpy"}, {"string.h"}), "gcc");
    EXPECT_EQ(declared.step, CheckStep::link);
    EXPECT_TRUE(has(declared.source, "#include <string.h>")) << declared.source;
    EXPECT_FALSE(has(declared.source, "char strlcpy(void);")) << declared.source;
    EXPECT_TRUE(has(declared.source, "&strlcpy")) << declared.source;
}

// Rule 7.
TEST(CXX019, HasTypeAndHasMemberTakeSizeof) {
    auto t = PlanCheck(call("c", "has_type", {"struct stat"}, {"sys/stat.h"}), "gcc");
    EXPECT_EQ(t.step, CheckStep::compile);
    EXPECT_TRUE(has(t.source, "sizeof(struct stat)")) << t.source;
    auto m = PlanCheck(call("c", "has_member", {"struct stat", "st_mtim"}, {"sys/stat.h"}), "gcc");
    EXPECT_TRUE(has(m.source, "sizeof(((struct stat *)0)->st_mtim)")) << m.source;
}

// Rules 8 and 9: sizes, alignments and the byte order are read from an
// object, so no program runs.
TEST(CXX019, SizeAlignmentAndOrderAreCompiledIntoAnObject) {
    for (const char* f : {"sizeof", "alignment"}) {
        auto p = PlanCheck(call("c", f, {"long"}), "gcc");
        EXPECT_EQ(p.step, CheckStep::compile) << f;
        EXPECT_EQ(p.answer, CheckAnswer::value) << f;
        EXPECT_TRUE(has(p.source, "char jolt_check_value[] = {'J', 'O', 'L', 'T', '-',")) << p.source;
    }
    auto e = PlanCheck(call("c", "endian"), "gcc");
    EXPECT_EQ(e.step, CheckStep::compile);
    EXPECT_EQ(e.answer, CheckAnswer::order);
}

TEST(CXX019, AValueIsReadFromTheObjectsBytes) {
    const std::string object = std::string("\x7f" "ELF\0\0junk", 10) + "JOLT-CHECK-VALUE[000000000000000008]" + std::string("\0more", 5);
    EXPECT_EQ(CheckValueIn(object), std::optional<std::int64_t>(8));
    EXPECT_EQ(CheckValueIn("JOLT-CHECK-VALUE[000000000000001024]"), std::optional<std::int64_t>(1024));
    // Not the value's bytes: no digits, and no closing bracket.
    EXPECT_EQ(CheckValueIn("JOLT-CHECK-VALUE[%d]"), std::nullopt);
    EXPECT_EQ(CheckValueIn("JOLT-CHECK-VALUE[00000000000000000"), std::nullopt);
    EXPECT_EQ(CheckValueIn("nothing"), std::nullopt);
}

TEST(CXX019, TheByteOrderIsReadFromTheObjectsBytes) {
    EXPECT_EQ(CheckOrderIn("xxTLOJIDNEyy"), std::optional<std::string>("little"));
    EXPECT_EQ(CheckOrderIn("xxJOLTENDIyy"), std::optional<std::string>("big"));
    EXPECT_EQ(CheckOrderIn("xxyy"), std::nullopt);
}

// Rule 10: the includes lines and the prefix come before the source.
TEST(CXX019, CompilesAndLinksTakeTheSourceAfterTheIncludesAndThePrefix) {
    auto p = PlanCheck(call("cxx", "compiles", {"int main() { return 0; }"}, {"atomic"}, "using std::atomic;"), "gcc");
    EXPECT_EQ(p.step, CheckStep::compile);
    EXPECT_LT(p.source.find("#include <atomic>"), p.source.find("using std::atomic;")) << p.source;
    EXPECT_LT(p.source.find("using std::atomic;"), p.source.find("int main() { return 0; }")) << p.source;
    EXPECT_EQ(PlanCheck(call("cxx", "links", {"int main() { return 0; }"}), "gcc").step, CheckStep::link);
}

// Rule 11: gcc accepts every -Wno- flag, so its -W form is tested.
TEST(CXX019, HasArgumentTestsTheWarningItselfWithGcc) {
    auto p = PlanCheck(call("c", "has_argument", {"-Wno-such-warning-exists"}), "gcc");
    EXPECT_EQ(p.step, CheckStep::compile);
    EXPECT_TRUE(p.strict_compile);
    EXPECT_EQ(p.flag, "-Wsuch-warning-exists");
    EXPECT_EQ(PlanCheck(call("c", "has_argument", {"-Wno-such-warning-exists"}), "clang").flag, "-Wno-such-warning-exists");
    EXPECT_EQ(PlanCheck(call("c", "has_argument", {"-fno-strict-aliasing"}), "gcc").flag, "-fno-strict-aliasing");
    auto l = PlanCheck(call("c", "has_link_argument", {"-Wl,--no-such-option"}), "gcc");
    EXPECT_EQ(l.step, CheckStep::link);
    EXPECT_TRUE(l.strict_link);
    EXPECT_EQ(l.flag, "-Wl,--no-such-option");
}

// Rule 12.
TEST(CXX019, HasLibraryLinksAnEmptyProgramWithTheLibrary) {
    auto p = PlanCheck(call("c", "has_library", {"m"}), "gcc");
    EXPECT_EQ(p.step, CheckStep::link);
    EXPECT_EQ(p.library, "m");
}

// Rule 3: the std, no optimization, no debug information and the default
// warnings, and what the call's named arguments give; its source and what
// it writes are in the job's temporary directory.
TEST(CXX019, AGccCheckCompilesItsSourceWithTheStdAndTheCallsArguments) {
    CheckSettings s = c17();
    s.defines = {"_GNU_SOURCE"};
    s.flags = {"-pthread"};
    Command c = command(call("c", "check_header", {"sys/epoll.h"}), s, gcc());
    auto a = args(c);
    ASSERT_GE(a.size(), 4u);
    EXPECT_EQ(a[0], "${toolchain.cc}");
    EXPECT_TRUE(hasArg(c, "-std=c17"));
    EXPECT_TRUE(hasArg(c, "-O0"));
    EXPECT_TRUE(hasArg(c, "-D_GNU_SOURCE"));
    EXPECT_TRUE(hasArg(c, "-pthread"));
    EXPECT_TRUE(hasArg(c, "-c"));
    EXPECT_TRUE(hasArg(c, "${tmp}/check.c"));
    EXPECT_TRUE(hasArg(c, std::string("${tmp}/") + CheckObjectFile));
    EXPECT_FALSE(hasArg(c, "-g"));
    // Its answer is its only output; the source is a file of the job.
    EXPECT_EQ(c.outputs, std::vector<std::string>{CheckResultFile});
    ASSERT_EQ(c.files.size(), 1u);
    EXPECT_EQ(c.files[0].first, "check.c");
    EXPECT_TRUE(c.inputs.empty());
}

TEST(CXX019, ACxxCheckUsesTheCxxDriver) {
    CheckSettings s;
    s.std = "c++20";
    Command c = command(call("cxx", "has_header", {"atomic"}), s, gcc());
    auto a = args(c);
    ASSERT_FALSE(a.empty());
    EXPECT_EQ(a[0], "${toolchain.cxx}");
    EXPECT_TRUE(hasArg(c, "-std=c++20"));
    EXPECT_TRUE(hasArg(c, "-E"));
    EXPECT_TRUE(hasArg(c, "${tmp}/check.cpp"));
}

// A configuration with a sysroot compiles its checks with it, as every
// compile of the configuration (rule 3, CXX-004).
TEST(CXX019, ACheckCompilesWithTheConfigurationsSysroot) {
    Context ctx = gcc();
    ctx.sysroot = true;
    Command c = command(call("c", "has_header", {"unistd.h"}), c17(), ctx);
    EXPECT_TRUE(hasArg(c, "--sysroot=${toolchain.sysroot}"));
}

// Rule 11: an option the compiler doesn't know is an error.
TEST(CXX019, HasArgumentMakesUnknownOptionsErrors) {
    Command g = command(call("c", "has_argument", {"-fno-strict-aliasing"}), c17(), gcc());
    EXPECT_TRUE(hasArg(g, "-fno-strict-aliasing"));
    EXPECT_TRUE(hasArg(g, "-Werror"));
    Context clang = gcc();
    clang.toolchain = "clang";
    Command c = command(call("c", "has_argument", {"-fno-strict-aliasing"}), c17(), clang);
    EXPECT_TRUE(hasArg(c, "-Werror=unknown-warning-option"));
    EXPECT_TRUE(hasArg(c, "-Werror=unused-command-line-argument"));
    Command l = command(call("c", "has_link_argument", {"-Wl,--as-needed"}), c17(), gcc());
    EXPECT_TRUE(hasArg(l, "-Wl,--as-needed"));
    EXPECT_TRUE(hasArg(l, "-Wl,--fatal-warnings"));
}

// Rules 2 and 12: a check that links names the libraries of the system
// libraries it requires, and has_library its library.
TEST(CXX019, ALinkNamesTheLibraries) {
    CheckSettings s = c17();
    s.libs = {"z"};
    s.ldflags = {"-static"};
    Command f = command(call("c", "has_function", {"deflate"}), s, gcc());
    EXPECT_TRUE(hasArg(f, "-lz"));
    EXPECT_TRUE(hasArg(f, "-static"));
    EXPECT_FALSE(hasArg(f, "-c"));
    Command l = command(call("c", "has_library", {"m"}), c17(), gcc());
    EXPECT_TRUE(hasArg(l, "-lm"));
}

// Rule 13: with msvc, cl.exe and link.exe with the equivalent options.
TEST(CXX019, AnMsvcCheckRunsClAndLink) {
    Context msvc = gcc("windows");
    msvc.toolchain = "msvc";
    CheckSettings s = c17();
    Command pre = command(call("c", "has_header", {"windows.h"}), s, msvc);
    EXPECT_EQ(args(pre).front(), std::string("${") + MsvcCl + "}");
    EXPECT_TRUE(hasArg(pre, "/E"));
    EXPECT_TRUE(hasArg(pre, "/TC"));
    Command link = command(call("c", "has_library", {"ws2_32"}), s, msvc);
    ASSERT_EQ(link.steps.size(), 2u);
    EXPECT_EQ(link.steps[0].first, "compile");
    EXPECT_EQ(link.steps[1].first, "link");
    EXPECT_TRUE(hasArg(link, "/c"));
    EXPECT_TRUE(hasArg(link, std::string("${") + MsvcLink + "}"));
    EXPECT_TRUE(hasArg(link, "ws2_32.lib"));
    Command arg = command(call("c", "has_argument", {"/permissive-"}), s, msvc);
    EXPECT_TRUE(hasArg(arg, "/permissive-"));
    EXPECT_TRUE(hasArg(arg, "/WX"));
}

// Rule 1: a toolchain that is none of gcc, clang and msvc.
TEST(CXX019, AConfigurationWithoutACxxToolchainIsAnError) {
    Context none = gcc();
    none.toolchain = "";
    auto r = CheckCommand(call("c", "has_header", {"unistd.h"}), c17(), none);
    ASSERT_TRUE(std::holds_alternative<std::string>(r));
    EXPECT_TRUE(has(std::get<std::string>(r), "linux-amd64-gcc")) << std::get<std::string>(r);
}

// DSL-044 rule 6: a rejected source is the answer false, and a compiler
// that was killed or failed inside is no answer.
TEST(CXX019, ARejectedSourceIsAnAnswerAndAKilledCompilerIsNone) {
    const Check header = call("c", "has_header", {"sys/kqueue.h"});
    auto yes = CheckAnswerOf(header, "gcc", 0, "", std::nullopt);
    EXPECT_EQ(yes.answer, "true");
    EXPECT_TRUE(yes.error.empty());
    auto no = CheckAnswerOf(header, "gcc", 1, "check.c:1:10: fatal error: sys/kqueue.h: No such file or directory", std::nullopt);
    EXPECT_EQ(no.answer, "false");
    EXPECT_TRUE(no.error.empty());
    auto killed = CheckAnswerOf(header, "gcc", 128 + 9, "", std::nullopt);
    EXPECT_FALSE(killed.error.empty());
    EXPECT_TRUE(has(killed.error, "signal 9")) << killed.error;
    auto child = CheckAnswerOf(header, "gcc", 1, "gcc: fatal error: Killed signal terminated program cc1", std::nullopt);
    EXPECT_FALSE(child.error.empty());
    auto ice = CheckAnswerOf(header, "gcc", 4, "check.c:1:1: internal compiler error: Segmentation fault", std::nullopt);
    EXPECT_FALSE(ice.error.empty());
}

// Rule 8: -1 for a type that doesn't compile; rule 9: an order that is
// neither fails the job.
TEST(CXX019, AValueIsMinusOneWhenTheTypeDoesntCompile) {
    const Check size = call("c", "sizeof", {"long"});
    auto eight = CheckAnswerOf(size, "gcc", 0, "", std::string("..JOLT-CHECK-VALUE[000000000000000008].."));
    EXPECT_EQ(eight.answer, "8");
    EXPECT_TRUE(eight.error.empty());
    auto none = CheckAnswerOf(size, "gcc", 1, "error: unknown type", std::nullopt);
    EXPECT_EQ(none.answer, "-1");
    EXPECT_TRUE(none.error.empty());
    auto lost = CheckAnswerOf(size, "gcc", 0, "", std::string("no value here"));
    EXPECT_FALSE(lost.error.empty());
    const Check order = call("c", "endian");
    EXPECT_EQ(CheckAnswerOf(order, "gcc", 0, "", std::string("..TLOJIDNE..")).answer, "little");
    EXPECT_EQ(CheckAnswerOf(order, "gcc", 0, "", std::string("..JOLTENDI..")).answer, "big");
    EXPECT_FALSE(CheckAnswerOf(order, "gcc", 0, "", std::string("..neither..")).error.empty());
}

// Rule 11: cl.exe only warns of an option it doesn't know.
TEST(CXX019, AnMsvcOptionThatIsOnlyWarnedOfIsNotAccepted) {
    const Check arg = call("c", "has_argument", {"/no-such-option"});
    EXPECT_EQ(CheckAnswerOf(arg, "msvc", 0, "cl : Command line warning D9002 : ignoring unknown option '/no-such-option'", std::nullopt).answer, "false");
    EXPECT_EQ(CheckAnswerOf(arg, "msvc", 0, "", std::nullopt).answer, "true");
}

// cxx.warnings = "strict" and cxx.sanitizers in the C/C++ primitives'
// commands for gcc, clang and msvc, their errors, and the environment of
// the googletest jobs of a sanitized program (CXX-011, CXX-004 rule 8).
#include "cxx/googletest.hpp"
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "gcc", std::string os = "linux") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = std::move(os);
    c.exec_os = c.target_os;
    c.task_dir = "lib";
    c.task_name = "lib";
    c.config_name = "linux-amd64-" + c.toolchain;
    return c;
}

// The command as one string: text as is, ${placeholder} and <path>.
std::string args(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) {
        s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == dsl::Segment::Kind::path) s += "<" + seg.text + ">";
        }
    }
    return s + " ";
}

std::string translate(const std::string& kind, const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    auto r = cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) return "(error " + *e + ")";
    return args(std::get<cxx::Command>(r));
}

Value strings(std::vector<std::string> v) {
    std::vector<Value> items;
    for (auto& s : v) items.push_back(Value::String(std::move(s)));
    return Value::List(std::move(items));
}

cxx::FieldValues compileOf(const std::string& source, std::vector<std::string> sanitizers = {}, const std::string& warnings = "default") {
    return {{"source", Value::Path(source)}, {"warnings", Value::String(warnings)}, {"sanitizers", strings(std::move(sanitizers))}};
}

cxx::FieldValues linkOf(std::vector<std::string> sanitizers, const std::string& type = "executable") {
    return {{"objects", Value::List({Value::Path("lib/a.o")})}, {"type", Value::String(type)}, {"sanitizers", strings(std::move(sanitizers))}};
}

bool has(const std::string& command, const std::string& arg) { return command.find(" " + arg + " ") != std::string::npos; }

std::string error(const std::vector<std::string>& sanitizers, const cxx::Context& ctx = context()) {
    auto e = cxx::CheckSanitizers(sanitizers, ctx);
    return e ? *e : std::string();
}

}  // namespace

// Rule 1 and CXX-004 rule 8: strict is error's flags and gcc's and
// clang's strict ones, the last three for C++ sources only.
TEST(CXX011, S01_StrictWarningsWithGccAndClang) {
    for (const char* tc : {"gcc", "clang"}) {
        std::string cpp = translate("cxx.compile", compileOf("lib/a.cpp", {}, "strict"), context(tc));
        EXPECT_NE(cpp.find(" -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wnon-virtual-dtor -Wold-style-cast "
                           "-Woverloaded-virtual "),
                  std::string::npos)
            << tc << cpp;
        std::string c = translate("cxx.compile", compileOf("lib/a.c", {}, "strict"), context(tc));
        EXPECT_NE(c.find(" -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion "), std::string::npos) << tc << c;
        for (const char* cxxOnly : {"-Wnon-virtual-dtor", "-Wold-style-cast", "-Woverloaded-virtual"}) EXPECT_FALSE(has(c, cxxOnly)) << tc << c;
    }
    // A source whose language is set gets its language's flags.
    auto set = compileOf("lib/a.inc", {}, "strict");
    set["language"] = Value::String("c++");
    EXPECT_TRUE(has(translate("cxx.compile", set), "-Wold-style-cast"));
}

TEST(CXX011, TheOtherWarningLevelsAreUnchanged) {
    EXPECT_EQ(cxx::WarningFlags("gcc", "default", "c++"), std::vector<std::string>{});
    EXPECT_EQ(cxx::WarningFlags("gcc", "all", "c++"), (std::vector<std::string>{"-Wall", "-Wextra"}));
    EXPECT_EQ(cxx::WarningFlags("clang", "error", "c"), (std::vector<std::string>{"-Wall", "-Wextra", "-Werror"}));
    EXPECT_EQ(cxx::WarningFlags("msvc", "default", "c++"), std::vector<std::string>{});
    EXPECT_EQ(cxx::WarningFlags("msvc", "all", "c++"), std::vector<std::string>{"/W4"});
    EXPECT_EQ(cxx::WarningFlags("msvc", "error", "c++"), (std::vector<std::string>{"/W4", "/WX"}));
    EXPECT_EQ(cxx::WarningFlags("msvc", "strict", "c++"), (std::vector<std::string>{"/W4", "/WX", "/permissive-"}));
    EXPECT_EQ(cxx::WarningFlags("msvc", "strict", "c"), (std::vector<std::string>{"/W4", "/WX", "/permissive-"}));
}

// Rule 2: -fsanitize=<value> in the list's order, -fno-omit-frame-pointer
// and, with undefined, -fno-sanitize-recover=undefined; links get the
// -fsanitize flags.
TEST(CXX011, S03_SanitizersOfCompilesAndLinksWithGccAndClang) {
    for (const char* tc : {"gcc", "clang"}) {
        std::string c = translate("cxx.compile", compileOf("lib/a.cpp", {"address", "undefined"}), context(tc));
        EXPECT_NE(c.find(" -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined "), std::string::npos)
            << tc << c;
        std::string t = translate("cxx.compile", compileOf("lib/a.c", {"thread"}), context(tc));
        EXPECT_NE(t.find(" -fsanitize=thread -fno-omit-frame-pointer "), std::string::npos) << tc << t;
        EXPECT_FALSE(has(t, "-fno-sanitize-recover=undefined")) << t;
        for (const char* type : {"executable", "shared"}) {
            std::string l = translate("cxx.link", linkOf({"address", "undefined"}, type), context(tc));
            EXPECT_NE(l.find(" -fsanitize=address -fsanitize=undefined "), std::string::npos) << tc << type << l;
        }
    }
    // Without sanitizers, nothing.
    std::string none = translate("cxx.compile", compileOf("lib/a.cpp"));
    EXPECT_EQ(none.find("sanitize"), std::string::npos) << none;
    EXPECT_FALSE(has(none, "-fno-omit-frame-pointer")) << none;
    EXPECT_EQ(translate("cxx.link", linkOf({})).find("sanitize"), std::string::npos);
}

TEST(CXX011, MsvcGetsSlashFsanitizeAddress) {
    EXPECT_EQ(cxx::SanitizerCompileFlags("msvc", {"address"}), std::vector<std::string>{"/fsanitize=address"});
    EXPECT_EQ(cxx::SanitizerLinkFlags("msvc", {"address"}), std::vector<std::string>{"/fsanitize=address"});
    EXPECT_EQ(cxx::SanitizerCompileFlags("msvc", {}), std::vector<std::string>{});
}

// Rule 4: the sanitizers are part of the command, so of the fingerprint.
TEST(CXX011, S07_SanitizedAndUnsanitizedCommandsDiffer) {
    EXPECT_NE(translate("cxx.compile", compileOf("lib/a.cpp")), translate("cxx.compile", compileOf("lib/a.cpp", {"address", "undefined"})));
    EXPECT_NE(translate("cxx.compile", compileOf("lib/a.cpp", {"address"})), translate("cxx.compile", compileOf("lib/a.cpp", {"undefined"})));
    EXPECT_NE(translate("cxx.link", linkOf({})), translate("cxx.link", linkOf({"thread"})));
}

// Rule 3: each error names the task, the values and the toolchain.
TEST(CXX011, S06_IncompatibleSanitizersAreAnError) {
    for (const auto& list : std::vector<std::vector<std::string>>{{"address", "thread"}, {"thread", "leak"}}) {
        std::string e = error(list);
        EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
        for (const auto& v : list) EXPECT_NE(e.find("\"" + v + "\""), std::string::npos) << e;
        EXPECT_NE(e.find("\"gcc\""), std::string::npos) << e;
        // The compile's error.
        EXPECT_NE(translate("cxx.compile", compileOf("lib/a.cpp", list)).find("(error "), std::string::npos);
        EXPECT_NE(translate("cxx.link", linkOf(list)).find("(error "), std::string::npos);
    }
    EXPECT_EQ(error({"address", "undefined", "leak"}), "");
    EXPECT_EQ(error({"thread", "undefined"}), "");
}

TEST(CXX011, WithMsvcOnlyAddress) {
    EXPECT_EQ(error({"address"}, context("msvc", "windows")), "");
    for (const char* v : {"undefined", "thread", "leak"}) {
        std::string e = error({"address", v}, context("msvc", "windows"));
        EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
        EXPECT_NE(e.find(std::string("\"") + v + "\""), std::string::npos) << e;
        EXPECT_NE(e.find("msvc"), std::string::npos) << e;
    }
    EXPECT_NE(translate("cxx.compile", compileOf("lib/a.cpp", {"undefined"}), context("msvc", "windows")).find("(error "), std::string::npos);
}

TEST(CXX011, LeakOnlyOnLinux) {
    EXPECT_EQ(error({"leak"}), "");
    std::string e = error({"leak"}, context("clang", "macos"));
    EXPECT_NE(e.find("\"leak\""), std::string::npos) << e;
    EXPECT_NE(e.find("macos"), std::string::npos) << e;
    EXPECT_NE(e.find("\"clang\""), std::string::npos) << e;
    EXPECT_EQ(error({"address", "undefined"}, context("clang", "macos")), "");
}

TEST(CXX011, NoSanitizerWithGccForWindows) {
    std::string e = error({"undefined"}, context("gcc", "windows"));
    EXPECT_NE(e.find("\"lib\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"undefined\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"gcc\""), std::string::npos) << e;
    EXPECT_EQ(error({"address", "undefined"}, context("clang", "windows")), "");
    EXPECT_EQ(error({}, context("gcc", "windows")), "");
}

TEST(CXX011, AnUnknownSanitizerIsAnError) {
    std::string e = error({"dataflow"});
    EXPECT_NE(e.find("\"dataflow\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"address\""), std::string::npos) << e;
    EXPECT_NE(e.find("\"memory\""), std::string::npos) << e;
}

// Rule 3: "memory" needs clang on Linux, alone among address, leak and
// thread; rule 2: -fsanitize=memory to compiles and links.
TEST(CXX011, S08_MemorySanitizerNeedsClangOnLinux) {
    std::string e = error({"memory"});
    for (const char* name : {"\"lib\"", "\"memory\"", "\"gcc\""}) EXPECT_NE(e.find(name), std::string::npos) << name << e;
    EXPECT_NE(translate("cxx.compile", compileOf("lib/a.cpp", {"memory"})).find("(error "), std::string::npos);
    EXPECT_EQ(error({"memory"}, context("clang")), "");
    EXPECT_EQ(error({"memory", "undefined"}, context("clang")), "");
    std::string mac = error({"memory"}, context("clang", "macos"));
    EXPECT_NE(mac.find("macos"), std::string::npos) << mac;
    EXPECT_NE(error({"memory"}, context("msvc", "windows")).find("\"memory\""), std::string::npos);
    for (const char* other : {"address", "leak", "thread"}) {
        std::string c = error({"memory", other}, context("clang"));
        EXPECT_NE(c.find("\"memory\""), std::string::npos) << c;
        EXPECT_NE(c.find(std::string("\"") + other + "\""), std::string::npos) << c;
        EXPECT_NE(c.find("\"clang\""), std::string::npos) << c;
    }
    std::string c = translate("cxx.compile", compileOf("lib/a.cpp", {"memory"}), context("clang"));
    EXPECT_NE(c.find(" -fsanitize=memory -fno-omit-frame-pointer "), std::string::npos) << c;
    EXPECT_TRUE(has(translate("cxx.link", linkOf({"memory"}), context("clang")), "-fsanitize=memory"));
}

// Rule 5: the options of the sanitizers the program has.
TEST(CXX011, S03_TheTestJobsEnvironment) {
    using Env = std::vector<std::pair<std::string, std::string>>;
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"address", "undefined"}, "linux"),
              (Env{{"ASAN_OPTIONS", "halt_on_error=1:detect_leaks=1"}, {"UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1"}}));
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"address"}, "macos"), (Env{{"ASAN_OPTIONS", "halt_on_error=1:detect_leaks=0"}}));
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"thread"}, "linux"), (Env{{"TSAN_OPTIONS", "halt_on_error=1"}}));
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"undefined"}, "linux"), (Env{{"UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1"}}));
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"memory", "undefined"}, "linux"),
              (Env{{"UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1"}, {"MSAN_OPTIONS", "halt_on_error=1"}}));
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({"leak"}, "linux"), Env{});
    EXPECT_EQ(cxx::googletest::SanitizerEnvironment({}, "linux"), Env{});
}

// A suite job a listing creates has its listing's sanitizers (CXX-008).
TEST(CXX011, ASuiteJobHasItsListingsSanitizers) {
    dsl::DeclaredJob list;
    list.id = "unittests@linux/googletest.run#0";
    list.kind = "googletest.list";
    list.outputs = {"lib.tests.list"};
    list.fields["program"] = Value::Generated("lib.tests@linux/cxx.executable#1", "lib.tests");
    list.fields["sanitizers"] = strings({"address", "undefined"});
    auto created = cxx::googletest::CreatedJobs(list, "<?xml version=\"1.0\"?>\n<testsuites tests=\"1\"><testsuite name=\"Parser\" tests=\"1\">"
                                                      "<testcase name=\"Empty\" classname=\"Parser\"/></testsuite></testsuites>\n");
    auto* jobs = std::get_if<std::vector<cmake::native::CreatedJob>>(&created);
    ASSERT_TRUE(jobs) << std::get<std::string>(created);
    ASSERT_EQ(jobs->size(), 1u);
    EXPECT_EQ(cxx::googletest::SanitizersOf((*jobs)[0].job), (std::vector<std::string>{"address", "undefined"}));
    EXPECT_EQ(cxx::googletest::SanitizersOf(list), (std::vector<std::string>{"address", "undefined"}));
}

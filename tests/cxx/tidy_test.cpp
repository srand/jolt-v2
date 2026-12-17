// The cxx.tidy primitive of rule.cxx.tidy (CXX-010): its command, inputs and
// output, the .clang-tidy files that apply, and the diagnostics counted in
// clang-tidy's output.
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

using namespace jolt;
using dsl::Value;

namespace {

cxx::Context context(std::string toolchain = "clang") {
    cxx::Context c;
    c.toolchain = std::move(toolchain);
    c.target_os = "linux";
    c.task_dir = "lib";
    c.task_name = "lib";
    c.config_name = "linux-amd64";
    return c;
}

// The command as one string: text as is, ${placeholder} and <path>.
std::string args(const cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) {
        if (!s.empty()) s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == dsl::Segment::Kind::path) s += "<" + seg.text + ">";
        }
    }
    return s;
}

std::variant<cxx::Command, std::string> tidy(const cxx::FieldValues& f, const cxx::Context& ctx = context()) {
    return cxx::Translate("cxx.tidy", f, ctx);
}

cxx::Command ok(const std::variant<cxx::Command, std::string>& r) {
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<cxx::Command>(r);
}

// The Background's lib/parser.cpp, as rule.cxx.tidy declares its job.
cxx::FieldValues parserFields() {
    return {
        {"source", Value::Path("lib/parser.cpp")},
        {"std", Value::String("c++23")},
        {"defines", Value::List({Value::String("LIB_API=1")})},
        {"incpaths", Value::List({Value::Path("lib/include")})},
        {"flags", Value::List({Value::String("-Wno-unused")})},
    };
}

std::vector<std::string> inputs(const cxx::Command& c) {
    std::vector<std::string> out;
    for (const auto& v : c.inputs) out.push_back(v.text);
    return out;
}

}  // namespace

// Rule 3: clang-tidy on the source, with the arguments of a clang compile
// of it after "--", the toolchain's target and system include directories
// (substituted where the job runs) first and the dependency file of the
// headers it reads last; rules 5 and 9: the header filter and clang-tidy are
// the machine's.
TEST(CXX010, S01_TheJobRunsClangTidyWithTheCompileSettings) {
    auto c = ok(tidy(parserFields()));
    EXPECT_EQ(args(c),
              "${toolchain.clang_tidy} --quiet ${toolchain.clang_tidy_headers} <lib/parser.cpp> -- ${toolchain.clang_tidy_system} -x c++ "
              "-std=c++23 -DLIB_API=1 -I<lib/include> -Wno-unused -Wp,-MD,${tmp}/deps.d");
    ASSERT_EQ(c.outputs.size(), 1u);
    EXPECT_EQ(c.outputs[0], "lib/parser.cpp.tidy");  // rule 7
    EXPECT_EQ(c.language, "c++");
    // A gcc toolchain's job is the same: clang-tidy reads its headers (rule 3).
    EXPECT_EQ(args(ok(tidy(parserFields(), context("gcc")))), args(c));
}

TEST(CXX010, S01_ACSourceGetsItsLanguageAndCStd) {
    auto c = ok(tidy({{"source", Value::Path("lib/util.c")}, {"std", Value::String("c17")}}));
    EXPECT_NE(args(c).find("-- ${toolchain.clang_tidy_system} -x c -std=c17"), std::string::npos) << args(c);
    EXPECT_EQ(c.language, "c");
}

// Rule 3: the toolchain's sysroot, as a compile's.
TEST(CXX010, TheSysrootOfTheToolchain) {
    auto ctx = context();
    ctx.sysroot = true;
    EXPECT_NE(args(ok(tidy(parserFields(), ctx))).find("${toolchain.clang_tidy_system} --sysroot=${toolchain.sysroot} -x c++"), std::string::npos);
}

TEST(CXX010, S05_ChecksArePassedAfterTheFilesChecks) {
    auto f = parserFields();
    f["checks"] = Value::List({Value::String("-bugprone-integer-division"), Value::String("modernize-*")});
    EXPECT_NE(args(ok(tidy(f))).find(" --checks=-bugprone-integer-division,modernize-* <lib/parser.cpp>"), std::string::npos);
    // None without checks: the files' Checks, or clang-tidy's default.
    EXPECT_EQ(args(ok(tidy(parserFields()))).find("--checks"), std::string::npos);
}

// Rule 8, IDENT-002: the inputs are a compile's: the source, its own
// candidates, the task's candidate headers.
TEST(CXX010, TheInputsAreACompilesWithTheClangTidyFiles) {
    auto ctx = context();
    ctx.candidate_headers = cxx::CandidateHeaders({Value::Path("lib/parser.hpp")});
    std::map<std::string, std::string> files = {{".clang-tidy", "Checks: '-*,bugprone-*'\n"}};
    ctx.read_file = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        if (it == files.end()) return std::nullopt;
        return it->second;
    };
    auto f = parserFields();
    f["candidates"] = Value::List({Value::Path("lib/table.inc")});
    auto c = ok(tidy(f, ctx));
    EXPECT_EQ(inputs(c), (std::vector<std::string>{"lib/parser.cpp", "lib/table.inc", ".clang-tidy", "lib/parser.hpp"}));
}

TEST(CXX010, AnMsvcToolchainOrAnAssemblySourceIsAnError) {
    auto e = tidy(parserFields(), context("msvc"));
    ASSERT_TRUE(std::holds_alternative<std::string>(e));
    EXPECT_NE(std::get<std::string>(e).find("msvc"), std::string::npos);
    auto a = tidy({{"source", Value::Path("lib/start.S")}});
    ASSERT_TRUE(std::holds_alternative<std::string>(a));
}

// Rule 7: the output is named by the source's path relative to its
// workspace's root, an included workspace's too (DSL-022).
TEST(CXX010, TheOutputIsNamedRelativeToTheWorkspaceRoot) {
    auto ctx = context();
    EXPECT_EQ(cxx::TidyOutputName(Value::Path("src/parser.cpp"), ctx), "src/parser.cpp.tidy");
    ctx.workspace_dir = "third_party/zlib";
    EXPECT_EQ(cxx::TidyOutputName(Value::Path("third_party/zlib/src/inflate.c"), ctx), "src/inflate.c.tidy");
}

// Rule 4: the nearest .clang-tidy, and those it inherits from, up to the
// root of the source's workspace, never above it.
TEST(CXX010, S04_TheNearestClangTidyAppliesNeverOneOutsideTheWorkspace) {
    std::map<std::string, std::string> files;
    auto read = [&](const std::string& p) -> std::optional<std::string> {
        auto it = files.find(p);
        if (it == files.end()) return std::nullopt;
        return it->second;
    };
    EXPECT_TRUE(cxx::TidyConfigFiles("lib/lexer.cpp", "", read).empty());
    files[".clang-tidy"] = "Checks: '-*,bugprone-*'\n";
    EXPECT_EQ(cxx::TidyConfigFiles("lib/lexer.cpp", "", read), std::vector<std::string>{".clang-tidy"});
    EXPECT_EQ(cxx::TidyConfigFiles("lexer.cpp", "", read), std::vector<std::string>{".clang-tidy"});
    files["lib/.clang-tidy"] = "Checks: '-*,modernize-use-nullptr'\n";
    EXPECT_EQ(cxx::TidyConfigFiles("lib/lexer.cpp", "", read), std::vector<std::string>{"lib/.clang-tidy"});
    // InheritParentConfig: the parent's too.
    files["lib/.clang-tidy"] = "Checks: 'modernize-use-nullptr'\nInheritParentConfig: true  # and the root's\n";
    EXPECT_EQ(cxx::TidyConfigFiles("lib/src/lexer.cpp", "", read), (std::vector<std::string>{"lib/.clang-tidy", ".clang-tidy"}));
    // An included workspace's sources: up to its root, not the root's.
    files["third_party/zlib/.clang-tidy"] = "InheritParentConfig: true\n";
    EXPECT_EQ(cxx::TidyConfigFiles("third_party/zlib/src/inflate.c", "third_party/zlib", read),
              std::vector<std::string>{"third_party/zlib/.clang-tidy"});
    files.erase("third_party/zlib/.clang-tidy");
    EXPECT_TRUE(cxx::TidyConfigFiles("third_party/zlib/src/inflate.c", "third_party/zlib", read).empty());
}

// Rule 6: every warning and error counts, compiler diagnostics among
// them; notes and clang-tidy's summary lines don't.
TEST(CXX010, S02_EveryDiagnosticCounts) {
    EXPECT_EQ(cxx::TidyDiagnostics(""), 0u);
    EXPECT_EQ(cxx::TidyDiagnostics("1 warning generated.\n"), 0u);
    const std::string out =
        "/ws/lib/parser.cpp:12:10: warning: result of integer division used in a floating point context; possible loss of precision "
        "[bugprone-integer-division]\n"
        "   12 |   return a/2*1.0;\n"
        "      |          ^\n"
        "/ws/lib/parser.hpp:3:1: note: expanded from macro 'X' [bugprone-macro]\n"
        "error: unknown argument: '-fno-gcc-only' [clang-diagnostic-error]\n"
        "/ws/lib/lexer.cpp:1:10: fatal error: 'gen.h' file not found [clang-diagnostic-error]\n"
        "/ws/lib/lexer.cpp:7:7: error: use nullptr [modernize-use-nullptr,-warnings-as-errors]\n"
        "3 warnings and 2 errors generated.\n"
        "Error while processing /ws/lib/lexer.cpp.\n";
    EXPECT_EQ(cxx::TidyDiagnostics(out), 4u);
}

// The module flags of a task's system libraries go before its flags, as a
// compile's (CXX-002 rule 5, PKGCONFIG-002).
TEST(CXX010, SystemLibraryCflagsGoBeforeItsFlags) {
    auto c = ok(tidy(parserFields()));
    auto at = cxx::FlagsAt("cxx.tidy", c.run, 1);
    ASSERT_TRUE(at.has_value());
    cxx::Command tail;
    tail.run.assign(c.run.begin() + static_cast<std::ptrdiff_t>(*at), c.run.end());
    EXPECT_EQ(args(tail), "-Wno-unused -Wp,-MD,${tmp}/deps.d");
}

// Rule 6: clang-tidy's summary lines.
TEST(CxxTidy, CXX010_S18_SummaryLinesAreRecognized) {
    EXPECT_TRUE(cxx::IsTidySummaryLine("1 warning generated."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("6553 warnings generated."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("1 error generated."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("3 errors generated.\r"));
    EXPECT_TRUE(cxx::IsTidySummaryLine("2 warnings and 1 error generated."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("1 warning and 2 errors generated."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("Suppressed 6553 warnings (6553 in non-user code)."));
    EXPECT_TRUE(cxx::IsTidySummaryLine("Use -header-filter=.* to display errors from all non-system headers. Use -system-headers to display errors from system headers as well."));
    EXPECT_FALSE(cxx::IsTidySummaryLine("warnings generated."));
    EXPECT_FALSE(cxx::IsTidySummaryLine("1 warning generated"));
    EXPECT_FALSE(cxx::IsTidySummaryLine("x.cpp:1:2: warning: 1 warning generated. [misc-x]"));
    EXPECT_FALSE(cxx::IsTidySummaryLine("2 warnings and generated."));
}

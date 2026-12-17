// Unit tests of Jolt's coverage data, their merge, the converters and the
// HTML report (COVERAGE-001 rules 7, 8, 11 to 14).
#include "coverage/coverage.hpp"
#include "coverage/helper.hpp"
#include "cxx/googletest.hpp"
#include "cxx/primitives.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <string>

using namespace jolt::coverage;
using jolt::dsl::Value;

namespace {

jolt::cxx::Context context(const std::string& toolchain) {
    jolt::cxx::Context c;
    c.toolchain = toolchain;
    c.target_os = "linux";
    c.task_dir = "lib";
    c.task_name = "lib";
    c.config_name = "linux-amd64-" + toolchain + "-cov";
    return c;
}

std::string args(const jolt::cxx::Command& c) {
    std::string s;
    for (const auto& a : c.run) {
        if (!s.empty()) s += " ";
        for (const auto& seg : a.segments) {
            if (seg.kind == jolt::dsl::Segment::Kind::text) s += seg.text;
            if (seg.kind == jolt::dsl::Segment::Kind::placeholder) s += "${" + seg.text + "}";
            if (seg.kind == jolt::dsl::Segment::Kind::path) s += "<" + seg.text + ">";
        }
    }
    return s;
}

jolt::cxx::Command translate(const std::string& kind, const jolt::cxx::FieldValues& f, const jolt::cxx::Context& ctx) {
    auto r = jolt::cxx::Translate(kind, f, ctx);
    if (auto* e = std::get_if<std::string>(&r)) {
        ADD_FAILURE() << *e;
        return {};
    }
    return std::get<jolt::cxx::Command>(r);
}

jolt::cxx::FieldValues compileFields(bool coverage) {
    return {
        {"source", Value::Path("lib/src/parser.cpp")},
        {"optimize", Value::String("none")},
        {"coverage", Value::Bool(coverage)},
    };
}

Data sample(std::int64_t hits, bool taken) {
    Data d;
    FileData& f = d.files["src/parser.cpp"];
    f.lines[3] = hits;
    f.lines[4] = 0;
    f.functions[{3, "parse_number(char const*)"}] = hits;
    f.branches[{4, 0}] = taken;
    f.branches[{4, 1}] = false;
    return d;
}

}  // namespace

TEST(COVERAGE001, Unit_EncodeDecodeRoundTrip) {
    Data d = sample(2, true);
    d.files["dir with space/a%b.cpp"].functions[{1, "f(int, int)"}] = 7;
    auto back = Decode(Encode(d));
    ASSERT_TRUE(std::holds_alternative<Data>(back)) << std::get<std::string>(back);
    EXPECT_EQ(std::get<Data>(back), d);
    EXPECT_EQ(Encode(std::get<Data>(back)), Encode(d));
}

TEST(COVERAGE001, Unit_DecodeRejectsOtherData) {
    EXPECT_TRUE(std::holds_alternative<std::string>(Decode("not coverage\n")));
    EXPECT_TRUE(std::holds_alternative<std::string>(Decode("jolt coverage 1\nL 1 2\n")));  // a line before any file
    EXPECT_TRUE(std::holds_alternative<std::string>(Decode("jolt coverage 1\nF a\nB 1 0 2\n")));
}

TEST(COVERAGE001, Unit_MergeSumsCountsAndOrsBranches) {
    Data a = sample(1, false), b = sample(1, true);
    Data m;
    Merge(m, a);
    Merge(m, b);
    const FileData& f = m.files.at("src/parser.cpp");
    EXPECT_EQ(f.lines.at(3), 2);
    EXPECT_EQ(f.lines.at(4), 0);
    EXPECT_EQ((f.functions.at({3, "parse_number(char const*)"})), 2);
    EXPECT_TRUE((f.branches.at({4, 0})));
    EXPECT_FALSE((f.branches.at({4, 1})));
}

TEST(COVERAGE001, Unit_MergeIsIndependentOfOrder) {
    Data a = sample(1, false), b = sample(3, true), c;
    c.files["src/lexer.cpp"].lines[1] = 5;
    Data x, y;
    for (const Data* d : {&a, &b, &c}) Merge(x, *d);
    for (const Data* d : {&c, &a, &b}) Merge(y, *d);
    EXPECT_EQ(x, y);
    EXPECT_EQ(Encode(x), Encode(y));
}

TEST(COVERAGE001, Unit_FunctionsAreTheSameByFileNameAndFirstLine) {
    Data a, b;
    a.files["a.cpp"].functions[{3, "f()"}] = 1;
    b.files["a.cpp"].functions[{4, "f()"}] = 1;   // another first line: another function
    b.files["b.cpp"].functions[{3, "f()"}] = 1;   // another file
    b.files["a.cpp"].functions[{3, "g()"}] = 1;   // another name
    Merge(a, b);
    EXPECT_EQ(a.files.at("a.cpp").functions.size(), 3u);
    EXPECT_EQ((a.files.at("a.cpp").functions.at({3, "f()"})), 1);
}

TEST(COVERAGE001, Unit_PercentIsTruncatedToOneDecimal) {
    EXPECT_EQ(Percent(3, 4), "75.0");
    EXPECT_EQ(Percent(9996, 10000), "99.9");
    EXPECT_EQ(Percent(1, 3), "33.3");
    EXPECT_EQ(Percent(2, 3), "66.6");
    EXPECT_EQ(Percent(4, 4), "100.0");
    EXPECT_EQ(Percent(0, 7), "0.0");
    EXPECT_EQ(Percent(0, 0), "–");
}

TEST(COVERAGE001, Unit_WorkspacePathKeepsOnlyFilesUnderTheRoot) {
    EXPECT_EQ(WorkspacePath("/jolt/ws/src/a.cpp", "/x", "/jolt/ws"), std::optional<std::string>("src/a.cpp"));
    EXPECT_EQ(WorkspacePath("src/a.cpp", "/jolt/ws/lib", "/jolt/ws"), std::optional<std::string>("lib/src/a.cpp"));
    EXPECT_EQ(WorkspacePath("../b.h", "/jolt/ws/lib", "/jolt/ws"), std::optional<std::string>("b.h"));
    EXPECT_EQ(WorkspacePath("/nix/store/x-gcc/include/c++/vector", "/jolt/ws", "/jolt/ws"), std::nullopt);
    EXPECT_EQ(WorkspacePath("/jolt/out/gen/version.cpp", "/jolt/ws", "/jolt/ws"), std::nullopt);
    EXPECT_EQ(WorkspacePath("/jolt/wsx/a.cpp", "/jolt/ws", "/jolt/ws"), std::nullopt);
    EXPECT_EQ(WorkspacePath("../../etc/a.h", "/jolt/ws", "/jolt/ws"), std::nullopt);
}

TEST(COVERAGE001, Unit_FromGcovJsonKeepsWorkspaceFilesAndDropsThrowBranches) {
    const std::string json =
        R"j({"format_version":"2","current_working_directory":"/jolt/ws/lib","data_file":"p.gcda","files":[)j"
        R"j({"file":"/usr/include/c++/16/vector","functions":[],"lines":[{"line_number":5,"count":1,"branches":[]}]},)j"
        R"j({"file":"src/p.cpp","functions":[{"name":"_Z1fi","demangled_name":"f(int)","start_line":2,"execution_count":1},)j"
        R"j({"name":"_Z1gi","demangled_name":"g(int)","start_line":3,"execution_count":0}],)j"
        R"j("lines":[{"line_number":2,"count":1,"branches":[{"count":1,"throw":false},{"count":0,"throw":false}]},)j"
        R"j({"line_number":3,"count":0,"branches":[{"count":0,"throw":false},{"count":0,"throw":true}]}]}]})j"
        "\n";
    auto r = FromGcovJson(json, "/jolt/ws", "");
    ASSERT_TRUE(std::holds_alternative<Data>(r)) << std::get<std::string>(r);
    const Data& d = std::get<Data>(r);
    ASSERT_EQ(d.files.size(), 1u);
    const FileData& f = d.files.at("lib/src/p.cpp");
    EXPECT_EQ(f.lines.at(2), 1);
    EXPECT_EQ(f.lines.at(3), 0);
    EXPECT_EQ((f.functions.at({2, "f(int)"})), 1);
    EXPECT_EQ((f.functions.at({3, "g(int)"})), 0);
    EXPECT_EQ(f.branches.size(), 3u);  // the throw branch is left out
    EXPECT_TRUE((f.branches.at({2, 0})));
    EXPECT_FALSE((f.branches.at({2, 1})));
    // An included workspace's compiles: their paths under its directory.
    auto inc = FromGcovJson(json, "/jolt/ws", "third_party/zlib");
    ASSERT_TRUE(std::holds_alternative<Data>(inc));
    EXPECT_TRUE(std::get<Data>(inc).files.contains("third_party/zlib/lib/src/p.cpp"));
}

TEST(COVERAGE001, Unit_FromLcov) {
    const std::string lcov = "SF:/jolt/ws/src/p.cpp\nFN:2,_Z1fi\nFN:3,_Z1gi\nFNDA:1,_Z1fi\nFNDA:0,_Z1gi\nDA:2,1\nDA:3,0\n"
                             "BRDA:2,0,0,1\nBRDA:2,0,1,0\nend_of_record\nSF:/usr/include/vector\nDA:1,1\nend_of_record\n";
    auto r = FromLcov(lcov, "/jolt/ws");
    ASSERT_TRUE(std::holds_alternative<Data>(r)) << std::get<std::string>(r);
    const Data& d = std::get<Data>(r);
    ASSERT_EQ(d.files.size(), 1u);
    const FileData& f = d.files.at("src/p.cpp");
    EXPECT_EQ((f.functions.at({2, "f(int)"})), 1);
    EXPECT_EQ((f.functions.at({3, "g(int)"})), 0);
    EXPECT_EQ(f.lines.at(2), 1);
    EXPECT_TRUE((f.branches.at({2, 0})));
    EXPECT_FALSE((f.branches.at({2, 1})));
}

TEST(COVERAGE001, Unit_ListedFiltersIncludedWorkspacesAndExcludes) {
    Data d;
    for (const char* p : {"src/a.cpp", "tests/a_test.cpp", "tests/sub/b_test.cpp", "third_party/zlib/zlib.c", "third_party/zlib/sub/x.c", "lib/x.cpp"}) {
        d.files[p].lines[1] = 1;
    }
    auto names = [](const Data& x) {
        std::vector<std::string> out;
        for (const auto& [p, f] : x.files) out.push_back(p);
        return out;
    };
    Data root = Listed(d, "", {"third_party/zlib"}, {"tests/**"});
    EXPECT_EQ(names(root), (std::vector<std::string>{"lib/x.cpp", "src/a.cpp"}));
    // The included workspace's own report: its files, relative to its root.
    Data zlib = Listed(d, "third_party/zlib", {"third_party/zlib"}, {});
    EXPECT_EQ(names(zlib), (std::vector<std::string>{"sub/x.c", "zlib.c"}));
    Data star = Listed(d, "", {}, {"*/*.cpp"});
    EXPECT_EQ(names(star), (std::vector<std::string>{"tests/sub/b_test.cpp", "third_party/zlib/sub/x.c", "third_party/zlib/zlib.c"}));
}

TEST(COVERAGE001, Unit_ReportPages) {
    Data d = sample(1, true);
    d.files["src/lexer.cpp"].lines[1] = 0;
    d.files["src/lexer.cpp"].functions[{1, "lex()"}] = 0;
    auto src = [](const std::string& p) -> std::optional<std::string> {
        if (p == "src/parser.cpp") return std::string("// a\n// b\nint parse_number(const char* s) {\n  if (s) return 1; else return 2;\n}\n");
        return std::string("int lex() { return 0; }\n");
    };
    auto pages = Report(d, src);
    ASSERT_EQ(pages.size(), 3u);
    EXPECT_EQ(pages[0].first, "index.html");
    EXPECT_EQ(pages[1].first, "files/src/lexer.cpp.html");
    EXPECT_EQ(pages[2].first, "files/src/parser.cpp.html");
    const std::string& index = pages[0].second;
    // Sorted by path, linked to their pages; a file without branches shows –.
    EXPECT_LT(index.find("src/lexer.cpp"), index.find("src/parser.cpp"));
    EXPECT_NE(index.find("href=\"files/src/parser.cpp.html\""), std::string::npos);
    EXPECT_NE(index.find("<td>1</td><td>2</td><td>50.0 %</td>"), std::string::npos) << index;
    EXPECT_NE(index.find("<td>–</td><td>–</td><td>–</td>"), std::string::npos) << index;
    // Nothing from the network.
    EXPECT_EQ(index.find("http"), std::string::npos);
    EXPECT_EQ(index.find("<script"), std::string::npos);
    const std::string& parser = pages[2].second;
    EXPECT_NE(parser.find("href=\"../../index.html\""), std::string::npos);
    EXPECT_NE(parser.find("<tr id=\"L4\" class=\"miss\"><td>4</td><td>0</td><td>1/2</td>"), std::string::npos) << parser;
    EXPECT_NE(parser.find("<tr id=\"L1\"><td>1</td><td></td><td></td><td class=\"text\">// a</td>"), std::string::npos) << parser;
    EXPECT_NE(parser.find("parse_number(char const*)"), std::string::npos);
    EXPECT_NE(parser.find("const char* s"), std::string::npos);
}

TEST(COVERAGE001, Unit_ReportIsByteIdentical) {
    Data a = sample(1, false), b = sample(2, true);
    Data x, y;
    Merge(x, a);
    Merge(x, b);
    Merge(y, b);
    Merge(y, a);
    auto src = [](const std::string&) -> std::optional<std::string> { return std::string("x\n"); };
    EXPECT_EQ(Report(x, src), Report(y, src));
}

// ---- the instrumentation (rules 2 and 3)

TEST(COVERAGE001, Unit_GccCompilesWithCoverageAndANotesFile) {
    auto c = translate("cxx.compile", compileFields(true), context("gcc"));
    const std::string a = args(c);
    EXPECT_NE(a.find(" --coverage -frandom-seed=src/parser.cpp.o -fprofile-note=${out}/src/parser.cpp.gcno -dumpbase /jolt/coverage/lib/src/parser.cpp"),
              std::string::npos)
        << a;
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"src/parser.cpp.o", "src/parser.cpp.gcno"}));
    auto plain = translate("cxx.compile", compileFields(false), context("gcc"));
    EXPECT_EQ(args(plain).find("coverage"), std::string::npos) << args(plain);
    EXPECT_EQ(plain.outputs, (std::vector<std::string>{"src/parser.cpp.o"}));
}

TEST(COVERAGE001, Unit_ClangCompilesWithProfileInstrumentation) {
    auto c = translate("cxx.compile", compileFields(true), context("clang"));
    const std::string a = args(c);
    EXPECT_NE(a.find(" -fprofile-instr-generate -fcoverage-mapping"), std::string::npos) << a;
    EXPECT_EQ(a.find("--coverage"), std::string::npos) << a;
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"src/parser.cpp.o"}));
}

TEST(COVERAGE001, Unit_ALinkWithCoverageLinksTheRuntime) {
    jolt::cxx::FieldValues f = {{"objects", Value::List({Value::Generated("lib/cxx.compile#0", "a.o")})}, {"coverage", Value::Bool(true)}};
    EXPECT_NE(args(translate("cxx.link", f, context("gcc"))).find(" --coverage "), std::string::npos);
    EXPECT_NE(args(translate("cxx.link", f, context("clang"))).find(" -fprofile-instr-generate "), std::string::npos);
    f["coverage"] = Value::Bool(false);
    EXPECT_EQ(args(translate("cxx.link", f, context("gcc"))).find("coverage"), std::string::npos);
}

TEST(COVERAGE001, Unit_TaskKeyIsAPathComponent) {
    EXPECT_EQ(TaskKey("lib.tests"), "lib.tests");
    EXPECT_EQ(TaskKey("a/b c"), "a%2Fb%20c");
}

TEST(COVERAGE001, Unit_TheTestJobRunsItsProgramThroughTheCoverageHelper) {
    const Value program = Value::Generated("lib.tests@linux-amd64-gcc-cov/cxx.executable#1", "lib.tests");
    auto ctx = context("gcc");
    ctx.task_name = "unittests";
    ctx.program_task = [&](const Value& p) -> std::optional<std::string> {
        if (p == program) return "lib.tests";
        return std::nullopt;
    };
    jolt::cxx::FieldValues f;
    f["program"] = program;
    f["coverage"] = Value::Bool(true);
    f["notes"] = Value::List({Value::Generated("lib@linux-amd64-gcc-cov/cxx.library#0", "src/parser.cpp.gcno")});
    auto r = jolt::cxx::googletest::Translate("googletest.run", f, ctx);
    ASSERT_TRUE(std::holds_alternative<jolt::cxx::Command>(r)) << std::get<std::string>(r);
    const auto& c = std::get<jolt::cxx::Command>(r);
    EXPECT_EQ(args(c),
              "${coverage.helper} ${coverage.mode} --data=${out}/lib.tests.cov --raw=${out}/lib.tests.raw --tmp=${tmp}/coverage "
              "--error=${out}/lib.tests.coverage-error --task=lib.tests --gcov=${toolchain.gcov} --profdata=${toolchain.llvm_profdata} "
              "--cov=${toolchain.llvm_cov} --note=lib/src/parser.cpp=${coverage.workspace:lib@linux-amd64-gcc-cov/cxx.library#0}=<src/parser.cpp.gcno> -- "
              "${tool:@program} --gtest_filter=* --gtest_output=xml:${out}/lib.tests.xml");
    EXPECT_EQ(c.outputs, (std::vector<std::string>{"lib.tests.xml", "lib.tests.cov"}));
    // Without coverage, the program runs by itself.
    f["coverage"] = Value::Bool(false);
    auto plain = std::get<jolt::cxx::Command>(jolt::cxx::googletest::Translate("googletest.run", f, ctx));
    EXPECT_EQ(args(plain).find("coverage"), std::string::npos) << args(plain);
}

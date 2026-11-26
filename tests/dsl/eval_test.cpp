// Tests of evaluation (DSL-002: types and paths; DSL-003: no hidden inputs,
// built-in operations and glob). Scenario tests are named after the IDs.
#include "dsl/eval.hpp"

#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

using namespace jolt::dsl;
namespace fs = std::filesystem;

namespace {

// A parsed file kept alive with the expression it holds.
struct Parsed {
    std::shared_ptr<File> file;
    const Expr* expr = nullptr;
};

// Parses text as the value of x in a task in path, on line line_no.
Parsed parseExpr(const std::string& text, const std::string& path = "lib/jolt.build", int line_no = 2) {
    std::string src = "task t {\n";
    for (int k = 2; k < line_no; ++k) src += "  # line\n";
    src += "  x = " + text + "\n}\n";
    auto r = Parse(SourceFile{path, src, KindOf(path)});
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    auto f = std::make_shared<File>(std::move(*r.file));
    return Parsed{f, f->stmts[0].body->stmts[0].value.get()};
}

std::variant<Value, EvalError> eval(const std::string& text, const Scope& scope = Scope(),
                                    std::optional<ValueType> expected = std::nullopt,
                                    const std::string& path = "lib/jolt.build", int line_no = 2,
                                    fs::path workspace = {}, std::vector<GlobRecord>* globs = nullptr) {
    Parsed p = parseExpr(text, path, line_no);
    if (!p.expr) return EvalError{path, {}, "parse failed"};
    EvalContext ctx{path, workspace, globs};
    return Evaluate(*p.expr, scope, ctx, expected);
}

Value ok(const std::variant<Value, EvalError>& r) {
    if (auto* e = std::get_if<EvalError>(&r)) {
        ADD_FAILURE() << e->String();
        return {};
    }
    return std::get<Value>(r);
}

EvalError err(const std::variant<Value, EvalError>& r) {
    if (!std::holds_alternative<EvalError>(r)) {
        ADD_FAILURE() << "expected an error, got " << std::get<Value>(r).String();
        return {};
    }
    return std::get<EvalError>(r);
}

const ValueType listOfPaths = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));

class TempWorkspace {
public:
    TempWorkspace() {
        root = fs::temp_directory_path() /
               ("jolt-eval-test-" + std::to_string(::getpid()) + "-" +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempWorkspace() { fs::remove_all(root); }
    void file(const std::string& rel) {
        fs::create_directories((root / rel).parent_path());
        std::ofstream(root / rel) << "x";
    }
    fs::path root;
};

}  // namespace

// ---- DSL-002 scenarios

TEST(DSL002, S01_ValueOfWrongTypeIsRejected) {
    auto e = err(eval("true", Scope(), listOfPaths, "lib/jolt.build", 4));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("expected list<path>"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("found bool"), std::string::npos) << e.message;
}

TEST(DSL002, S02_PathsAreRelativeToTheirFile) {
    EXPECT_EQ(ok(eval(R"(["src/a.cpp"])", Scope(), listOfPaths)).String(), "[path:lib/src/a.cpp]");
}

TEST(DSL002, S03_PathThatEscapesTheWorkspaceIsRejected) {
    auto e = err(eval(R"(["../../outside.cpp"])", Scope(), listOfPaths, "lib/jolt.build", 5));
    EXPECT_EQ(e.pos.line, 5);
    EXPECT_NE(e.message.find("../../outside.cpp"), std::string::npos) << e.message;
}

TEST(DSL002, S04_PathMembers) {
    Scope s;
    s.Set("p", Value::Path("src/net/socket.cpp"));
    EXPECT_EQ(ok(eval("p.stem", s)), Value::String("socket"));
    EXPECT_EQ(ok(eval("p.ext", s)), Value::String(".cpp"));
    EXPECT_EQ(ok(eval("p.name", s)), Value::String("socket.cpp"));
    EXPECT_EQ(ok(eval("p.dir", s)), Value::Path("src/net"));
}

// ---- DSL-002 rules

TEST(DSL002, PathsAreNormalized) {
    EXPECT_EQ(ok(eval(R"(["./src/../include//a.h"])", Scope(), listOfPaths)).String(), "[path:lib/include/a.h]");
    EXPECT_EQ(ok(eval(R"(["../app/main.cpp"])", Scope(), listOfPaths)).String(), "[path:app/main.cpp]");
}

TEST(DSL002, AbsolutePathsAreOutsideTheWorkspace) {
    EXPECT_FALSE(ResolvePath("lib", "/etc/passwd"));
    EXPECT_FALSE(ResolvePath("lib", "C:/x"));
}

TEST(DSL002, ElementOfWrongTypeNamesTheListTypes) {
    auto e = err(eval(R"(["a.cpp", true])", Scope(), listOfPaths));
    EXPECT_NE(e.message.find("expected list<path>, found list<bool>"), std::string::npos) << e.message;
}

TEST(DSL002, TypesFromDeclarations) {
    auto parsed = Parse(SourceFile{"x.rules", "rule r {\n  param a: map<string, list<path>>\n  param b: lst<int>\n}\n", FileKind::rules});
    ASSERT_FALSE(parsed.error);
    const auto& params = parsed.file->stmts[0].body->stmts;
    auto a = TypeFromAst(params[0].type, "x.rules");
    ASSERT_TRUE(std::holds_alternative<ValueType>(a));
    EXPECT_EQ(std::get<ValueType>(a).String(), "map<string, list<path>>");
    auto b = TypeFromAst(params[1].type, "x.rules");
    ASSERT_TRUE(std::holds_alternative<EvalError>(b));
    EXPECT_NE(std::get<EvalError>(b).message.find("unknown type \"lst\""), std::string::npos);
}

TEST(DSL002, Quantities) {
    EXPECT_EQ(ok(eval("12 GiB")), Value::Size(12LL << 30));
    EXPECT_EQ(ok(eval("2 h")), Value::Duration(7200));
    EXPECT_NE(err(eval("12 GB")).message.find("12 GB: use 12 GiB"), std::string::npos);
    EXPECT_NE(err(eval("30 m")).message.find("30 m: use 30 min"), std::string::npos);
}

TEST(DSL002, UnknownNameIsAnError) {
    auto e = err(eval("nothing"));
    EXPECT_NE(e.message.find("unknown name \"nothing\""), std::string::npos);
    EXPECT_EQ(e.pos.col, 7);
}

TEST(DSL002, MissingMapKeyIsAnError) {
    Scope s;
    s.Set("config", Value::Map({{"os", Value::String("linux")}}));
    EXPECT_EQ(ok(eval("config.os", s)), Value::String("linux"));
    EXPECT_NE(err(eval("config.arch", s)).message.find("no \"arch\" in \"config\""), std::string::npos);
}

// ---- DSL-003 scenarios

TEST(DSL003, S01_GlobResultsAreSortedAndRecorded) {
    TempWorkspace ws;
    ws.file("lib/src/b.cpp");
    ws.file("lib/src/a.cpp");
    ws.file("lib/src/notes.txt");
    std::vector<GlobRecord> globs;
    EXPECT_EQ(ok(eval(R"(glob("src/*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root, &globs)).String(),
              "[path:lib/src/a.cpp, path:lib/src/b.cpp]");
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_EQ(globs[0].pattern, "lib/src/*.cpp");
    auto before = globs[0].matches;

    // Adding a matching file changes what was recorded, and with it the
    // influences of the task's jobs.
    ws.file("lib/src/c.cpp");
    globs.clear();
    ok(eval(R"(glob("src/*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root, &globs));
    ASSERT_EQ(globs.size(), 1u);
    EXPECT_NE(globs[0].matches, before);
}

TEST(DSL003, S04_ListComprehensionFiltersAndMaps) {
    Scope s;
    s.Set("files", ok(eval(R"(["a.cpp", "b.h", "c.cpp"])")));
    EXPECT_EQ(ok(eval(R"([for f in files if ends_with(f, ".cpp"): replace(f, ".cpp", ".o")])", s)).String(),
              R"(["a.o", "c.o"])");
}

// ---- DSL-003 rules

TEST(DSL003, GlobNeverFollowsSymbolicLinks) {
    TempWorkspace ws;
    ws.file("lib/src/a.cpp");
    ws.file("other/b.cpp");
    fs::create_directory_symlink(ws.root / "other", ws.root / "lib/src/linked");
    fs::create_symlink(ws.root / "lib/src/a.cpp", ws.root / "lib/src/alias.cpp");
    EXPECT_EQ(ok(eval(R"(glob("src/**/*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root)).String(),
              "[path:lib/src/a.cpp]");
}

TEST(DSL003, GlobDoubleStarMatchesAnyDepth) {
    TempWorkspace ws;
    ws.file("lib/include/a.h");
    ws.file("lib/include/x/y/b.h");
    ws.file("lib/include/x/c.hpp");
    EXPECT_EQ(ok(eval(R"(glob("include/**/*.h"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root)).String(),
              "[path:lib/include/a.h, path:lib/include/x/y/b.h]");
}

TEST(DSL003, GlobOutsideTheWorkspaceIsAnError) {
    TempWorkspace ws;
    EXPECT_NE(err(eval(R"(glob("../../*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root)).message.find("outside the workspace"),
              std::string::npos);
}

TEST(DSL003, BuiltinOperations) {
    Scope s;
    s.Set("debug", Value::Bool(true));
    s.Set("os", Value::String("windows"));
    EXPECT_EQ(ok(eval(R"(["a"] + ["b"])", s)).String(), R"(["a", "b"])");
    EXPECT_EQ(ok(eval(R"("b" in ["a", "b"])", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval(R"(os == "windows" ? ["WIN32"] : [])", s)).String(), R"(["WIN32"])");
    EXPECT_EQ(ok(eval(R"(os != "windows")", s)), Value::Bool(false));
    EXPECT_EQ(ok(eval("!debug || debug && true", s)), Value::Bool(true));
    EXPECT_EQ(ok(eval(R"("${os}-${debug}-${3}")", s)), Value::String("windows-true-3"));
}

TEST(DSL003, StringFunctions) {
    EXPECT_EQ(ok(eval(R"(join(["a", "b"], ","))")), Value::String("a,b"));
    EXPECT_EQ(ok(eval(R"(replace("a.cpp.cpp", ".cpp", ".o"))")), Value::String("a.o.o"));
    EXPECT_EQ(ok(eval(R"(starts_with("libfoo", "lib"))")), Value::Bool(true));
    EXPECT_EQ(ok(eval(R"(ends_with("a.h", ".cpp"))")), Value::Bool(false));
    EXPECT_EQ(ok(eval(R"(split("a,b,,c", ","))")).String(), R"(["a", "b", "", "c"])");
}

TEST(DSL003, ListFunctions) {
    Scope s;
    s.Set("srcs", Value::List({Value::Path("b.cpp"), Value::Path("a.h"), Value::Path("a.cpp"), Value::Path("b.cpp")}));
    EXPECT_EQ(ok(eval(R"(filter_ext(srcs, ".cpp"))", s)).String(), "[path:b.cpp, path:a.cpp, path:b.cpp]");
    EXPECT_EQ(ok(eval("unique(srcs)", s)).String(), "[path:b.cpp, path:a.h, path:a.cpp]");
    EXPECT_EQ(ok(eval("sorted(srcs)", s)).String(), "[path:a.cpp, path:a.h, path:b.cpp, path:b.cpp]");
    EXPECT_EQ(ok(eval("sorted([3, 1, 2])")).String(), "[1, 2, 3]");
}

TEST(DSL003, NoOtherFunctionsExist) {
    // Nothing reads the environment, the clock, files (other than glob) or the network.
    for (const char* fn : {"getenv(\"HOME\")", "time()", "read(\"a\")", "fetch(\"https://x\")"}) {
        EXPECT_NE(err(eval(fn)).message.find("unknown function"), std::string::npos) << fn;
    }
}

TEST(DSL003, OperationsCheckTheirTypes) {
    EXPECT_NE(err(eval(R"("a" + "b")")).message.find("joins two lists"), std::string::npos);
    EXPECT_NE(err(eval(R"(1 == "1")")).message.find("compares values of one type"), std::string::npos);
    EXPECT_NE(err(eval(R"(1 ? 2 : 3)")).message.find("needs a bool"), std::string::npos);
    EXPECT_NE(err(eval(R"("a" in "abc")")).message.find("needs a list"), std::string::npos);
    EXPECT_NE(err(eval(R"(sorted(["a", 1]))")).message.find("of one type"), std::string::npos);
}

TEST(DSL003, PlaceholdersAndPathsStaySymbolicInStrings) {
    Scope s;
    s.Set("out", Value::Placeholder("out"));
    s.Set("p", Value::Path("api/a.proto"));
    Value v = ok(eval(R"("--cpp_out=${out} ${p} ${p.stem}.pb.cc")", s));
    ASSERT_EQ(v.segments.size(), 5u);
    EXPECT_EQ(v.segments[1], (Segment{Segment::Kind::placeholder, "out"}));
    EXPECT_EQ(v.segments[3], (Segment{Segment::Kind::path, "api/a.proto"}));
    EXPECT_EQ(v.segments[4].text, " a.pb.cc");
}

TEST(DSL003, EvaluationIsTheSameEveryTime) {
    TempWorkspace ws;
    ws.file("lib/src/z.cpp");
    ws.file("lib/src/a.cpp");
    ws.file("lib/src/m/b.cpp");
    std::string first = ok(eval(R"(glob("src/**/*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root)).String();
    for (int k = 0; k < 5; ++k) {
        EXPECT_EQ(ok(eval(R"(glob("src/**/*.cpp"))", Scope(), std::nullopt, "lib/jolt.build", 2, ws.root)).String(), first);
    }
}

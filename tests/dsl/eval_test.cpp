// Tests of evaluation (DSL-002: types and paths; DSL-003: no hidden inputs,
// built-in operations and glob). Scenario tests are named after the IDs.
#include "dsl/eval.hpp"
#include "files/paths.hpp"

#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <memory>
#include <string>

using namespace jolt::dsl;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)
namespace gos = gopp::os;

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
                                    std::string workspace = {}, std::vector<GlobRecord>* globs = nullptr) {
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
        root = filepath::Join(gos::TempDir(), "jolt-eval-test-" + std::to_string(gos::Getpid()) + "-" +
                                                  ::testing::UnitTest::GetInstance()->current_test_info()->name())
                   .str();
        (void)gos::RemoveAll(root);
        (void)gos::MkdirAll(root, 0777);
    }
    ~TempWorkspace() { (void)gos::RemoveAll(root); }
    void file(const std::string& rel) {
        (void)gos::MkdirAll(filepath::Dir(filepath::Join(root, rel)), 0777);
        (void)gos::WriteFile(filepath::Join(root, rel), "x", 0666);
    }
    std::string root;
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

// ---- DSL-001 scenarios that evaluate map literals

TEST(DSL001, S07_AMapKeyIsANameWithHyphensOrAString) {
    Value m = ok(eval(R"({ protoc-gen-cpp = "a", "x.y" = "b", "for" = "c" })"));
    ASSERT_EQ(m.kind, Value::Kind::map);
    std::vector<std::string> keys;
    for (const auto& [k, v] : m.entries) keys.push_back(k);
    EXPECT_EQ(keys, (std::vector<std::string>{"for", "protoc-gen-cpp", "x.y"}));
    // A name key may be a word of the language, and is never a read.
    Value w = ok(eval(R"({ true = 1, task = 2, in = 3 })"));
    EXPECT_EQ(w.entries.size(), 3u);
}

TEST(DSL001, S09_EscapesWorkInAQuotedMapKey) {
    Value m = ok(eval(R"({ "a\"b" = "1" })"));
    ASSERT_EQ(m.entries.size(), 1u);
    EXPECT_EQ(m.entries[0].first, "a\"b");
    // And \$ writes a $ that starts no interpolation.
    Value d = ok(eval(R"({ "\${x}" = "1" })"));
    ASSERT_EQ(d.entries.size(), 1u);
    EXPECT_EQ(d.entries[0].first, "${x}");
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

TEST(DSL003, S05_ListsAndMapsAreIndexed) {
    Scope s;
    s.Set("programs", ok(eval(R"(["protoc", "protoc-gen-cpp"])")));
    s.Set("counts", ok(eval(R"({ a = 1, b = 2 })")));
    EXPECT_EQ(ok(eval("programs[0]", s)).String(), R"("protoc")");
    EXPECT_EQ(ok(eval("programs[1]", s)).String(), R"("protoc-gen-cpp")");
    EXPECT_EQ(ok(eval(R"(counts["b"])", s)).String(), "2");
}

TEST(DSL003, S06_AnIndexPastTheEndOfAListIsAnError) {
    Scope s;
    s.Set("programs", ok(eval(R"(["protoc", "protoc-gen-cpp"])")));
    auto e = err(eval("programs[2]", s, std::nullopt, "lib/jolt.build", 4));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("index 2"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("length is 2"), std::string::npos) << e.message;
}

TEST(DSL003, S07_AKeyAMapDoesntHaveIsAnError) {
    Scope s;
    s.Set("counts", ok(eval(R"({ a = 1, b = 2 })")));
    auto e = err(eval(R"(counts["c"])", s, std::nullopt, "lib/jolt.build", 4));
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find(R"(no key "c")"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find(R"("a", "b")"), std::string::npos) << e.message;
}

TEST(DSL003, S08_AMapComprehensionBuildsAMapFromAList) {
    Scope s;
    s.Set("programs", ok(eval(R"(["protoc", "protoc-gen-cpp", "README"])")));
    EXPECT_EQ(ok(eval(R"({for p in programs if p != "README": p = "bin/${p}"})", s)).String(),
              R"({ protoc = "bin/protoc", protoc-gen-cpp = "bin/protoc-gen-cpp" })");
}

TEST(DSL003, S09_TwoEqualKeysInAMapComprehensionAreAnError) {
    auto e = err(eval(R"({for f in ["a.c", "a.h"]: replace(f, ".h", ".c") = f})", Scope(), std::nullopt, "lib/jolt.build", 6));
    EXPECT_EQ(e.pos.line, 6);
    EXPECT_NE(e.message.find(R"("a.c")"), std::string::npos) << e.message;
}

TEST(DSL003, S10_AComprehensionOverAMapIsAnError) {
    auto e = err(eval(R"([for k in { a = "1" }: k])", Scope(), std::nullopt, "lib/jolt.build", 5));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 5);
    EXPECT_NE(e.message.find("found map"), std::string::npos) << e.message;
    // So is a map comprehension over a map.
    EXPECT_NE(err(eval(R"({for k in { a = "1" }: k = k})")).message.find("found map"), std::string::npos);
}

TEST(DSL003, S14_OutInATasksBodyIsAnUnknownName) {
    auto e = err(eval(R"(["OUT=${out}"])", Scope(), std::nullopt, "lib/jolt.build", 4));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("unknown name \"out\""), std::string::npos) << e.message;
}

TEST(DSL003, S17_TwoEntriesOfAMapLiteralWithTheSameKeyAreAnError) {
    auto e = err(eval(R"({ a = "1", "a" = "2" })", Scope(), std::nullopt, "lib/jolt.build", 4));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_EQ(e.pos.col, 18);  // the second entry
    EXPECT_NE(e.message.find("\"a\""), std::string::npos) << e.message;
}

TEST(DSL003, S18_AMapLiteralsEntriesAreOrderedByKey) {
    EXPECT_EQ(ok(eval(R"({ b = "1", a = "2" } == { a = "2", b = "1" })")), Value::Bool(true));
    Value m = ok(eval(R"({ b = "1", a = "2" })"));
    ASSERT_EQ(m.entries.size(), 2u);
    EXPECT_EQ(m.entries[0].first, "a");
    EXPECT_EQ(m.entries[1].first, "b");
    // In UTF-8 byte order: upper case before lower case, and "é" after "z".
    Value u = ok(eval(R"({ "é" = 1, z = 2, B = 3, a = 4 })"));
    std::vector<std::string> keys;
    for (const auto& [k, v] : u.entries) keys.push_back(k);
    EXPECT_EQ(keys, (std::vector<std::string>{"B", "a", "z", "é"}));
}

TEST(DSL003, IndexesChainWithMembersAndCalls) {
    Scope s;
    s.Set("deps", ok(eval(R"({ cmake = { prefix = ["p1", "p2"] } })")));
    EXPECT_EQ(ok(eval("deps.cmake.prefix[1]", s)).String(), R"("p2")");
    EXPECT_EQ(ok(eval(R"(split("a,b", ",")[1])", s)).String(), R"("b")");
    EXPECT_EQ(ok(eval(R"([["x"]][0][0])", s)).String(), R"("x")");
    // An index binds tighter than operators.
    EXPECT_EQ(ok(eval(R"(["a"] + [["b"]][0])", s)).String(), R"(["a", "b"])");
    EXPECT_EQ(ok(eval(R"(!([true][0]))", s)).String(), "false");
}

TEST(DSL003, IndexesCheckTheirTypes) {
    Scope s;
    s.Set("l", ok(eval(R"(["a"])")));
    s.Set("m", ok(eval(R"({ a = 1 })")));
    EXPECT_NE(err(eval(R"(l["a"])", s)).message.find("a list's index is an int"), std::string::npos);
    EXPECT_NE(err(eval("m[0]", s)).message.find("a map's key is a string"), std::string::npos);
    EXPECT_NE(err(eval(R"("abc"[0])", s)).message.find("only a list or a map can be indexed"), std::string::npos);
    EXPECT_NE(err(eval(R"({ }["a"])", s)).message.find("it is empty"), std::string::npos);
}

TEST(DSL003, MapComprehensionsCheckTheirKeysAndOrderThem) {
    EXPECT_EQ(ok(eval(R"({for x in ["b", "a"]: x = x})")).String(), R"({ a = "a", b = "b" })");
    EXPECT_EQ(ok(eval(R"({for x in []: x = x})")).String(), "{}");
    EXPECT_NE(err(eval(R"({for x in [1, 2]: x = x})")).message.find("a map's key is a string, found int"), std::string::npos);
    EXPECT_NE(err(eval(R"({for x in "ab": x = x})")).message.find("needs a list"), std::string::npos);
}

// ---- DSL-003 rules

TEST(DSL003, GlobNeverFollowsSymbolicLinks) {
    TempWorkspace ws;
    ws.file("lib/src/a.cpp");
    ws.file("other/b.cpp");
    ASSERT_FALSE(gos::Symlink(filepath::Join(ws.root, "other"), filepath::Join(ws.root, "lib/src/linked")));
    ASSERT_FALSE(gos::Symlink(filepath::Join(ws.root, "lib/src/a.cpp"), filepath::Join(ws.root, "lib/src/alias.cpp")));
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

// ---- the path operator / (DSL-002, DSL-003)

namespace {

// blake3_src.download.dir: the directory output tree/ of a dependency's job.
Scope downloadScope() {
    Scope s;
    s.Set("d", Value::Generated("blake3_src@linux-amd64-gcc/http.get#0", "tree/"));
    s.Set("f", Value::Generated("blake3_src@linux-amd64-gcc/http.get#0", "file/b.tar"));
    s.Set("w", Value::Path("lib/src"));
    s.Set("root", Value::Path(""));
    return s;
}

}  // namespace

TEST(DSL002, S06_ASubdirectoryOfADependencysArtifactIsNamedWithSlash) {
    Value v = ok(eval(R"(d / "c")", downloadScope()));
    EXPECT_EQ(v, Value::Generated("blake3_src@linux-amd64-gcc/http.get#0", "tree/c"));
    // It stays a path into the artifact where a path param takes it.
    EXPECT_EQ(ok(eval(R"(d / "c")", downloadScope(), ValueType::Of(ValueType::Kind::path))), v);
}

TEST(DSL002, S07_ADotDotPartOnTheRightOfSlashIsAnError) {
    auto e = err(eval(R"(d / "../c")", downloadScope(), std::nullopt, "blake3/jolt.build", 6));
    EXPECT_EQ(e.path, "blake3/jolt.build");
    EXPECT_EQ(e.pos.line, 6);
    EXPECT_EQ(e.pos.col, 9);  // the "/" of "  x = d / ..."
    EXPECT_NE(e.message.find("\"..\""), std::string::npos) << e.message;
}

TEST(DSL002, S08_APathOnTheRightOfSlashIsAnError) {
    auto e = err(eval("d / d", downloadScope(), std::nullopt, "blake3/jolt.build", 6));
    EXPECT_EQ(e.path, "blake3/jolt.build");
    EXPECT_EQ(e.pos.line, 6);
    EXPECT_EQ(e.pos.col, 9);
    EXPECT_NE(e.message.find("expected string, found path"), std::string::npos) << e.message;
}

TEST(DSL002, SlashKeepsTheKindOfItsLeftSide) {
    Scope s = downloadScope();
    // A workspace path stays one, below the path, normalized.
    EXPECT_EQ(ok(eval(R"(w / "net/socket.cpp")", s)), Value::Path("lib/src/net/socket.cpp"));
    EXPECT_EQ(ok(eval(R"(w / "./net/./x")", s)), Value::Path("lib/src/net/x"));
    EXPECT_EQ(ok(eval(R"(root / "a")", s)), Value::Path("a"));
    EXPECT_EQ(ok(eval(R"(w / ".")", s)), Value::Path("lib/src"));
    // Several parts, and left to right: p / "a" / "b" is p / "a/b".
    EXPECT_EQ(ok(eval(R"(d / "a" / "b")", s)), ok(eval(R"(d / "a/b")", s)));
    EXPECT_EQ(ok(eval(R"(d / "a/b")", s)), Value::Generated("blake3_src@linux-amd64-gcc/http.get#0", "tree/a/b"));
    EXPECT_EQ(ok(eval(R"(w / "a" / "b")", s)), Value::Path("lib/src/a/b"));
    // Below a file output, as below any path: nothing is checked.
    EXPECT_EQ(ok(eval(R"(f / "x")", s)), Value::Generated("blake3_src@linux-amd64-gcc/http.get#0", "file/b.tar/x"));
    // An interpolated string is a string.
    s.Set("sub", Value::String("include"));
    EXPECT_EQ(ok(eval(R"(w / "${sub}/eigen3")", s)), Value::Path("lib/src/include/eigen3"));
    // Members of the result.
    EXPECT_EQ(ok(eval(R"((w / "a/b.cpp").stem)", s)), Value::String("b"));
    EXPECT_EQ(ok(eval(R"([w / "a"] + [w / "b"])", s)).String(), "[path:lib/src/a, path:lib/src/b]");
}

// The dir of a path a job produces is the directory that holds it in
// that job's output, still produced by that job; of a file at the top of
// the output, the whole output (DSL-002 rule 6, S10). Its other members
// are strings, as of a workspace path.
TEST(DSL002, S10_TheDirOfAFileAJobProducesIsADirectoryOfThatJobsOutput) {
    const std::string job = "api@linux-amd64-gcc/gen.proto#0";
    Scope s;
    s.Set("p", Value::Generated(job, "gen/api.proto"));
    s.Set("top", Value::Generated(job, "api.proto"));
    s.Set("d", Value::Generated(job, "tree/"));
    EXPECT_EQ(ok(eval("p.dir", s)), Value::Generated(job, "gen"));
    EXPECT_EQ(ok(eval("p.dir.dir", s)), Value::Generated(job, ""));
    EXPECT_EQ(ok(eval("top.dir", s)), Value::Generated(job, ""));
    EXPECT_EQ(ok(eval("p.name", s)), Value::String("api.proto"));
    EXPECT_EQ(ok(eval("p.stem", s)), Value::String("api"));
    EXPECT_EQ(ok(eval("p.ext", s)), Value::String(".proto"));
    // As a path param takes it, and in the default of import_paths.
    EXPECT_EQ(ok(eval("p.dir", s, ValueType::Of(ValueType::Kind::path))), Value::Generated(job, "gen"));
    EXPECT_EQ(ok(eval("unique([for x in [p, top, p]: x.dir])", s)), Value::List({Value::Generated(job, "gen"), Value::Generated(job, "")}));
    // Below it, still that job's output.
    EXPECT_EQ(ok(eval(R"(p.dir / "x.proto")", s)), Value::Generated(job, "gen/x.proto"));
    EXPECT_EQ(ok(eval(R"(top.dir / "x.proto")", s)), Value::Generated(job, "x.proto"));
    // A directory output is named by its own name, and its dir holds it.
    EXPECT_EQ(ok(eval("d.name", s)), Value::String("tree"));
    EXPECT_EQ(ok(eval("d.dir", s)), Value::Generated(job, ""));
    EXPECT_EQ(ok(eval(R"((d / "c/x.h").dir)", s)), Value::Generated(job, "tree/c"));
    // A workspace path's dir stays a workspace path.
    s.Set("w", Value::Path("lib/src/a.cpp"));
    EXPECT_EQ(ok(eval("w.dir", s)), Value::Path("lib/src"));
}

// A trailing / of a path, as a directory a job produces is named, is
// ignored by name, stem, ext and dir; the dir of a directory at the top of
// the job's output is that output (DSL-002 rule 6, S11).
TEST(DSL002, S11_ATrailingSlashIsIgnoredByThePathMembers) {
    const std::string job = "gen@linux-amd64-gcc/gen.tree#0";
    Scope s;
    s.Set("tree", Value::Generated(job, "tree/"));
    s.Set("pkg", Value::Generated(job, "out/pkg.d/"));
    EXPECT_EQ(ok(eval("tree.name", s)), Value::String("tree"));
    EXPECT_EQ(ok(eval("tree.stem", s)), Value::String("tree"));
    EXPECT_EQ(ok(eval("tree.ext", s)), Value::String(""));
    EXPECT_EQ(ok(eval("tree.dir", s)), Value::Generated(job, ""));
    EXPECT_EQ(ok(eval("pkg.name", s)), Value::String("pkg.d"));
    EXPECT_EQ(ok(eval("pkg.stem", s)), Value::String("pkg"));
    EXPECT_EQ(ok(eval("pkg.ext", s)), Value::String(".d"));
    EXPECT_EQ(ok(eval("pkg.dir", s)), Value::Generated(job, "out"));
    EXPECT_EQ(ok(eval("pkg.dir.dir", s)), Value::Generated(job, ""));
}

TEST(DSL002, SlashChecksItsRightSideAtTheOperator) {
    Scope s = downloadScope();
    for (const char* bad : {R"(w / "/etc")", R"(w / "")", R"(w / "a//b")", R"(w / "a/")", R"(w / "a/../b")", R"(w / "..")", R"(w / "\\x")",
                            R"(w / "C:/x")"}) {
        auto e = err(eval(bad, s, std::nullopt, "lib/jolt.build", 3));
        EXPECT_EQ(e.pos.line, 3) << bad;
        EXPECT_EQ(e.pos.col, 9) << bad << ": " << e.message;
    }
    EXPECT_NE(err(eval(R"(w / "/etc")", s)).message.find("absolute"), std::string::npos);
    EXPECT_NE(err(eval(R"(w / "")", s)).message.find("empty"), std::string::npos);
    EXPECT_NE(err(eval(R"(w / "a//b")", s)).message.find("empty part"), std::string::npos);
    EXPECT_NE(err(eval(R"(w / "a/../b")", s)).message.find("\"..\""), std::string::npos);
    // The right side is a string: not an int, a list or a path.
    EXPECT_NE(err(eval("w / 1", s)).message.find("expected string, found int"), std::string::npos);
    EXPECT_NE(err(eval(R"(w / ["a"])", s)).message.find("expected string, found list<string>"), std::string::npos);
    EXPECT_NE(err(eval("w / w", s)).message.find("expected string, found path"), std::string::npos);
    // The left side is a path, not a string.
    auto e = err(eval(R"("lib" / "a")", s));
    EXPECT_EQ(e.pos.col, 13);
    EXPECT_NE(e.message.find("needs a path on its left, found string"), std::string::npos) << e.message;
    // A placeholder isn't a relative path.
    s.Set("out", Value::Placeholder("out"));
    EXPECT_NE(err(eval(R"(w / "${out}")", s)).message.find("placeholders"), std::string::npos);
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

namespace {

std::variant<Value, EvalError> evalIn(const std::string& text, const Config& c, std::set<std::string>& reads) {
    Parsed p = parseExpr(text);
    if (!p.expr) return EvalError{"lib/jolt.build", {}, "parse failed"};
    EvalContext ctx("lib/jolt.build");
    ctx.config = &c;
    ctx.config_reads = &reads;
    return Evaluate(*p.expr, Scope(), ctx);
}

Config boardConfig() {
    Config c;
    c.name = "c";
    c.attrs["os"] = Value::String("linux");
    c.attrs["arch"] = Value::String("amd64");
    c.attrs["toolchain"] = Value::String("gcc");
    c.attrs["board.revision"] = Value::String("16");
    c.attrs["board"] = Value::String("stm32f4");
    return c;
}

}  // namespace

TEST(DSL006, EveryAttributeReadIsRecorded) {
    Config c = boardConfig();
    std::set<std::string> reads;
    EXPECT_EQ(ok(evalIn(R"("BOARD_${config.board}")", c, reads)).Plain(), "BOARD_stm32f4");
    EXPECT_EQ(ok(evalIn("config.board.revision", c, reads)).Plain(), "16");
    EXPECT_EQ(reads, (std::set<std::string>{"board", "board.revision"}));
}

TEST(DSL006, AnAttributeNotReadIsNotRecorded) {
    Config c = boardConfig();
    std::set<std::string> reads;
    ok(evalIn("config.os == \"linux\" ? 1 : 2", c, reads));
    EXPECT_EQ(reads, (std::set<std::string>{"os"}));
}

TEST(DSL014, SizeLiteralsAreBinary) {
    EXPECT_EQ(ok(eval("512 B")), Value::Size(512));
    EXPECT_EQ(ok(eval("1 KiB")), Value::Size(1024));
    EXPECT_EQ(ok(eval("512 MiB")), Value::Size(512LL << 20));
    EXPECT_EQ(ok(eval("12 GiB")), Value::Size(12LL << 30));
    EXPECT_EQ(ok(eval("2 TiB")), Value::Size(2LL << 40));
    for (const char* d : {"1 KB", "1 MB", "12 GB", "1 TB"}) EXPECT_NE(err(eval(d)).message.find(": use "), std::string::npos) << d;
    EXPECT_NE(err(eval("1 MB")).message.find("1 MB: use 1 MiB"), std::string::npos);
}

TEST(DSL014, DurationLiterals) {
    EXPECT_EQ(ok(eval("90 s")), Value::Duration(90));
    EXPECT_EQ(ok(eval("30 min")), Value::Duration(1800));
    EXPECT_EQ(ok(eval("2 h")), Value::Duration(7200));
    EXPECT_NE(err(eval("30 m")).message.find("30 m: use 30 min"), std::string::npos);
}

// ---- DSL-008: a dotted param name is read as one name

TEST(DSL008, ADottedNameIsReadAsOneName) {
    Scope s;
    s.Set("cxx.std", Value::String("c++26"));
    s.Set("cxx.sources", Value::List({Value::Path("lib/a.cpp")}));
    EXPECT_EQ(ok(eval("cxx.std", s)).Plain(), "c++26");
    EXPECT_EQ(ok(eval("cxx.sources[0].stem", s)).Plain(), "a");
    EXPECT_EQ(ok(eval("\"-std=${cxx.std}\"", s)).Plain(), "-std=c++26");
    auto e = err(eval("cxx.stdd", s));
    EXPECT_NE(e.message.find("unknown name \"cxx.stdd\""), std::string::npos) << e.message;
}

// ---- Values are immutable (DSL-002, DSL-003)

// Operations make new values: + leaves its operands as they were, also the
// names they were read from, and reading a list or a map, a member or an
// index, gives the same items.
TEST(DSL003, OperationsLeaveTheirOperandsUnchanged) {
    Scope s;
    Value xs = Value::List({Value::String("a"), Value::String("b")});
    s.Set("xs", xs);
    s.Set("m", Value::Map({{"files", xs}}));
    s.Set("empty", Value::List({}));
    Value joined = ok(eval("xs + [\"c\"]", s));
    EXPECT_EQ(joined, Value::List({Value::String("a"), Value::String("b"), Value::String("c")}));
    EXPECT_EQ(*s.Find("xs"), xs);
    EXPECT_EQ(s.Find("xs")->items.size(), 2u);
    Value twice = ok(eval("xs + xs", s));
    EXPECT_EQ(twice.items.size(), 4u);
    EXPECT_EQ(s.Find("xs")->items.size(), 2u);
    // [] + xs is xs, sharing its items; so are m.files and m["files"].
    Value same = ok(eval("empty + xs", s));
    EXPECT_TRUE(same.items.SharesWith(s.Find("xs")->items));
    EXPECT_TRUE(ok(eval("m.files", s)).items.SharesWith(s.Find("xs")->items));
    EXPECT_TRUE(ok(eval("m[\"files\"]", s)).items.SharesWith(s.Find("xs")->items));
    EXPECT_EQ(s.Find("m")->entries[0].second.items.size(), 2u);
}

// A list that already has the expected type is kept as it is; one that is
// converted, as strings to paths, is a new list, and the original is
// unchanged (DSL-002).
TEST(DSL002, ConvertingAListLeavesTheOriginal) {
    Scope s;
    Value ps = Value::List({Value::Path("lib/a.h")});
    Value strs = Value::List({Value::String("b.h")});
    s.Set("ps", ps);
    s.Set("strs", strs);
    auto paths = ValueType::ListOf(ValueType::Of(ValueType::Kind::path));
    Value kept = ok(eval("ps", s, paths));
    EXPECT_TRUE(kept.items.SharesWith(s.Find("ps")->items));
    Value converted = ok(eval("strs", s, paths));
    EXPECT_EQ(converted, Value::List({Value::Path("lib/b.h")}));
    EXPECT_EQ(*s.Find("strs"), strs);
    EXPECT_EQ(s.Find("strs")->items[0].kind, Value::Kind::string);
    // A mismatch is reported as before.
    auto e = err(eval("[true]", s, paths));
    EXPECT_NE(e.message.find("expected list<path>, found list<bool>"), std::string::npos) << e.message;
}

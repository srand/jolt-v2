// Tests of the calls of check functions in the evaluator (DSL-044 rules 1
// to 3 and 7, CXX-019 rules 1, 2 and 10): what a call gives the checker,
// the errors of a call, and the calls whose arguments are all literals.
// What performs a check is given by the test: the scenarios with a real
// toolchain are in tests/acceptance/checks_test.cpp.
#include "dsl/eval.hpp"
#include "files/paths.hpp"

#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <memory>
#include <string>
#include <vector>

using namespace jolt::dsl;
namespace gos = gopp::os;

namespace {

struct Parsed {
    std::shared_ptr<File> file;
    const Expr* expr = nullptr;
};

// Parses text as the value of x on line 2 of a task in lib/jolt.build.
Parsed parseExpr(const std::string& text) {
    auto r = Parse(SourceFile{"lib/jolt.build", "task t {\n  x = " + text + "\n}\n", KindOf("lib/jolt.build")});
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    auto f = std::make_shared<File>(std::move(*r.file));
    return Parsed{f, f->stmts[0].body->stmts[0].value.get()};
}

// A checker that records its calls and answers with answer.
struct Recorder {
    std::vector<CheckCall> calls;
    Value answer = Value::Bool(true);
    std::shared_ptr<const Checker> checker() {
        return std::make_shared<const Checker>([this](const CheckCall& c) -> std::variant<Value, std::string> {
            calls.push_back(c);
            return answer;
        });
    }
};

std::variant<Value, EvalError> eval(const std::string& text, Recorder* rec, const Scope& scope = Scope(), const std::string& workspace = {}) {
    Parsed p = parseExpr(text);
    if (!p.expr) return EvalError{"lib/jolt.build", {}, "parse failed"};
    EvalContext ctx{"lib/jolt.build", workspace, nullptr};
    if (rec) ctx.checks = rec->checker();
    return Evaluate(*p.expr, scope, ctx);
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

bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

using V = std::vector<std::string>;

}  // namespace

// DSL-044 rule 1, CXX-019 rule 1: cc.<name> compiles as C, cxx.<name> as
// C++; the result is an ordinary value.
TEST(DSL044, ACallGivesTheCheckerTheFunctionTheLanguageAndTheArguments) {
    Recorder rec;
    Value v = ok(eval(R"(cc.has_header("sys/epoll.h"))", &rec));
    EXPECT_EQ(v.String(), "true");
    ASSERT_EQ(rec.calls.size(), 1u);
    EXPECT_EQ(rec.calls[0].language, "c");
    EXPECT_EQ(rec.calls[0].function, "has_header");
    EXPECT_EQ(rec.calls[0].args, V{"sys/epoll.h"});
    EXPECT_EQ(rec.calls[0].std, "c17");
    EXPECT_EQ(rec.calls[0].file, "lib/jolt.build");
    EXPECT_EQ(rec.calls[0].pos.line, 2);
    EXPECT_EQ(rec.calls[0].Shown(), R"(cc.has_header("sys/epoll.h"))");
    rec.calls.clear();
    ok(eval(R"(cxx.has_header("atomic"))", &rec));
    ASSERT_EQ(rec.calls.size(), 1u);
    EXPECT_EQ(rec.calls[0].language, "cxx");
    EXPECT_EQ(rec.calls[0].std, "c++20");
    EXPECT_EQ(rec.calls[0].Shown(), R"(cxx.has_header("atomic"))");
}

// Rule 1: the result is compared, decides ? : and is inserted into a
// string, like any value.
TEST(DSL044, AResultIsAnOrdinaryValue) {
    Recorder yes;
    EXPECT_EQ(ok(eval(R"(cc.has_header("sys/epoll.h") ? ["epoll.c"] : ["poll.c"])", &yes)).String(), R"(["epoll.c"])");
    Recorder no;
    no.answer = Value::Bool(false);
    EXPECT_EQ(ok(eval(R"(cc.has_header("sys/epoll.h") ? ["epoll.c"] : ["poll.c"])", &no)).String(), R"(["poll.c"])");
    Recorder size;
    size.answer = Value::Int(8);
    EXPECT_EQ(ok(eval(R"(cc.sizeof("long") == 8)", &size)).String(), "true");
    EXPECT_EQ(ok(eval(R"("SIZEOF_LONG=${cc.sizeof("long")}")", &size)).Plain(), "SIZEOF_LONG=8");
    Recorder order;
    order.answer = Value::String("little");
    EXPECT_EQ(ok(eval(R"(cc.endian() == "little")", &order)).String(), "true");
}

// CXX-019 rule 2: the named arguments.
TEST(CXX019, TheNamedArgumentsReachTheCheck) {
    Recorder rec;
    ok(eval(R"(cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"], prefix = "#define _GNU_SOURCE", defines = ["A=1"], flags = ["-pthread"], std = "c11", requires = [syslib.z]))",
            &rec));
    ASSERT_EQ(rec.calls.size(), 1u);
    const CheckCall& c = rec.calls[0];
    EXPECT_EQ(c.args, (V{"struct stat", "st_mtim"}));
    EXPECT_EQ(c.includes, V{"sys/stat.h"});
    EXPECT_EQ(c.prefix, "#define _GNU_SOURCE");
    EXPECT_EQ(c.defines, V{"A=1"});
    EXPECT_EQ(c.flags, V{"-pthread"});
    EXPECT_EQ(c.std, "c11");
    EXPECT_EQ(c.syslibs, V{"z"});
    EXPECT_TRUE(has(c.Shown(), R"(cc.has_member("struct stat", "st_mtim", includes = ["sys/stat.h"])")) << c.Shown();
    rec.calls.clear();
    ok(eval(R"(cc.has_function("deflate", ldflags = ["-static"], requires = [syslib.z]))", &rec));
    ASSERT_EQ(rec.calls.size(), 1u);
    EXPECT_EQ(rec.calls[0].ldflags, V{"-static"});
}

// CXX-019 S13: a named argument the function doesn't have.
TEST(CXX019, S13_ANamedArgumentTheFunctionDoesntHaveIsAnEvaluationError) {
    Recorder rec;
    auto e = err(eval(R"(cc.has_header("unistd.h", ldflags = ["-static"]))", &rec));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_TRUE(has(e.message, "ldflags")) << e.message;
    EXPECT_TRUE(has(e.message, "cc.has_header doesn't link")) << e.message;
    EXPECT_TRUE(rec.calls.empty());
    auto unknown = err(eval(R"(cc.has_header("unistd.h", libs = ["m"]))", &rec));
    EXPECT_TRUE(has(unknown.message, "has no argument \"libs\"")) << unknown.message;
}

// CXX-019 rule 2: a value of the wrong type, an std the param doesn't
// allow, and an entry of requires that is no system library.
TEST(CXX019, ArgumentsOfTheWrongKindAreEvaluationErrors) {
    Recorder rec;
    EXPECT_TRUE(has(err(eval(R"(cc.has_header("unistd.h", includes = "stdio.h"))", &rec)).message, "includes")) << "includes";
    EXPECT_TRUE(has(err(eval(R"(cc.has_header("unistd.h", std = "c++20"))", &rec)).message, "c17")) << "std";
    EXPECT_TRUE(has(err(eval(R"(cc.has_header("unistd.h", requires = [zlib]))", &rec)).message, "syslib.<name>")) << "requires";
    EXPECT_TRUE(has(err(eval(R"(cc.has_header(1))", &rec)).message, "cc.has_header")) << "int";
    EXPECT_TRUE(has(err(eval(R"(cc.has_header())", &rec)).message, "takes 1 argument")) << "none";
    EXPECT_TRUE(has(err(eval(R"(cc.sizeof("long", "int"))", &rec)).message, "takes 1 argument")) << "two";
    EXPECT_TRUE(rec.calls.empty());
}

// A function that isn't one of the check functions names those there are.
TEST(CXX019, AnUnknownCheckFunctionNamesTheFunctions) {
    Recorder rec;
    auto e = err(eval(R"(cc.has_headers("unistd.h"))", &rec));
    EXPECT_TRUE(has(e.message, "has_headers")) << e.message;
    EXPECT_TRUE(has(e.message, "has_header,")) << e.message;
    EXPECT_TRUE(has(e.message, "has_library")) << e.message;
}

// DSL-044 rule 2 (S06): where no task instance is evaluated, a call is an
// error that says what a check needs.
TEST(DSL044, S06_ACheckOutsideATaskInstanceIsAnEvaluationError) {
    auto e = err(eval(R"(cc.has_header("sys/epoll.h"))", nullptr));
    EXPECT_EQ(e.path, "lib/jolt.build");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_TRUE(has(e.message, "cc.has_header")) << e.message;
    EXPECT_TRUE(has(e.message, "needs the configuration of a task instance")) << e.message;
}

// DSL-044 rule 3: a string that holds a placeholder is no argument.
TEST(DSL044, AnArgumentWithAPlaceholderIsAnEvaluationError) {
    Recorder rec;
    Scope scope;
    scope.Set("dir", Value::Placeholder("out"));
    auto e = err(eval(R"(cc.has_header("${dir}/x.h"))", &rec, scope));
    EXPECT_TRUE(has(e.message, "placeholder")) << e.message;
    EXPECT_TRUE(rec.calls.empty());
}

// CXX-019 rule 1: cc is the check functions' name, so a param, a let or a
// result symbol of that name in the task is an error.
TEST(CXX019, ANameCcBesideACheckIsAnEvaluationError) {
    Recorder rec;
    Scope scope;
    scope.Set("cc", Value::String("gcc"));
    auto e = err(eval(R"(cc.has_header("unistd.h"))", &rec, scope));
    EXPECT_TRUE(has(e.message, "cc is also a name here")) << e.message;
    EXPECT_TRUE(rec.calls.empty());
}

// CXX-019 rule 10: a source given as a path is a workspace file, whose
// text the check compiles; one that names no file is an error.
TEST(CXX019, ASourceGivenAsAPathIsAWorkspaceFilesText) {
    const std::string root = jolt::paths::Join(gos::TempDir(), "jolt-check-call-" + std::to_string(gos::Getpid())).str();
    (void)gos::RemoveAll(root);
    (void)gos::MkdirAll(root + "/lib", 0777);
    (void)gos::WriteFile(root + "/lib/atomic.cpp", "int main() { return 0; }\n", 0666);
    Recorder rec;
    Scope scope;
    scope.Set("src", Value::Path("lib/atomic.cpp"));
    scope.Set("missing", Value::Path("lib/none.cpp"));
    ok(eval("cxx.links(src)", &rec, scope, root));
    ASSERT_EQ(rec.calls.size(), 1u);
    EXPECT_EQ(rec.calls[0].source_path, "lib/atomic.cpp");
    EXPECT_EQ(rec.calls[0].args, V{"int main() { return 0; }\n"});
    auto e = err(eval("cxx.links(missing)", &rec, scope, root));
    EXPECT_TRUE(has(e.message, "lib/none.cpp")) << e.message;
    // A string is the source's text.
    rec.calls.clear();
    ok(eval(R"(cxx.compiles("int main() { return no_such_name; }"))", &rec));
    ASSERT_EQ(rec.calls.size(), 1u);
    EXPECT_TRUE(rec.calls[0].source_path.empty());
    EXPECT_EQ(rec.calls[0].args, V{"int main() { return no_such_name; }"});
    (void)gos::RemoveAll(root);
}

// DSL-044 rule 7: the calls whose arguments are all literals are known
// before the evaluation, those of a branch it doesn't take included; a
// call with another argument is left for the evaluation.
TEST(DSL044, TheLiteralCallsOfABodyAreFoundWithoutEvaluatingIt) {
    auto r = Parse(SourceFile{"lib/jolt.build", R"(task t {
  let epoll = cc.has_header("sys/epoll.h")
  cxx.sources = ["net.c"] + (epoll ? ["epoll.c"] : (cc.has_header("sys/event.h") ? ["kqueue.c"] : ["poll.c"]))
  cxx.defines = cc.has_function(name) ? ["HAVE_IT=1"] : []
  switch os {
    case "linux" {
      cxx.flags = cc.has_argument("-fno-plt") ? ["-fno-plt"] : []
    }
  }
}
)",
                              KindOf("lib/jolt.build")});
    ASSERT_FALSE(r.error) << r.error->String();
    EvalContext ctx{"lib/jolt.build", {}, nullptr};
    std::vector<CheckCall> calls;
    LiteralChecks(r.file->stmts[0].body->stmts, ctx, calls);
    std::vector<std::string> shown;
    for (const auto& c : calls) shown.push_back(c.Shown());
    EXPECT_EQ(shown, (V{R"(cc.has_header("sys/epoll.h"))", R"(cc.has_header("sys/event.h"))", R"(cc.has_argument("-fno-plt"))"}));
}

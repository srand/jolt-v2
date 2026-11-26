// Tests of the recipe parser (DSL-001). Scenario tests are named after the
// scenario IDs.
#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace jolt::dsl;

namespace {

ParseResult parse(std::string path, std::string text) {
    return Parse(SourceFile{path, std::move(text), KindOf(path)});
}

// Parses text that must have no syntax error and returns its dump.
std::string dump(std::string path, std::string text) {
    auto r = parse(path, std::move(text));
    if (r.error) {
        ADD_FAILURE() << r.error->String();
        return {};
    }
    return Dump(*r.file);
}

SyntaxError error(std::string path, std::string text) {
    auto r = parse(path, std::move(text));
    if (!r.error) {
        ADD_FAILURE() << "expected a syntax error in:\n" << text;
        return {};
    }
    return *r.error;
}

}  // namespace

// ---- scenarios

TEST(DSL001, S01_WellFormedRecipeParses) {
    EXPECT_EQ(dump("app/jolt.build", R"(# The application
task app {
  sources = ["main.cpp"]
  defines = { LEVEL = "2" }
}
)"),
              R"((task app (= sources (list "main.cpp")) (= defines (map (LEVEL "2")))))");
}

TEST(DSL001, S02_SyntaxErrorNamesFileLineColumn) {
    auto e = error("app/jolt.build", "task app {\n  # sources\n  sources = [\"main.cpp\"\n  defines = []\n}\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_EQ(e.pos.col, 24);  // just after "main.cpp"
    EXPECT_NE(e.message.find("\"]\""), std::string::npos) << e.message;
    EXPECT_EQ(e.String().rfind("app/jolt.build:3:24: ", 0), 0u) << e.String();
}

TEST(DSL001, S04_RuleMayNotBeDefinedInRecipe) {
    auto e = error("app/jolt.build", "task app {\n}\n\n\n\n\nrule mine { }\n");
    EXPECT_EQ(e.path, "app/jolt.build");
    EXPECT_EQ(e.pos.line, 7);
    EXPECT_NE(e.message.find(".rules file"), std::string::npos) << e.message;
}

TEST(DSL001, S05_TwoStatementsOnOneLineAreAnError) {
    auto e = error("app/jolt.build", "task app {\n  sources = [\"main.cpp\"]  defines = [\"X\"]\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 27);  // "defines"
    EXPECT_NE(e.message.find("its own line"), std::string::npos) << e.message;
}

// ---- rules of DSL-001 that the scenarios don't pin down

TEST(DSL001, OneStatementBlockMayBeOnOneLine) {
    EXPECT_EQ(dump("jolt.workspace", "workspace {\n  cache { url = \"https://c:9090\" }\n}\n"),
              R"((workspace (cache (= url "https://c:9090"))))");
}

TEST(DSL001, OneLineBlockWithTwoStatementsIsAnError) {
    auto e = error("jolt.workspace", "config c { os = \"linux\"\n  arch = \"amd64\"\n}\n");
    EXPECT_EQ(e.pos.line, 1);
    EXPECT_EQ(e.pos.col, 12);
    EXPECT_NE(e.message.find("its own line"), std::string::npos);
}

TEST(DSL001, ClassBlocksBelongInClassesFiles) {
    auto e = error("app/jolt.build", "class lib {\n}\n");
    EXPECT_NE(e.message.find(".classes file"), std::string::npos) << e.message;
}

TEST(DSL001, OtherTopLevelStatementsAreRefusedInRecipes) {
    auto e = error("app/jolt.build", "x = 1\n");
    EXPECT_NE(e.message.find("only task and component blocks"), std::string::npos) << e.message;
}

TEST(DSL001, RulesMayBeDefinedInRulesFiles) {
    EXPECT_EQ(dump("build/rules/x.rules", "rule mine {\n}\n"), "(rule mine)");
}

TEST(DSL001, CommentsRunToTheEndOfTheLine) {
    EXPECT_EQ(dump("a/jolt.build", "# x\ntask a { # y\n  # z\n  s = 1 # w\n}\n# end\n"), "(task a (= s 1))");
}

TEST(DSL001, StringsInterpolateExpressions) {
    auto r = parse("a.rules", "rule r {\n  outputs = [\"${p.stem}.pb.cc\"]\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    const Expr& s = *r.file->stmts[0].body->stmts[0].value->args[0];
    ASSERT_EQ(s.parts.size(), 2u);
    ASSERT_TRUE(s.parts[0].expr);
    EXPECT_EQ(Dump(*s.parts[0].expr), "(. p stem)");
    EXPECT_EQ(s.parts[1].text, ".pb.cc");
}

TEST(DSL001, ErrorsInsideInterpolationHaveTheirPositionInTheFile) {
    auto e = error("a.rules", "rule r {\n  x = \"ab${p +}\"\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_EQ(e.pos.col, 15);  // the "}" after "+"
}

TEST(DSL001, UnknownEscapeIsAnError) {
    auto e = error("a.rules", "rule r {\n  x = \"a\\qb\"\n}\n");
    EXPECT_EQ(e.pos.col, 9);
    EXPECT_NE(e.message.find("unknown escape"), std::string::npos);
}

TEST(DSL001, ListsAndMaps) {
    EXPECT_EQ(dump("a/jolt.build", "task a {\n  x = [1, 2,]\n  y = {}\n  z = { a = 1, \"b c\" = 2 }\n}\n"),
              R"((task a (= x (list 1 2)) (= y (map)) (= z (map (a 1) ("b c" 2)))))");
}

TEST(DSL001, MissingBraceAfterKeywordSaysWhatWasExpected) {
    auto e = error("a/jolt.build", "task a {\n  sources [\"a.cpp\"]\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("\"=\""), std::string::npos) << e.message;
}

TEST(DSL001, UnclosedBlockIsReportedAtTheEnd) {
    auto e = error("a/jolt.build", "task a {\n  x = 1\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("\"}\""), std::string::npos) << e.message;
}

TEST(DSL001, Expressions) {
    EXPECT_EQ(dump("a/jolt.build", R"(task lib {
  param backend: string in ["epoll", "iocp"] = config.os == "windows" ? "iocp" : "epoll"
  param defines: list<string> per_file
  param m: map<string, int> = {}
  x = !debug && a || "b" in xs
  y = [for s in sources if s.ext == ".cpp": s.stem]
  z = glob("src/*.cpp") + ["x.cpp"]
  w = (a)
}
)"),
              "(task lib"
              " (param backend string in (list \"epoll\" \"iocp\") = (? (== (. config os) \"windows\") \"iocp\" \"epoll\"))"
              " (param defines list<string> per_file)"
              " (param m map<string, int> = (map))"
              " (= x (|| (&& (! debug) a) (in \"b\" xs)))"
              " (= y (for s sources (== (. s ext) \".cpp\") (. s stem)))"
              " (= z (+ (call glob \"src/*.cpp\") (list \"x.cpp\")))"
              " (= w (paren a)))");
}

TEST(DSL001, DependencyForms) {
    EXPECT_EQ(dump("a/jolt.build", R"(task app {
  requires = [lib { debug = true }, firmware [config = cortex-m4-gcc], private zlib]
}
)"),
              "(task app (= requires (list (bind lib (debug true)) (attrs firmware (config cortex-m4-gcc)) (private zlib))))");
}

TEST(DSL001, Quantities) {
    EXPECT_EQ(dump("a.rules", "rule r {\n  job {\n    resources {\n      memory = 12 GiB\n      timeout = 30 min\n      cpus = 8\n    }\n  }\n}\n"),
              "(rule r (job (resources (= memory (qty 12 GiB)) (= timeout (qty 30 min)) (= cpus 8))))");
}

TEST(DSL001, NamePatternsAsTaskNames) {
    auto r = parse("x.classes", "class c {\n  task ${name}.valgrind {\n  }\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    EXPECT_EQ(Dump(*r.file), "(class c (task (. ${name} valgrind)))");
    const Expr& label = *r.file->stmts[0].body->stmts[0].label;
    ASSERT_EQ(label.args[0]->parts.size(), 1u);
    EXPECT_EQ(Dump(*label.args[0]->parts[0].expr), "name");
}

TEST(DSL001, CommentsAndBlankLinesAreKept) {
    auto r = parse("a/jolt.build", "# head\ntask a {\n  x = 1 # one\n\n  # two\n  y = [\n    1, # first\n    2,\n  ]\n}\n");
    ASSERT_FALSE(r.error) << r.error->String();
    const Stmt& t = r.file->stmts[0];
    ASSERT_EQ(t.trivia.comments.size(), 1u);
    EXPECT_EQ(t.trivia.comments[0].text, " head");
    const auto& body = t.body->stmts;
    ASSERT_EQ(body.size(), 2u);
    ASSERT_TRUE(body[0].trivia.trailing);
    EXPECT_EQ(body[0].trivia.trailing->text, " one");
    EXPECT_TRUE(body[1].trivia.blank_before);
    ASSERT_EQ(body[1].trivia.comments.size(), 1u);
    const Expr& list = *body[1].value;
    EXPECT_TRUE(list.multiline);
    ASSERT_EQ(list.item_trivia.size(), 2u);
    ASSERT_TRUE(list.item_trivia[0].trailing);
    EXPECT_EQ(list.item_trivia[0].trailing->text, " first");
    EXPECT_TRUE(r.file->stray.empty());
}

// ---- every recipe snippet of the approved requirements parses

TEST(DSL001, RequirementSnippetsParse) {
    struct Snippet {
        const char* path;
        const char* text;
    };
    const Snippet snippets[] = {
        {"jolt.workspace", R"(workspace { default_config = linux-amd64-gcc }
config linux-amd64-gcc {
  os                = "linux"
  arch              = "amd64"
  toolchain         = "gcc"
  toolchain.version = "14"
}
config cortex-m4-gcc {
  os        = "none"
  arch      = "armv7em"
  toolchain = "gcc"
  board     = "stm32f4"
  exec {
    os   = "linux"
    arch = "amd64"
  }
}
)"},
        {"jolt.workspace", R"(workspace {
  default_config = linux-amd64-gcc
  exclude        = ["third_party"]
  rules          = "build/rules"
  cache { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
)"},
        {"build/rules/protobuf.rules", R"(rule protobuf {
  param protos: list<path>
  tool protoc = task protoc [config = exec]
  for each p in protos {
    job {
      inputs  = [p]
      outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
      run     = ["${protoc}", "--cpp_out=${out}", p]
    }
  }
  provides sources += outputs(".pb.cc")
  provides headers += outputs(".pb.h")
}
)"},
        {"net/jolt.build", R"(component net {
  use class.cxx_component
  use class.clang_tidy { defines += ["TIDY"] }
  sources = glob("src/*.cpp")
  defines = ["NET_STATIC"]
}
)"},
        {"net/jolt.build", R"(task net {
  use rule.cxx.library
  sources = glob("src/**/*.cpp")
  defines = ["NET_STATIC"]

  file "src/fast_path.cpp" {
    defines  += ["NET_FAST"]
    cxxflags += ["-O3"]
  }
  file "src/legacy/*.cpp" { defines += ["LEGACY_API"] }
}
)"},
        {"nng/jolt.build", R"(task nng {
  param tls: bool = false
  use rule.cmake
  switch tls {
    case true {
      requires += [mbedtls]
      options  += ["NNG_ENABLE_TLS=ON"]
    }
    case false { options += ["NNG_ENABLE_TLS=OFF"] }
  }
  switch config.os {
    case "windows" { libs += ["ws2_32"] }
    case "linux", "macos" { libs += ["pthread"] }
  }
}
)"},
        {"build/rules/lto.rules", R"(rule lto_link {
  param objects: list<path>
  job {
    inputs  = objects
    outputs = ["app"]
    resources {
      cpus   = 8
      memory = 12 GiB
    }
    run = ["g++", "-flto=${cpus}", "-o", "${out}/app"] + objects
  }
}
)"},
        {"app/jolt.build", R"(task app {
  use rule.cxx.executable
  resources { memory = 1 GiB }
  resources cxx.link {
    memory = 16 GiB
    cpus   = 4
  }
}
)"},
        {"build/rules/hosts.rules", R"(host python3 {
  switch config.os {
    case "linux" { dirs = ["/usr/lib/python3.12"] }
    case "macos" { dirs = ["/opt/homebrew/lib/python3.12"] }
  }
}
rule codegen {
  param script: path
  use host.python3
  job {
    inputs  = [script]
    outputs = ["gen.h"]
    run     = ["${host.python3}", script, "${out}/gen.h"]
  }
}
)"},
        {"sdk/jolt.build", R"(task poky-sdk {
  export toolchain {
    kind    = "gcc"
    cc      = "sdk/bin/aarch64-poky-linux-gcc"
    sysroot = "sdk/sysroots/cortexa53-poky-linux"
  }
  export env {
    PATH                   += ["${root}/sdk/bin"]
    PKG_CONFIG_SYSROOT_DIR  = "${root}/sdk/sysroots/cortexa53-poky-linux"
  }
}
)"},
        {"gen/jolt.build", R"(task gen {
  param n: string = ""
  requires = [gen { n = "${n}x" }]
}
task default { requires = [app] }
)"},
        {"lib/jolt.build", R"(task lib {
  use rule.cxx.library
  sources = glob("src/*.cpp")
  headers = glob("include/**/*.h")
  export headers {
    incpaths = ["include"]
    defines  = ["LIB_API=1"]
  }
}
)"},
    };
    for (const auto& s : snippets) {
        auto r = parse(s.path, s.text);
        EXPECT_FALSE(r.error) << (r.error ? r.error->String() : "") << "\nin:\n" << s.text;
    }
}

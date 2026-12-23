// Tests of the canonical format (DSL-017). Scenario tests are named after
// the scenario IDs.
#include "dsl/format.hpp"

#include "dsl/corpus.hpp"
#include "dsl/parser.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace jolt::dsl;

namespace {

std::string format(std::string path, std::string text) {
    auto r = Format(SourceFile{path, std::move(text), KindOf(path)});
    if (auto* err = std::get_if<SyntaxError>(&r)) {
        ADD_FAILURE() << err->String();
        return {};
    }
    return std::get<std::string>(r);
}

std::string dump(std::string path, std::string text) {
    auto r = Parse(SourceFile{path, std::move(text), KindOf(path)});
    if (r.error) return "error: " + r.error->String();
    return Dump(*r.file);
}

}  // namespace

// ---- scenarios

TEST(DSL017, S01_FmtRewritesIntoCanonicalFormat) {
    EXPECT_EQ(format("app/jolt.build", R"(task   app{
    use    rule.cxx.executable
  requires=[lib]
     cxx.sources = [ "main.cpp" ]
}
)"),
              R"(task app {
  use rule.cxx.executable
  requires    = [lib]
  cxx.sources = ["main.cpp"]
}
)");
}

TEST(DSL017, S02_UnformattedRecipeNamesFirstDifferingLine) {
    std::string text = "task app {\n  use rule.cxx.executable\n  requires=[lib]\n}\n";
    auto err = CheckFormat(SourceFile{"app/jolt.build", text, FileKind::build});
    ASSERT_TRUE(err);
    EXPECT_EQ(err->path, "app/jolt.build");
    EXPECT_EQ(err->pos.line, 3);
    EXPECT_NE(err->message.find("jolt fmt"), std::string::npos) << err->message;
}

TEST(DSL017, S03_BlankLineEndsAlignmentRun) {
    EXPECT_EQ(format("lib/jolt.build", R"(task lib {
  cxx.sources = glob("src/*.cpp")
  cxx.incpaths = ["include"]

  cxx.defines += ["X"]
}
)"),
              R"(task lib {
  cxx.sources  = glob("src/*.cpp")
  cxx.incpaths = ["include"]

  cxx.defines += ["X"]
}
)");
}

TEST(DSL017, S04_AuthorsLineBreaksInListsAreKept) {
    EXPECT_EQ(format("lib/jolt.build", R"(task lib {
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = [
    "a.h",
    "b.h"
  ]
}
)"),
              R"(task lib {
  cxx.sources = ["a.cpp", "b.cpp"]
  cxx.headers = [
    "a.h",
    "b.h",
  ]
}
)");
}

TEST(DSL017, S05_CommentsAndSingleBlankLinesAreKept) {
    EXPECT_EQ(format("lib/jolt.build", R"(# The core library.
task lib {
  # Sources.
  cxx.sources = ["a.cpp"]  # just one for now



  cxx.defines = ["X"]
}
)"),
              R"(# The core library.
task lib {
  # Sources.
  cxx.sources = ["a.cpp"] # just one for now

  cxx.defines = ["X"]
}
)");
}

TEST(DSL017, S06_FormattingTwiceChangesNothing) {
    for (const auto& s : corpus::snippets) {
        std::string once = format(s.path, s.text);
        EXPECT_EQ(format(s.path, once), once) << "in:\n" << s.text;
    }
}

TEST(DSL017, S10_FmtRewritesTheOldKeywordProvidesToProvide) {
    std::string text;
    for (int i = 1; i <= 10; ++i) text += i == 1 ? "rule pb {\n" : "  # line " + std::to_string(i) + "\n";
    std::string want = text + "  provide sources += outputs(\".pb.cc\")\n}\n";
    text += "  provides sources += outputs(\".pb.cc\")\n}\n";
    EXPECT_EQ(format("build/rules/pb.rules", text), want);
}

TEST(DSL017, S11_ARulesFileWithTheOldKeywordProvidesIsntCanonical) {
    std::string text;
    for (int i = 1; i <= 10; ++i) text += i == 1 ? "rule pb {\n" : "  # line " + std::to_string(i) + "\n";
    text += "  provides sources += outputs(\".pb.cc\")\n}\n";
    auto err = CheckFormat(SourceFile{"build/rules/pb.rules", text, FileKind::rules});
    ASSERT_TRUE(err);
    EXPECT_EQ(err->path, "build/rules/pb.rules");
    EXPECT_EQ(err->pos.line, 11);
    EXPECT_NE(err->message.find("jolt fmt"), std::string::npos) << err->message;
}

// ---- rules the scenarios don't pin down

TEST(DSL017, FormattingNeverChangesMeaning) {
    for (const auto& s : corpus::snippets) {
        EXPECT_EQ(dump(s.path, format(s.path, s.text)), dump(s.path, s.text)) << "in:\n" << s.text;
    }
}

TEST(DSL017, CanonicalFileHasNoDifference) {
    std::string text = "task app {\n  requires = [lib]\n}\n";
    EXPECT_FALSE(CheckFormat(SourceFile{"app/jolt.build", text, FileKind::build}));
}

TEST(DSL017, SyntaxErrorsAreReportedNotFormatted) {
    auto err = CheckFormat(SourceFile{"app/jolt.build", "task app {\n  x = [\n}\n", FileKind::build});
    ASSERT_TRUE(err);
    EXPECT_EQ(err->path, "app/jolt.build");
}

TEST(DSL017, OneLineSingleStatementBlocksStayOnOneLine) {
    EXPECT_EQ(format("jolt.workspace", "workspace {\n  cache   {url=\"https://c\"}\n}\n"),
              "workspace {\n  cache { url = \"https://c\" }\n}\n");
}

TEST(DSL017, EmptyBlocksCloseOnTheirOwnLine) {
    EXPECT_EQ(format("x.rules", "rule a { }\nrule b {}\n"), "rule a {\n}\nrule b {\n}\n");
}

TEST(DSL017, NoBlankLinesAfterOpenOrBeforeCloseOrAtStart) {
    EXPECT_EQ(format("a/jolt.build", "\n\ntask a {\n\n  x = 1\n\n}\n\n\n"), "task a {\n  x = 1\n}\n");
}

TEST(DSL017, OperatorsAlignOnTheirEqualsSign) {
    EXPECT_EQ(format("sdk/jolt.build", R"(task sdk {
  export env {
    PATH += ["bin"]
    PKG_CONFIG_SYSROOT_DIR = "x"
  }
}
)"),
              R"(task sdk {
  export env {
    PATH                  += ["bin"]
    PKG_CONFIG_SYSROOT_DIR = "x"
  }
}
)");
}

// Dotted param names (DSL-008) are written as one name, and assignments to
// them align with the others in their run (DSL-017).
TEST(DSL017, DottedParamNamesAreFormatted) {
    EXPECT_EQ(format("x.rules", "rule r {\n  param  cxx.std :string = \"c++20\"\n  provide cxx.sources+=outputs(\".pb.cc\")\n}\n"),
              "rule r {\n  param cxx.std: string = \"c++20\"\n  provide cxx.sources += outputs(\".pb.cc\")\n}\n");
    EXPECT_EQ(format("a/jolt.build", "task a {\n  requires = [b]\n  cxx.sources = [\"a.cpp\"]\n  cxx.flags += [\"-g\"]\n}\n"),
              "task a {\n  requires    = [b]\n  cxx.sources = [\"a.cpp\"]\n  cxx.flags  += [\"-g\"]\n}\n");
}

TEST(DSL017, StatementsAndExpressionsGetSingleSpaces) {
    EXPECT_EQ(format("x.rules", R"(rule  r {
  param   debug:bool=false
  param m :  map<string,int> = {a=1,b=2}
  tool   protoc =  task protoc @ exec
  provide sources+=outputs( ".pb.cc" )
  x = !a&&b||c in [1,2]  ?  12   GiB : 30 min
  y = [ for s in xs if s.ext==".c" : s.stem ]
  for  each p  in  ps {
    job {
    }
  }
  switch   config.os{
    case "linux","macos" { z = lib{debug=true} }
    default { z = private  zlib }
  }
}
)"),
              R"(rule r {
  param debug: bool = false
  param m: map<string, int> = { a = 1, b = 2 }
  tool protoc = task protoc@exec
  provide sources += outputs(".pb.cc")
  x = !a && b || c in [1, 2] ? 12 GiB : 30 min
  y = [for s in xs if s.ext == ".c": s.stem]
  for each p in ps {
    job {
    }
  }
  switch config.os {
    case "linux", "macos" { z = lib { debug = true } }
    default { z = private zlib }
  }
}
)");
}

TEST(DSL017, CommentsBeforeClosingBracesAndInListsAreKept) {
    std::string canonical = R"(task a {
  x = [
    # first
    1, # one

    2,
    # last
  ]
  # at the end
}
# after
)";
    EXPECT_EQ(format("a/jolt.build", canonical), canonical);
}

TEST(DSL017, CommentInsideAStatementIsAnError) {
    auto r = Format(SourceFile{"a/jolt.build", "task a {\n  x = f(1,\n    # here\n    2)\n}\n", FileKind::build});
    ASSERT_TRUE(std::holds_alternative<SyntaxError>(r));
    EXPECT_EQ(std::get<SyntaxError>(r).pos.line, 3);
}

TEST(DSL017, StringsAreKeptExactlyAsWritten) {
    EXPECT_EQ(format("a/jolt.build", "task a {\n  x = \"a\\tb ${ c }\"\n}\n"), "task a {\n  x = \"a\\tb ${ c }\"\n}\n");
}

// The scenarios' recipes must themselves be in canonical format, since the
// build refuses anything else.
TEST(DSL017, RequirementSnippetsAreCanonical) {
    for (const auto& s : corpus::snippets) {
        auto err = CheckFormat(SourceFile{s.path, s.text, KindOf(s.path)});
        EXPECT_FALSE(err) << (err ? err->String() : "") << "\nin:\n" << s.text;
    }
}

TEST(DSL017, IndexesAndMapComprehensions) {
    EXPECT_EQ(format("app/jolt.build", "task app {\n  x = l[ 0 ]\n  y = {for p in l   if p != \"a\" :p=\"bin/${p}\"}\n  z = m[\"k\"][1]\n}\n"),
              "task app {\n  x = l[0]\n  y = {for p in l if p != \"a\": p = \"bin/${p}\"}\n  z = m[\"k\"][1]\n}\n");
}

// The path operator has one space on each side (DSL-002, DSL-017).
TEST(DSL002, TheCanonicalFormatWritesSlashWithOneSpaceOnEachSide) {
    const std::string text = "task app {\n  cmake.srcdir = src.dir / \"c\" / \"d\"\n  x            = [r.install / \"include/eigen3\"] + [(p / \"a\").dir]\n}\n";
    EXPECT_EQ(format("app/jolt.build", text), text);
    EXPECT_EQ(format("app/jolt.build", "task app {\n  cmake.srcdir = src.dir/\"c\"  /   \"d\"\n  x = [r.install/\"include/eigen3\"] + [( p/\"a\" ).dir]\n}\n"),
              text);
}

TEST(DSL017, CanonicalParamFromAnAddress) {
    const std::string text = "rule tidy.run {\n  param defines: list<string> from cxx.defines per_file\n}\n";
    EXPECT_EQ(format("x.rules", text), text);
    EXPECT_EQ(format("x.rules", "rule tidy.run {\n  param defines :list<string>   from  cxx.defines   = []  per_file\n}\n"),
              "rule tidy.run {\n  param defines: list<string> from cxx.defines = [] per_file\n}\n");
}

TEST(DSL017, CanonicalUseResultInherit) {
    const std::string text =
        "task app {\n  pp = use rule.x {\n    inherit none\n    use preset.std\n  }\n  use rule.y {\n    inherit [std, warnings]\n  }\n}\n";
    EXPECT_EQ(format("app/jolt.build", text), text);
    EXPECT_EQ(format("app/jolt.build", "task app {\n  pp   =  use rule.x {  inherit [ std ,warnings ] }\n}\n"),
              "task app {\n  pp = use rule.x { inherit [std, warnings] }\n}\n");
}

TEST(DSL017, S09_FmtWritesAbstractTasksFinalPresetsAndLetLinesWithSingleSpaces) {
    EXPECT_EQ(format("app/jolt.build", R"(abstract   task app.common:app.base {
  use  final   preset.abi
  let   v="1"
  cxx.defines=["V=${v}"]
}
)"),
              R"(abstract task app.common : app.base {
  use final preset.abi
  let v = "1"
  cxx.defines = ["V=${v}"]
}
)");
}

TEST(DSL029, S15_FmtWritesLetLinesWithSingleSpaces) {
    const std::string out = format("app/jolt.build", R"(task app {
  let   level:int="3"
  let v =   "1"
  cxx.defines=["V=${v}"]
}
)");
    EXPECT_EQ(out, R"(task app {
  let level: int = "3"
  let v = "1"
  cxx.defines = ["V=${v}"]
}
)");
    // The canonical text is a fixed point.
    EXPECT_EQ(format("app/jolt.build", out), out);
}

TEST(DSL029, ALetInAWorkspaceFileOrAtTheTopLevelIsASyntaxError) {
    EXPECT_NE(dump("jolt.workspace", "config c {\n  let os_name = \"linux\"\n}\n").find("jolt.workspace:2:"), std::string::npos);
    EXPECT_NE(dump("app/jolt.build", "let v = \"1\"\n").find("error: app/jolt.build:1:"), std::string::npos);
    EXPECT_EQ(dump("app/jolt.build", "task app {\n  let v: int = 1\n}\n").find("error"), std::string::npos);
}

TEST(DSL019, OnlyATopLevelTaskOfABuildFileCanBeAbstract) {
    EXPECT_EQ(dump("app/jolt.build", "abstract task a {\n}\n").find("error"), std::string::npos);
    EXPECT_NE(dump("rules/x.classes", "class c {\n  abstract task ${name} {\n  }\n}\n").find("can be abstract"), std::string::npos);
    EXPECT_NE(dump("app/jolt.build", "abstract preset p {\n}\n").find("can be abstract"), std::string::npos);
}

TEST(DSL020, S19_OnlyAPresetCanBeFinalIsASyntaxError) {
    const std::string d = dump("app/jolt.build", "task app {\n  use final rule.cxx.library\n}\n");
    EXPECT_NE(d.find("app/jolt.build:2:"), std::string::npos) << d;
    EXPECT_NE(d.find("only a preset can be final"), std::string::npos) << d;
}

// ENGINE-016: session follows the artifact's name of an export block.
TEST(ENGINE016, Rule1_ASessionExportBlockParsesAndKeepsItsFormat) {
    EXPECT_EQ(dump("r.rules", "rule r {\n  export logs session { files = [] }\n}\n"), "(rule r (export logs session (= files (list))))");
    EXPECT_EQ(format("r.rules", "rule r {\n  export   logs   session{\nfiles = []\n}\n}\n"), "rule r {\n  export logs session {\n    files = []\n  }\n}\n");
    // Without a block after it, session is the name of nothing.
    EXPECT_TRUE(dump("r.rules", "rule r {\n  export logs session\n}\n").starts_with("error: "));
}

// A param's range is written with one space after in and none around ..
// (DSL-043 rule 11).
TEST(DSL043, FmtWritesARangeWithoutWhiteSpaceAroundTheDots) {
    EXPECT_EQ(format("lib/jolt.build", "task lib {\n  param jobs: int in   1 .. 64=4\n  param level:int in .. 9   = 6\n  param retries: int? in 1 ..=none\n}\n"),
              "task lib {\n  param jobs: int in 1..64 = 4\n  param level: int in ..9 = 6\n  param retries: int? in 1.. = none\n}\n");
    const std::string canonical = "rule gen.run {\n  param repeat: int from cxx.repeat in 1.. = 1 per_file\n  param seed: int in 0..99999\n}\n";
    EXPECT_EQ(format("rules/gen.rules", canonical), canonical);
}

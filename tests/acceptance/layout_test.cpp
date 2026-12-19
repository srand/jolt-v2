// End-to-end tests of DSL-037: the placement operators "<dir>" / <source>
// and <source> as "<dest>" and outputs(..., strip) in export blocks, the
// artifact.layout job that lays out such an artifact, and where the
// laid-out artifact is placed in .jolt/out and staged for a dependent's
// jobs. The jobs that produce the files are run by the test program (host
// jolttest) in a sandbox.
#include "dsl/format.hpp"
#include "dsl/parser.hpp"
#include "engine/session.hpp"
#include "sandbox/helper.hpp"
#include "sandbox/sandbox.hpp"

#include <gopp/os.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <format>

using namespace jolt::engine;
using namespace jolt::testing;

namespace {

const char* workspaceText = R"(workspace {
  default_config = linux-amd64-gcc
  rules          = "build/rules"
}
config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
)";

// rule.mk.site writes html/index.html and html/css/a.css; rule.mk.gen
// include/a/b.h and include/c.h, a/x.h and b/x.h in its directory outputs
// a/ and b/, and the file outputs c/x.h and d/x.h; rule.mk.app the
// program app; rule.ls lists a directory of a dependency's html artifact
// and writes the path of its bin artifact's program. export is the body
// of the export block each rule.mk.* gets.
std::string rulesText(const std::string& siteExport, const std::string& genExport = "headers {\n    files = outputs(\"include/\")\n  }",
                      const std::string& appExport = "bin {\n    program = outputs(\"app\")[0]\n  }") {
    return R"(host jolttest

rule mk.site {
  use host.jolttest
  job {
    outputs = ["html/"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}/html", "index.html=home", "css/a.css=style"]
  }
  export )" + siteExport + R"(
}

rule mk.gen {
  use host.jolttest
  job {
    outputs = ["include/", "a/", "b/", "c/x.h", "d/x.h"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "include/a/b.h=b", "include/c.h=c", "a/x.h=ax", "b/x.h=bx", "c/x.h=cx", "d/x.h=dx"]
  }
  export )" + genExport + R"(
}

rule mk.app {
  use host.jolttest
  job {
    outputs = ["app", "app.o", "main.o"]
    run     = ["${host.jolttest}", "__jolt-test", "tree", "${out}", "app=program", "app.o=o", "main.o=o"]
  }
  export )" + appExport + R"(
}

rule ls {
  use host.jolttest
  job {
    inputs  = deps.html.files
    outputs = ["ls"]
    run     = ["${host.jolttest}", "__jolt-test", "lsdirs", "${out}/ls"] + deps.html.files
  }
  export report {
    files = outputs("ls")
  }
}

rule seen {
  use host.jolttest
  job {
    inputs  = [deps.bin.program]
    outputs = ["seen"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/seen", deps.bin.program]
  }
  export report {
    files = outputs("seen")
  }
}
)";
}

class LayoutTest : public ::testing::Test {
protected:
    std::string base, ws, cache;
    std::string printed;

    void SetUp() override {
        HelperOnPath();  // host jolttest
        std::string home(gopp::os::Getenv("HOME").view());
        base = Join(home.empty() ? std::string(".") : home, ".cache", "jolt-tests",
                    "layout-" + std::to_string(gopp::os::Getpid()) + "-" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
        RemoveAll(base);
        ws = Join(base, "ws");
        cache = Join(base, "cache");
        WriteFile(Join(ws, "jolt.workspace"), workspaceText);
        rules("html {\n    files = \".\" / outputs(\"html/\", strip = 1)\n  }");
        WriteFile(Join(ws, "jolt.build"),
                  "task site {\n  use rule.mk.site\n}\ntask gen {\n  use rule.mk.gen\n}\ntask app {\n  use rule.mk.app\n}\n"
                  "task user {\n  requires = [site]\n  use rule.ls\n}\ntask tooluser {\n  requires = [app]\n  use rule.seen\n}\n");
    }
    void TearDown() override {
        if (!base.empty()) RemoveAll(base);
    }
    void rules(const std::string& site, const std::string& gen = "headers {\n    files = outputs(\"include/\")\n  }",
               const std::string& app = "bin {\n    program = outputs(\"app\")[0]\n  }") {
        WriteFile(Join(ws, "build/rules/test.rules"), rulesText(site, gen, app));
    }
    void needSandbox() {
        if (auto why = jolt::sandbox::Unavailable()) GTEST_SKIP() << *why;
    }
    SessionResult run(std::vector<std::string> requests) {
        printed.clear();
        SessionOptions o;
        o.cwd = ws;
        o.requests = std::move(requests);
        o.cache_dir = cache;
        o.print = [this](const std::string& s) { printed += s; };
        return RunSession(o);
    }
    static std::string errors(const SessionResult& r) {
        std::string s;
        for (const auto& e : r.errors) s += e + "\n";
        return s;
    }
    std::string out(const std::string& rel) const { return Join(ws, ".jolt/out/linux-amd64-gcc", rel); }
    // The files and links below dir, by their paths relative to it, sorted.
    static std::vector<std::string> filesBelow(const std::string& dir) {
        std::vector<std::string> out;
        for (const auto& rel : WalkTree(dir)) {
            if (!LstatIsDir(Join(dir, rel))) out.push_back(rel);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    bool ran(const std::string& name) const { return printed.find("succeeded " + name + " (") != std::string::npos || printed.find("succeeded " + name + "\n") != std::string::npos; }
    static void contains(const std::string& text, const std::vector<std::string>& parts) {
        for (const auto& p : parts) EXPECT_NE(text.find(p), std::string::npos) << p << "\n" << text;
    }
};

}  // namespace

TEST_F(LayoutTest, DSL037_S01_ADirectorysContentsAtTheArtifactsRoot) {
    needSandbox();
    auto r = run({"site@linux-amd64-gcc"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("site/html/index.html")), "home");
    EXPECT_EQ(ReadFile(out("site/html/css/a.css")), "style");
    EXPECT_FALSE(Exists(out("site/html/html")));
    EXPECT_TRUE(ran("site@linux-amd64-gcc artifact.layout html")) << printed;
}

TEST_F(LayoutTest, DSL037_S02_FilesPlacedIntoADirectoryKeepTheirPaths) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = \"inc\" / outputs(\"include/\")\n  }");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("gen/headers")), (std::vector<std::string>{"inc/include/a/b.h", "inc/include/c.h"}));
}

TEST_F(LayoutTest, DSL037_S03_StripAllFlattensEveryFileBelowADirectory) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = \"inc\" / outputs(\"include/\", strip = \"all\")\n  }");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("gen/headers")), (std::vector<std::string>{"inc/b.h", "inc/c.h"}));
}

TEST_F(LayoutTest, DSL037_S04_ASingleFileIsPlacedUnderANewName) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = outputs(\"include/\")\n  }",
          "bin {\n    program = outputs(\"app\")[0] as \"bin/tool\"\n  }");
    auto r = run({"tooluser"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // The dependent's job reads deps.bin.program where it is staged:
    // <config>/app/bin/bin/tool.
    const std::string seen = ReadFile(out("tooluser/report/seen"));
    EXPECT_TRUE(seen.ends_with("linux-amd64-gcc/app/bin/bin/tool\n")) << seen;
    ASSERT_EQ(run({"app"}).exit_code, 0) << printed;
    EXPECT_EQ(filesBelow(out("app/bin")), (std::vector<std::string>{"bin/tool"}));
    EXPECT_EQ(ReadFile(out("app/bin/bin/tool")), "program");
}

TEST_F(LayoutTest, DSL037_S05_ADependentTasksJobSeesTheLaidOutArtifact) {
    needSandbox();
    auto r = run({"user"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // ${deps}/linux-amd64-gcc/site/html, the one directory of the artifact.
    EXPECT_EQ(ReadFile(out("user/report/ls")), "html/\nhtml/css/\nhtml/css/a.css\nhtml/index.html\n");
}

TEST_F(LayoutTest, DSL037_S06_ChangingAPlacementRerunsOnlyTheLayoutJob) {
    needSandbox();
    ASSERT_EQ(run({"site"}).exit_code, 0) << printed;
    rules("html {\n    files = \"www\" / outputs(\"html/\", strip = 1)\n  }");
    auto r = run({"site"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_FALSE(ran("site@linux-amd64-gcc job html/")) << printed;
    EXPECT_TRUE(ran("site@linux-amd64-gcc artifact.layout html")) << printed;
    EXPECT_TRUE(IsRegular(out("site/html/www/index.html")));
    EXPECT_TRUE(IsRegular(out("site/html/www/css/a.css")));
}

TEST_F(LayoutTest, DSL037_S07_TwoFilesPlacedAtOnePathAreAnEvaluationError) {
    rules("html {\n    files = outputs(\"html/\")\n  }",
          "headers {\n    files = outputs(\"c/x.h\")[0] as \"inc/x.h\" + outputs(\"d/x.h\")[0] as \"inc/x.h\"\n  }");
    auto r = run({"gen"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"inc/x.h", "c/x.h", "d/x.h", "test.rules:"});
}

TEST_F(LayoutTest, DSL037_S08_RenamingMoreThanOneFileIsAnEvaluationError) {
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = outputs(\"include/\")\n  }",
          "bin {\n    program = outputs(\".o\") as \"bin/tool\"\n  }");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"as needs exactly one file or directory", "outputs(\".o\") has 2", "test.rules:"});
}

TEST_F(LayoutTest, DSL037_S09_ACollisionThatOnlyTheJobsFilesShowFailsTheLayoutJob) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }",
          "headers {\n    files = \"inc\" / outputs(\"a/\", strip = \"all\") + \"inc\" / outputs(\"b/\", strip = \"all\")\n  }");
    auto r = run({"gen"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"gen@linux-amd64-gcc artifact.layout headers", "inc/x.h", "a/x.h", "b/x.h"});
}

TEST_F(LayoutTest, DSL037_S10_StripOutsideAPlacementIsAnEvaluationError) {
    WriteFile(Join(ws, "jolt.build"), "task gen {\n  use rule.tree {\n    files = { \"include\" = outputs(\"include/\", strip = 1)[0] }\n  }\n}\n");
    auto r = run({"gen"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"strip only applies to a value placed with \"/\" in an export block", "jolt.build:3:"});
}

TEST_F(LayoutTest, DSL037_S10_StripInAJobOfARuleIsAnEvaluationError) {
    rules("html {\n    files = outputs(\"html/\")\n  }\n  job {\n    inputs  = outputs(\"html/\", strip = 1)\n    outputs = [\"y\"]\n    run     = [\"true\"]\n  }");
    auto r = run({"site"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"strip only applies to a value placed with \"/\" in an export block", "test.rules:"});
}

TEST_F(LayoutTest, DSL037_S11_AsPlacesADirectorysContentsUnderANewName) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")[0] as \"www\"\n  }");
    auto r = run({"site"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("site/html")), (std::vector<std::string>{"www/css/a.css", "www/index.html"}));
}

// Rule 3: a pattern picks the files of an output directory that match it,
// found by the artifact.layout job; a dependent reads them below the
// placement's directory.
TEST_F(LayoutTest, DSL037_S12_APatternPicksFilesInsideAnOutputDirectory) {
    needSandbox();
    rules("html {\n    files = \"lib/greeter\" / outputs(\"html/*.html\", strip = \"all\")\n  }",
          "headers {\n    files = \"lib/greeter\" / outputs(\"include/*.h\", strip = \"all\")\n  }");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    // include/c.h, not include/a/b.h, which * doesn't reach.
    EXPECT_EQ(filesBelow(out("gen/headers")), (std::vector<std::string>{"lib/greeter/c.h"}));
    r = run({"site", "user"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("site/html")), (std::vector<std::string>{"lib/greeter/index.html"}));
    const std::string ls = ReadFile(out("user/report/ls"));
    EXPECT_NE(ls.find("index.html"), std::string::npos) << ls;
    EXPECT_EQ(ls.find("a.css"), std::string::npos) << ls;
}

TEST_F(LayoutTest, DSL037_S13_APatternThatMatchesNothingPlacesNothing) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }",
          "headers {\n    files = \"lib/greeter\" / outputs(\"include/*.h\", strip = \"all\") + \"lib/greeter\" / outputs(\"include/*.pdb\", strip = \"all\")\n  }");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("gen/headers")), (std::vector<std::string>{"lib/greeter/c.h"}));
    // Alone, it places nothing, with no error.
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = \"lib/greeter\" / outputs(\"include/*.pdb\", strip = \"all\")\n  }");
    r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_TRUE(filesBelow(out("gen/headers")).empty());
}

// Rule 3 and DSL-031 rule 2: as can't take a pattern; a pattern must start
// with an output directory of a job of the rule; and outside a placement
// or a for each it is still an evaluation error.
TEST_F(LayoutTest, DSL037_APatternsEvaluationErrors) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"files = outputs(\"include/*.h\") as \"inc\"", "as can't place outputs(\"include/*.h\")"},
        {"files = \"inc\" / outputs(\"*.h\")", "must start with an output directory"},
        {"files = outputs(\"include/*.h\")", "may only be the list of a for each"},
    };
    for (const auto& [field, want] : cases) {
        rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    " + field + "\n  }");
        auto r = run({"gen"});
        EXPECT_NE(r.exit_code, 0) << field;
        contains(errors(r), {want, "test.rules:"});
    }
}

TEST_F(LayoutTest, DSL037_S14_RuleTreesTreeArtifactHoldsItsFilesAtItsRoot) {
    needSandbox();
    WriteFile(Join(ws, "app.conf"), "level = 2\n");
    WriteFile(Join(ws, "jolt.build"), "task stage {\n  use rule.tree {\n    files = { \"etc/app.conf\" = \"app.conf\" }\n  }\n}\n");
    auto r = run({"stage"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(ReadFile(out("stage/tree/etc/app.conf")), "level = 2\n");
    EXPECT_FALSE(Exists(out("stage/tree/tree")));
}

// Rule 1: a field without a placement keeps its default place in an
// artifact whose other fields use one; plain paths and layout expressions
// combine with +.
TEST_F(LayoutTest, DSL037_DefaultPlacedFilesKeepTheirPathsBesidePlacedOnes) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }",
          "headers {\n    files = outputs(\"c/x.h\") + \"flat\" / outputs(\"a/\", strip = \"all\")\n    more  = outputs(\"d/x.h\")[0]\n  }");
    auto r = run({"gen"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("gen/headers")), (std::vector<std::string>{"c/x.h", "d/x.h", "flat/x.h"}));
}

// Rule 7: a file whose path has no more parts than its strip fails the
// layout job, naming the file and the strip.
TEST_F(LayoutTest, DSL037_AFileTooShortForItsStripFailsTheLayoutJob) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    files = outputs(\"include/\")\n  }",
          "bin {\n    program = \"bin\" / outputs(\"app\", strip = 1)[0]\n  }");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"artifact.layout bin", "the file app", "strip = 1"});
}

// Rule 7: the directory of a placement is relative, not empty and without
// "..", and strip is at least 0 or "all".
TEST_F(LayoutTest, DSL037_BadPlacementsAreEvaluationErrors) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"files = \"/abs\" / outputs(\"include/\")", "is absolute"},
        {"files = \"\" / outputs(\"include/\")", "is empty"},
        {"files = \"a/../b\" / outputs(\"include/\")", "has a \"..\" part"},
        {"files = \"inc\" / outputs(\"include/\", strip = \"some\")", "strip is an int"},
        {"files = outputs(\"include/\")[0] as \"..\"", "has a \"..\" part"},
    };
    for (const auto& [field, want] : cases) {
        rules("html {\n    files = outputs(\"html/\")\n  }", "headers {\n    " + field + "\n  }");
        auto r = run({"gen"});
        EXPECT_NE(r.exit_code, 0) << field;
        contains(errors(r), {want, "test.rules:"});
    }
}

// Rule 1: as binds tighter than + and looser than /; jolt fmt writes the
// operators and the named argument strip canonically (DSL-017).
TEST(Layout, DSL037_TheOperatorsParseAndFormatCanonically) {
    const std::string text =
        "rule r {\n  export lib {\n    files = \"lib/greeter\" / outputs(\"lib/\", strip = \"all\") + outputs(\"a\")[0] as \"b/c\" + outputs(\"x/\")[0] as \"y\"\n  }\n}\n";
    auto parsed = jolt::dsl::Parse(jolt::dsl::SourceFile{"x.rules", text, jolt::dsl::FileKind::rules});
    ASSERT_FALSE(parsed.error) << parsed.error->message;
    EXPECT_NE(jolt::dsl::Dump(*parsed.file).find("(+ (+ (/ \"lib/greeter\" (call outputs \"lib/\" (strip \"all\"))) (as"), std::string::npos)
        << jolt::dsl::Dump(*parsed.file);
    auto formatted = jolt::dsl::Format(*parsed.file);
    ASSERT_TRUE(std::holds_alternative<std::string>(formatted));
    EXPECT_EQ(std::get<std::string>(formatted), text);
    const std::string loose = "rule r {\n  export lib {\n    files = \"lib\"/outputs( \"lib/\" ,strip=1 )+outputs(\"a\")[0]   as   \"b\"\n  }\n}\n";
    auto again = jolt::dsl::Format(jolt::dsl::SourceFile{"x.rules", loose, jolt::dsl::FileKind::rules});
    ASSERT_TRUE(std::holds_alternative<std::string>(again));
    EXPECT_EQ(std::get<std::string>(again),
              "rule r {\n  export lib {\n    files = \"lib\" / outputs(\"lib/\", strip = 1) + outputs(\"a\")[0] as \"b\"\n  }\n}\n");
}

// ---- DSL-039: layout params

namespace {

// The workspace rules of the DSL-039 tests: rule.pack writes one line
// "<place> <path>" for its layout's first element; rule.share exports its
// layout param as an artifact; rule.take takes a list<path>.
const char* layoutRules = R"(
rule pack {
  param files: layout = []
  use host.jolttest
  job {
    inputs  = [for p in files: p]
    outputs = ["places"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/places"] + [for p in files: "${p.place} ${p}"]
  }
  export report {
    files = outputs("places")
  }
}

rule share {
  param files: layout = []
  export data {
    files = files
  }
}

rule mine.copy {
  param files: map<string, path> = {}
}

rule take {
  param files: list<path> = []
  use host.jolttest
  job {
    inputs  = files
    outputs = ["x"]
    run     = ["${host.jolttest}", "__jolt-test", "write", "${out}/x", "x"]
  }
}
)";

}  // namespace

TEST_F(LayoutTest, DSL039_S02_APlainPathInALayoutIsPlacedAtItsNameAtTheRoot) {
    needSandbox();
    WriteFile(Join(ws, "README.md"), "readme\n");
    WriteFile(Join(ws, "docs/a.md"), "a\n");
    WriteFile(Join(ws, "docs/b.md"), "b\n");
    WriteFile(Join(ws, "jolt.build"), "task pkg {\n  use rule.tree {\n    files = [\"README.md\"] + \"docs\" / glob(\"docs/*.md\")\n  }\n}\n");
    auto r = run({"pkg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("pkg/tree")), (std::vector<std::string>{"README.md", "docs/a.md", "docs/b.md"}));
    EXPECT_EQ(ReadFile(out("pkg/tree/docs/b.md")), "b\n");
}

TEST_F(LayoutTest, DSL039_S03_APlacementInAParamThatDoesntPlaceFilesIsAnError) {
    WriteFile(Join(ws, "src/a.c"), "int a;\n");
    WriteFile(Join(ws, "jolt.build"), "task app {\n  use rule.cxx.executable\n  cxx.sources = \"gen\" / glob(\"src/*.c\")\n}\n");
    auto r = run({"app"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"cxx.sources", "jolt.build:3:", "doesn't place files"});
    EXPECT_EQ(printed.find("succeeded app"), std::string::npos) << printed;
}

TEST_F(LayoutTest, DSL039_S04_AWorkspaceRuleReadsEachElementsPlace) {
    needSandbox();
    WriteFile(Join(ws, "build/rules/test.rules"), rulesText("html {\n    files = outputs(\"html/\")\n  }") + layoutRules);
    WriteFile(Join(ws, "data/a.txt"), "a\n");
    WriteFile(Join(ws, "jolt.build"), "task p {\n  use rule.pack {\n    files = \"share\" / glob(\"data/*.txt\")\n  }\n}\n");
    auto r = run({"p"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    const std::string line = ReadFile(out("p/report/places"));
    EXPECT_TRUE(line.starts_with("share/a.txt ")) << line;
    EXPECT_NE(line.find("data/a.txt"), std::string::npos) << line;
}

TEST_F(LayoutTest, DSL039_S05_ADependencysDirectoryIsPlacedWithItsFilesBelowTheDir) {
    needSandbox();
    rules("html {\n    files = outputs(\"html/\")\n  }");
    WriteFile(Join(ws, "jolt.build"), "task site {\n  use rule.mk.site\n}\ntask pkg {\n  requires = [site]\n  use rule.tree {\n    files = \"www\" / site.html.files\n  }\n}\n");
    auto r = run({"pkg"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("pkg/tree")), (std::vector<std::string>{"www/html/css/a.css", "www/html/index.html"}));
    EXPECT_EQ(ReadFile(out("pkg/tree/www/html/index.html")), "home");
}

TEST_F(LayoutTest, DSL039_S06_AsWithMoreThanOneFileInALayoutIsAnError) {
    WriteFile(Join(ws, "docs/a.md"), "a\n");
    WriteFile(Join(ws, "docs/b.md"), "b\n");
    WriteFile(Join(ws, "jolt.build"), "task pkg {\n  use rule.tree {\n    files = glob(\"docs/*.md\") as \"doc.md\"\n  }\n}\n");
    auto r = run({"pkg"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"jolt.build:3:", "as needs exactly one file or directory", "has 2"});
    EXPECT_EQ(printed.find("succeeded pkg"), std::string::npos) << printed;
}

TEST_F(LayoutTest, DSL039_S07_TwoElementsAtTheSamePlaceAreAnError) {
    WriteFile(Join(ws, "x"), "x\n");
    WriteFile(Join(ws, "y"), "y\n");
    WriteFile(Join(ws, "jolt.build"), "task pkg {\n  use rule.tree {\n    files = \"x\" as \"a\" + \"y\" as \"a\"\n  }\n}\n");
    auto r = run({"pkg"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"jolt.build:3:", "places both x and y at a"});
    EXPECT_EQ(printed.find("succeeded pkg"), std::string::npos) << printed;
}

// Rule 4: a rule passes its layout param to a field of its export block,
// each element keeping its place: workspace files laid out by the
// artifact.layout job.
TEST_F(LayoutTest, DSL039_ALayoutParamPassedToAnExportBlockKeepsItsPlaces) {
    needSandbox();
    WriteFile(Join(ws, "build/rules/test.rules"), rulesText("html {\n    files = outputs(\"html/\")\n  }") + layoutRules);
    WriteFile(Join(ws, "data/a.txt"), "a\n");
    WriteFile(Join(ws, "data/sub/b.txt"), "b\n");
    WriteFile(Join(ws, "jolt.build"), "task p {\n  use rule.share {\n    files = \"share\" / [\"data\"] + \"data/a.txt\" as \"top.txt\"\n  }\n}\n");
    auto r = run({"p"});
    ASSERT_EQ(r.exit_code, 0) << errors(r) << printed;
    EXPECT_EQ(filesBelow(out("p/data")), (std::vector<std::string>{"share/data/a.txt", "share/data/sub/b.txt", "top.txt"}));
}

// Rules 3 and 4: a layout given to a list<path> param, or a placement in a
// task's own list<path> param, is the error naming the param; strip outside
// a placement, and a bad directory, are errors at the param's value.
TEST_F(LayoutTest, DSL039_PlacementsAnywhereElseAreErrors) {
    WriteFile(Join(ws, "build/rules/test.rules"), rulesText("html {\n    files = outputs(\"html/\")\n  }") + layoutRules);
    WriteFile(Join(ws, "data/a.txt"), "a\n");
    const std::vector<std::pair<std::string, std::vector<std::string>>> cases = {
        {"use rule.take {\n    files = \"share\" / glob(\"data/*.txt\")\n  }", {"take.files", "doesn't place files", "jolt.build:3:"}},
        {"use rule.take {\n    files = \"data/a.txt\" as \"b.txt\"\n  }", {"take.files", "doesn't place files", "jolt.build:3:"}},
        {"take.files = \"share\" / glob(\"data/*.txt\")\n  use rule.take", {"take.files", "doesn't place files", "jolt.build:2:"}},
        {"use rule.tree {\n    files = \"/abs\" / glob(\"data/*.txt\")\n  }", {"is absolute", "jolt.build:3:"}},
        {"use rule.tree {\n    files = \"a/../b\" / glob(\"data/*.txt\")\n  }", {"has a \"..\" part", "jolt.build:3:"}},
        {"use rule.tree {\n    files = \"data/a.txt\" as \"\"\n  }", {"is empty", "jolt.build:3:"}},
    };
    for (const auto& [use, want] : cases) {
        WriteFile(Join(ws, "jolt.build"), "task p {\n  " + use + "\n}\n");
        auto r = run({"p"});
        EXPECT_NE(r.exit_code, 0) << use;
        contains(errors(r), want);
    }
}

// Rule 1: layout is the type of a rule's params only.
TEST_F(LayoutTest, DSL039_LayoutIsATypeOfRuleParamsOnly) {
    WriteFile(Join(ws, "jolt.build"), "task p {\n  let x: layout = []\n}\n");
    auto r = run({"p"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"has the type layout, which only a rule's params have", "jolt.build:2:"});
}

// Rule 7: jolt fmt writes a layout param and its value as DSL-037 writes a
// layout expression (DSL-017).
TEST(Layout, DSL039_ALayoutValueFormatsCanonically) {
    const std::string text = "task pkg {\n  use rule.tree {\n    files = \"lib\" / tool.lib.files + tool.bin.program as \"bin/tool\"\n  }\n}\n";
    auto formatted = jolt::dsl::Format(jolt::dsl::SourceFile{"jolt.build", text, jolt::dsl::FileKind::build});
    ASSERT_TRUE(std::holds_alternative<std::string>(formatted));
    EXPECT_EQ(std::get<std::string>(formatted), text);
    const std::string rule = "rule pack {\n  param files: layout = []\n}\n";
    auto again = jolt::dsl::Format(jolt::dsl::SourceFile{"x.rules", rule, jolt::dsl::FileKind::rules});
    ASSERT_TRUE(std::holds_alternative<std::string>(again));
    EXPECT_EQ(std::get<std::string>(again), rule);
}

// Rule 5: only the builtin rule.tree's files takes a map or a layout; a
// workspace rule's map<string, path> param given a layout is rule 3's
// error. (A workspace rule can't join the family "tree".)
TEST_F(LayoutTest, DSL039_OnlyTheBuiltinTreesFilesTakesAMapOrALayout) {
    WriteFile(Join(ws, "build/rules/test.rules"), rulesText("html {\n    files = outputs(\"html/\")\n  }") + layoutRules);
    WriteFile(Join(ws, "data/a.txt"), "a\n");
    WriteFile(Join(ws, "jolt.build"), "task p {\n  use rule.mine.copy {\n    files = \"share\" / glob(\"data/*.txt\")\n  }\n}\n");
    auto r = run({"p"});
    ASSERT_NE(r.exit_code, 0) << printed;
    contains(errors(r), {"mine.files is a map<string, path>, which doesn't place files", "jolt.build:3:"});
}

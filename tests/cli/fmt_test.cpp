// Tests of jolt fmt (DSL-017) on real files.
#include "cli/main.hpp"
#include "files/paths.hpp"

#include <gopp/bytes.hpp>
#include <gopp/os.hpp>
#include <gopp/path/filepath.hpp>

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

namespace os = gopp::os;
namespace filepath = jolt::paths;  // Jolt's /-separated paths (DSL-002 rule 10)

class FmtTest : public ::testing::Test {
protected:
    std::string dir;

    void SetUp() override {
        dir = filepath::Join(os::TempDir(), "jolt-fmt-test-" + std::to_string(os::Getpid()) + "-" +
                             ::testing::UnitTest::GetInstance()->current_test_info()->name()).str();
        os::RemoveAll(dir);
        os::MkdirAll(dir, 0777);
    }
    void TearDown() override { os::RemoveAll(dir); }

    std::string write(const std::string& rel, const std::string& text) {
        std::string p = filepath::Join(dir, rel).str();
        os::MkdirAll(filepath::Dir(p), 0777);
        os::WriteFile(p, std::string_view(text), 0666);
        return p;
    }
    static std::string read(std::string_view p) {
        auto [data, err] = os::ReadFile(p);
        return std::string(gopp::asStringView(data));
    }
    static gopp::int64 modTime(const std::string& p) {
        auto [fi, err] = os::Stat(p);
        return err ? 0 : fi->ModTime().UnixNano();
    }
    int run(std::vector<std::string> args) {
        out = gopp::bytes::Buffer();
        err = gopp::bytes::Buffer();
        args.insert(args.begin(), "fmt");
        return jolt::cli::Main(args, dir, out, err);
    }
    gopp::bytes::Buffer out, err;
};

const std::string canonical = "task a {\n  x = 1\n}\n";
const std::string messy = "task a {\n    x=1\n}\n";

}  // namespace

TEST_F(FmtTest, DSL017_S01_FmtRewritesTheFile) {
    auto p = write("app/jolt.build", messy);
    EXPECT_EQ(run({p}), 0);
    EXPECT_EQ(read(p), canonical);
}

TEST_F(FmtTest, DSL017_S06_FormattingTwiceChangesNothing) {
    auto p = write("app/jolt.build", messy);
    ASSERT_EQ(run({p}), 0);
    auto once = read(p);
    auto before = modTime(p);
    EXPECT_EQ(run({p}), 0);
    EXPECT_EQ(read(p), once);
    EXPECT_EQ(modTime(p), before);  // not even rewritten
}

TEST_F(FmtTest, DSL017_S07_CheckListsUnformattedFilesWithoutChangingThem) {
    auto a = write("a/jolt.build", canonical);
    auto b = write("b/jolt.build", messy);
    EXPECT_EQ(run({"--check", a, b}), 1);
    std::string listed = out.String().str();
    EXPECT_NE(listed.find(b), std::string::npos);
    EXPECT_EQ(listed.find(a), std::string::npos);
    EXPECT_EQ(read(a), canonical);
    EXPECT_EQ(read(b), messy);
}

TEST_F(FmtTest, DSL017_S08_FileWithSyntaxErrorIsLeftUnchanged) {
    std::string broken = "task a {\n  x = [\n}\n";
    auto p = write("app/jolt.build", broken);
    EXPECT_EQ(run({p}), 1);
    EXPECT_NE(err.String().str().find(p + ":"), std::string::npos) << err.String().str();
    EXPECT_EQ(read(p), broken);
}

TEST_F(FmtTest, CheckPassesForCanonicalFiles) {
    auto a = write("a/jolt.build", canonical);
    EXPECT_EQ(run({"--check", a}), 0);
    EXPECT_EQ(out.String().str(), "");
}

TEST_F(FmtTest, WithoutPathsFormatsTheWholeWorkspace) {
    write("jolt.workspace", "workspace {\n  rules   = \"build/rules\"\n  exclude = [\"vendor\"]\n}\n");
    auto app = write("app/jolt.build", messy);
    auto rule = write("build/rules/x.rules", "rule  x {\n}\n");
    auto vendored = write("vendor/v/jolt.build", messy);
    auto hidden = write(".hidden/jolt.build", messy);
    EXPECT_EQ(run({}), 0) << err.String().str();
    EXPECT_EQ(read(app), canonical);
    EXPECT_EQ(read(rule), "rule x {\n}\n");
    EXPECT_EQ(read(filepath::Join(dir, "jolt.workspace")), "workspace {\n  rules   = \"build/rules\"\n  exclude = [\"vendor\"]\n}\n");
    EXPECT_EQ(read(vendored), messy);
    EXPECT_EQ(read(hidden), messy);
}

// The files directly in each listed rules directory (DSL-011 rule 3).
TEST_F(FmtTest, DSL017_WithoutPathsFormatsEachRulesDirectory) {
    write("jolt.workspace", "workspace {\n  rules = [\"build/rules\", \"tools/rules\"]\n}\n");
    auto rule = write("build/rules/x.rules", "rule  x {\n}\n");
    auto classes = write("tools/rules/y.classes", "class  y {\n}\n");
    auto nested = write("tools/rules/old/z.rules", "rule  z {\n}\n");
    auto unlisted = write("rules/w.rules", "rule  w {\n}\n");
    EXPECT_EQ(run({"--check"}), 1);
    std::string listed = out.String().str();
    EXPECT_NE(listed.find("build/rules/x.rules"), std::string::npos) << listed;
    EXPECT_NE(listed.find("tools/rules/y.classes"), std::string::npos) << listed;
    EXPECT_EQ(listed.find("z.rules"), std::string::npos) << listed;
    EXPECT_EQ(listed.find("w.rules"), std::string::npos) << listed;
    EXPECT_EQ(run({}), 0) << err.String().str();
    EXPECT_EQ(read(rule), "rule x {\n}\n");
    EXPECT_EQ(read(classes), "class y {\n}\n");
    EXPECT_EQ(read(nested), "rule  z {\n}\n");
    EXPECT_EQ(read(unlisted), "rule  w {\n}\n");
}

// DSL-011 rule 3: a listed rules directory that doesn't exist is an error
// naming it and its line, with exit code 2 (rule 10); the other files are
// still formatted.
TEST_F(FmtTest, DSL011_ARulesDirectoryThatDoesntExistIsReportedAndTheRestFormatted) {
    write("jolt.workspace", "workspace {\n  rules = [\n    \"build/rules\",\n    \"tools/rulez\",\n  ]\n}\n");
    auto rule = write("build/rules/x.rules", "rule  x {\n}\n");
    auto recipe = write("a/jolt.build", messy);
    EXPECT_EQ(run({}), 2);
    const std::string e = err.String().str();
    EXPECT_NE(e.find("jolt.workspace:4:"), std::string::npos) << e;
    EXPECT_NE(e.find("the rules directory \"tools/rulez\" doesn't exist"), std::string::npos) << e;
    EXPECT_EQ(read(rule), "rule x {\n}\n");
    EXPECT_EQ(read(recipe), canonical);
}

// DSL-017 rule 11: jolt fmt formats the workspace root's files, not those
// of the workspaces it includes (DSL-022).
// DSL-011 rule 10: jolt fmt is the exception to exit code 2 for an error
// in jolt.workspace: a jolt.workspace it can't parse is reported as a
// syntax error and left unchanged, with exit code 1 (DSL-017 rule 11); the
// other files are still formatted.
TEST_F(FmtTest, DSL011_AJoltWorkspaceFmtCantParseExitsWithCode1) {
    const std::string broken = "workspace {\n  rules = \n";
    auto ws = write("jolt.workspace", broken);
    auto recipe = write("a/jolt.build", messy);
    EXPECT_EQ(run({}), 1);
    EXPECT_NE(err.String().str().find("jolt.workspace:"), std::string::npos) << err.String().str();
    EXPECT_EQ(read(ws), broken);
    EXPECT_EQ(read(recipe), "task a {\n  x = 1\n}\n");
    EXPECT_EQ(run({"jolt.workspace"}), 1);
    EXPECT_EQ(run({"--check"}), 1);
}

TEST_F(FmtTest, DSL017_WithoutPathsLeavesIncludedWorkspacesAlone) {
    write("jolt.workspace", "workspace {\n  include = [\"third_party/lib\"]\n}\n");
    write("third_party/lib/jolt.workspace", "workspace {\n  rules = \"rules\"\n}\n");
    auto included = write("third_party/lib/jolt.build", messy);
    auto includedRule = write("third_party/lib/rules/r.rules", "rule  r {\n}\n");
    auto own = write("app/jolt.build", messy);
    EXPECT_EQ(run({}), 0) << err.String().str();
    EXPECT_EQ(read(own), canonical);
    EXPECT_EQ(read(included), messy);
    EXPECT_EQ(read(includedRule), "rule  r {\n}\n");
}

TEST_F(FmtTest, CheckWithoutPathsListsUnformattedFilesRelativeToCwd) {
    write("jolt.workspace", "workspace {\n}\n");
    write("a/jolt.build", canonical);
    write("b/jolt.build", messy);
    EXPECT_EQ(run({"--check"}), 1);
    EXPECT_EQ(out.String().str(), "b/jolt.build\n");
}

TEST_F(FmtTest, WithoutPathsOutsideAWorkspaceIsAnError) {
    EXPECT_EQ(run({}), 2);
    EXPECT_NE(err.String().str().find("no jolt.workspace"), std::string::npos);
}

TEST_F(FmtTest, UnknownOptionIsAUsageError) {
    EXPECT_EQ(run({"--frobnicate"}), 2);
}

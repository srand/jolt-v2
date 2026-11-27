// Tests of jolt fmt (DSL-017) on real files.
#include "cli/main.hpp"

#include <gopp/bytes.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

class FmtTest : public ::testing::Test {
protected:
    fs::path dir;

    void SetUp() override {
        dir = fs::temp_directory_path() / ("jolt-fmt-test-" + std::to_string(::getpid()) + "-" +
                                           ::testing::UnitTest::GetInstance()->current_test_info()->name());
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    void TearDown() override { fs::remove_all(dir); }

    std::string write(const std::string& rel, const std::string& text) {
        fs::path p = dir / rel;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
        return p.string();
    }
    static std::string read(const std::string& p) {
        std::ifstream f(p, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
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
    auto before = fs::last_write_time(p);
    EXPECT_EQ(run({p}), 0);
    EXPECT_EQ(read(p), once);
    EXPECT_EQ(fs::last_write_time(p), before);  // not even rewritten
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
    EXPECT_EQ(read((dir / "jolt.workspace").string()), "workspace {\n  rules   = \"build/rules\"\n  exclude = [\"vendor\"]\n}\n");
    EXPECT_EQ(read(vendored), messy);
    EXPECT_EQ(read(hidden), messy);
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

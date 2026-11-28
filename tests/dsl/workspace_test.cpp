// Tests of the workspace block of jolt.workspace (DSL-011).
#include "dsl/workspace.hpp"

#include "dsl/parser.hpp"

#include <gtest/gtest.h>

using namespace jolt::dsl;

namespace {

std::variant<WorkspaceSettings, Error> load(const std::string& text) {
    auto r = Parse(SourceFile{"jolt.workspace", text, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadWorkspaceSettings(*r.file);
}

const std::string example = R"(workspace {
  default_config = linux-amd64-gcc
  exclude        = ["third_party"]
  rules          = "build/rules"
  cache { url = "https://cache.example:9090" }
  scheduler { url = "https://sched.example:9091" }
}
)";

Error err(const std::string& text) {
    auto r = load(text);
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error in:\n" << text;
        return {};
    }
    return std::get<Error>(r);
}

}  // namespace

TEST(DSL011, SettingsAreRead) {
    auto r = load(example);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    const auto& s = std::get<WorkspaceSettings>(r);
    EXPECT_EQ(s.default_config, "linux-amd64-gcc");
    EXPECT_EQ(s.exclude, std::vector<std::string>{"third_party"});
    EXPECT_EQ(s.rules, "build/rules");
    EXPECT_EQ(s.cache_url, "https://cache.example:9090");
    EXPECT_EQ(s.scheduler_url, "https://sched.example:9091");
}

TEST(DSL011, S03_ClearTextAddressIsRejected) {
    auto e = err("workspace {\n  cache { url = \"http://cache.example:9090\" }\n}\n");
    EXPECT_NE(e.message.find("http://cache.example:9090"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("https"), std::string::npos) << e.message;
}

TEST(DSL011, CaIsAWorkspacePath) {
    auto r = load("workspace {\n  ca = \"certs/company-ca.pem\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r));
    EXPECT_EQ(std::get<WorkspaceSettings>(r).ca, "certs/company-ca.pem");
}

TEST(DSL011, NoWorkspaceBlockIsAnError) {
    auto e = err("config c {\n  os = \"linux\"\n}\n");
    EXPECT_NE(e.message.find("no workspace block"), std::string::npos) << e.message;
}

TEST(DSL011, TwoWorkspaceBlocksAreAnError) {
    auto e = err("workspace {\n}\nworkspace {\n}\n");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("more than one workspace block"), std::string::npos) << e.message;
}

TEST(DSL011, ExcludedDirectoriesStayInsideTheWorkspace) {
    auto e = err("workspace {\n  exclude = [\"../elsewhere\"]\n}\n");
    EXPECT_NE(e.message.find("outside the workspace"), std::string::npos) << e.message;
}

TEST(DSL011, UnknownSettingIsAnError) {
    auto e = err("workspace {\n  exlcude = [\"x\"]\n}\n");
    EXPECT_NE(e.message.find("unknown setting \"exlcude\""), std::string::npos) << e.message;
}

TEST(DSL022, IncludeEntriesAreReadAsWrittenWithTheirPositions) {
    auto r = load("workspace {\n  include = [\"third_party/lib\", \"../x\"]\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    const auto& inc = std::get<WorkspaceSettings>(r).include;
    ASSERT_EQ(inc.size(), 2u);
    EXPECT_EQ(inc[0].dir, "third_party/lib");
    EXPECT_EQ(inc[0].pos.line, 2);
    EXPECT_EQ(inc[0].pos.col, 14);
    EXPECT_EQ(inc[1].dir, "../x");
    EXPECT_EQ(inc[1].pos.col, 33);
}

TEST(DSL022, IncludeIsAListOfStrings) {
    auto e = err("workspace {\n  include = \"third_party/lib\"\n}\n");
    EXPECT_NE(e.message.find("include is a list of directories"), std::string::npos) << e.message;
    EXPECT_EQ(e.pos.line, 2);
}

// The settings of an included jolt.workspace, parsed under its workspace
// path, are relative to its root, given relative to the workspace root.
TEST(DSL022, PathsOfAnIncludedJoltWorkspaceAreRelativeToItsRoot) {
    auto p = Parse(SourceFile{"third_party/lib/jolt.workspace", "workspace {\n  exclude = [\"tests\"]\n  rules   = \"rules\"\n}\n", FileKind::workspace});
    ASSERT_FALSE(p.error);
    auto r = LoadWorkspaceSettings(*p.file);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(std::get<WorkspaceSettings>(r).exclude, std::vector<std::string>{"third_party/lib/tests"});
    EXPECT_EQ(std::get<WorkspaceSettings>(r).rules, "third_party/lib/rules");
}

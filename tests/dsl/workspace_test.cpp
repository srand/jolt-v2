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
    ASSERT_EQ(s.rules.size(), 1u);
    EXPECT_EQ(s.rules[0].dir, "build/rules");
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

// audit = true or false (DSL-011 rule 12, SANDBOX-011).
TEST(DSL011, Rule12_AuditIsTrueOrFalse) {
    auto r = load(example);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_FALSE(std::get<WorkspaceSettings>(r).audit.has_value());
    r = load("workspace {\n  audit = true\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(std::get<WorkspaceSettings>(r).audit, std::optional<bool>(true));
    r = load("workspace {\n  audit = false\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(std::get<WorkspaceSettings>(r).audit, std::optional<bool>(false));
    // Anything else is an error naming the setting, where it is and the value.
    for (const char* value : {"\"yes\"", "1", "[true]", "on"}) {
        auto e = err(std::string("workspace {\n  audit = ") + value + "\n}\n");
        EXPECT_EQ(e.pos.line, 2) << value;
        EXPECT_EQ(e.pos.col, 11) << value;
        EXPECT_NE(e.message.find(std::string("audit = ") + value), std::string::npos) << e.message;
        EXPECT_NE(e.message.find("true or false"), std::string::npos) << e.message;
    }
}

TEST(DSL011, UnknownSettingIsAnError) {
    auto e = err("workspace {\n  exlcude = [\"x\"]\n}\n");
    EXPECT_NE(e.message.find("unknown setting \"exlcude\""), std::string::npos) << e.message;
}

// ---- rules: one directory or a list of them (DSL-011 rule 3)

TEST(DSL011, RulesIsOneDirectoryOrAListOfThemWithTheirPositions) {
    auto one = load("workspace {\n  rules = \"./build/rules/\"\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(one)) << std::get<Error>(one).String();
    const auto& r1 = std::get<WorkspaceSettings>(one).rules;
    ASSERT_EQ(r1.size(), 1u);
    EXPECT_EQ(r1[0].dir, "build/rules");
    EXPECT_EQ(r1[0].written, "./build/rules/");
    EXPECT_EQ(r1[0].pos.line, 2);
    EXPECT_EQ(r1[0].pos.col, 11);

    auto list = load("workspace {\n  rules = [\n    \"build/rules\",\n    \"tools/rules\",\n  ]\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(list)) << std::get<Error>(list).String();
    const auto& r2 = std::get<WorkspaceSettings>(list).rules;
    ASSERT_EQ(r2.size(), 2u);
    EXPECT_EQ(r2[0].dir, "build/rules");
    EXPECT_EQ(r2[0].pos.line, 3);
    EXPECT_EQ(r2[1].dir, "tools/rules");
    EXPECT_EQ(r2[1].pos.line, 4);
}

TEST(DSL011, AnEmptyRulesListIsTheSameAsNoRules) {
    auto r = load("workspace {\n  rules = []\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_TRUE(std::get<WorkspaceSettings>(r).rules.empty());
    auto none = load("workspace {\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(none));
    EXPECT_TRUE(std::get<WorkspaceSettings>(none).rules.empty());
}

TEST(DSL011, S11_ARulesDirectoryListedTwiceIsAnErrorNamingItAndBothLines) {
    auto e = err("workspace {\n  default_config = linux-amd64-gcc\n  exclude        = []\n  include        = []\n  rules = [\n    \"build/rules\",\n"
                 "    \"./build/rules/\",\n  ]\n}\n");
    EXPECT_EQ(e.path, "jolt.workspace");
    EXPECT_EQ(e.pos.line, 7);
    EXPECT_NE(e.message.find("\"build/rules\""), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("lines 6 and 7"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("listed twice"), std::string::npos) << e.message;
}

TEST(DSL011, ARulesDirectoryOutsideTheWorkspaceIsAnError) {
    auto e = err("workspace {\n  rules = [\"rules\", \"../elsewhere\"]\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("outside the workspace"), std::string::npos) << e.message;
}

// An included jolt.workspace's rules directories are relative to the
// including workspace's root; one listed twice is named as in its own
// workspace (DSL-022).
TEST(DSL022, TheRulesDirectoriesOfAnIncludedJoltWorkspaceAreRelativeToItsRoot) {
    auto p = Parse(SourceFile{"third_party/lib/jolt.workspace", "workspace {\n  rules = [\"rules\", \"build/rules\"]\n}\n", FileKind::workspace});
    ASSERT_FALSE(p.error);
    auto r = LoadWorkspaceSettings(*p.file);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    const auto& rules = std::get<WorkspaceSettings>(r).rules;
    ASSERT_EQ(rules.size(), 2u);
    EXPECT_EQ(rules[0].dir, "third_party/lib/rules");
    EXPECT_EQ(rules[1].dir, "third_party/lib/build/rules");
    auto twice = Parse(SourceFile{"third_party/lib/jolt.workspace", "workspace {\n  rules = [\n    \"rules\",\n    \"rules/\",\n  ]\n}\n",
                                  FileKind::workspace});
    ASSERT_FALSE(twice.error);
    auto t = LoadWorkspaceSettings(*twice.file);
    ASSERT_TRUE(std::holds_alternative<Error>(t));
    const auto& e = std::get<Error>(t);
    EXPECT_EQ(e.path, "third_party/lib/jolt.workspace");
    EXPECT_NE(e.message.find("\"rules\" is listed twice, on lines 3 and 4"), std::string::npos) << e.message;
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
    ASSERT_EQ(std::get<WorkspaceSettings>(r).rules.size(), 1u);
    EXPECT_EQ(std::get<WorkspaceSettings>(r).rules[0].dir, "third_party/lib/rules");
}

// ---- nix { shell = "<file>" } (DSL-011, DIST-005)

TEST(DSL011, TheNixShellIsAWorkspacePath) {
    auto r = load("workspace {\n  nix { shell = \"nix/shell.nix\" }\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    EXPECT_EQ(std::get<WorkspaceSettings>(r).nix_shell, "nix/shell.nix");
    auto normal = load("workspace {\n  nix { shell = \"./nix/../shell.nix\" }\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(normal)) << std::get<Error>(normal).String();
    EXPECT_EQ(std::get<WorkspaceSettings>(normal).nix_shell, "shell.nix");
}

TEST(DSL011, WithoutANixBlockThereIsNoNixShell) {
    auto r = load(example);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r));
    EXPECT_FALSE(std::get<WorkspaceSettings>(r).nix_shell);
}

TEST(DSL011, S05_ANixShellOutsideTheWorkspaceIsAnErrorNamingTheSettingAndItsLocation) {
    auto e = err("workspace {\n  default_config = linux-amd64-gcc\n  rules          = \"rules\"\n  nix { shell = \"../shell.nix\" }\n}\n");
    EXPECT_EQ(e.path, "jolt.workspace");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("nix.shell"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("outside the workspace root"), std::string::npos) << e.message;
    EXPECT_NE(e.String().find("jolt.workspace:4:"), std::string::npos) << e.String();
}

TEST(DSL011, AnAbsoluteNixShellIsAnErrorNamingTheSetting) {
    auto e = err("workspace {\n  nix { shell = \"/etc/shell.nix\" }\n}\n");
    EXPECT_EQ(e.pos.line, 2);
    EXPECT_NE(e.message.find("nix.shell"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("absolute"), std::string::npos) << e.message;
}

TEST(DSL011, ANixBlockWithoutShellIsAnErrorNamingTheSetting) {
    auto e = err("workspace {\n  rules = \"rules\"\n  nix {\n  }\n}\n");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("nix.shell"), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("missing"), std::string::npos) << e.message;
}

TEST(DSL011, ANixBlockHoldsOnlyShell) {
    auto e = err("workspace {\n  nix {\n    shell = \"shell.nix\"\n    pure = \"yes\"\n  }\n}\n");
    EXPECT_EQ(e.pos.line, 4);
    EXPECT_NE(e.message.find("shell"), std::string::npos) << e.message;
    auto twice = err("workspace {\n  nix { shell = \"a.nix\" }\n  nix { shell = \"b.nix\" }\n}\n");
    EXPECT_EQ(twice.pos.line, 3);
}

TEST(DSL011, ANixShellInAnIncludedWorkspaceIsRelativeToTheIncludingRoot) {
    auto r = Parse(SourceFile{"third_party/lib/jolt.workspace", "workspace {\n  nix { shell = \"shell.nix\" }\n}\n", FileKind::workspace});
    ASSERT_FALSE(r.error);
    auto s = LoadWorkspaceSettings(*r.file);
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(s));
    EXPECT_EQ(std::get<WorkspaceSettings>(s).nix_shell, "third_party/lib/shell.nix");
    auto out = Parse(SourceFile{"third_party/lib/jolt.workspace", "workspace {\n  nix { shell = \"../shell.nix\" }\n}\n", FileKind::workspace});
    ASSERT_FALSE(out.error);
    EXPECT_TRUE(std::holds_alternative<Error>(LoadWorkspaceSettings(*out.file)));
}

// ---- remote includes (DSL-024)

namespace {

const std::string pkgsSha = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08";

std::string remoteInclude(const std::string& url, const std::string& sha) {
    return "workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ url = \"" + url + "\", sha256 = \"" + sha + "\" }]\n}\n";
}

}  // namespace

TEST(DSL024, ARemoteIncludeIsReadNextToDirectories) {
    auto r = load("workspace {\n  include = [\"third_party/lib\", { url = \"https://example.com/pkgs/rev1.tar.gz\", sha256 = \"" + pkgsSha + "\" }]\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    const auto& inc = std::get<WorkspaceSettings>(r).include;
    ASSERT_EQ(inc.size(), 2u);
    EXPECT_FALSE(inc[0].IsRemote());
    EXPECT_EQ(inc[0].dir, "third_party/lib");
    EXPECT_TRUE(inc[1].IsRemote());
    EXPECT_EQ(inc[1].dir, "");
    EXPECT_EQ(inc[1].url, "https://example.com/pkgs/rev1.tar.gz");
    EXPECT_EQ(inc[1].sha256, pkgsSha);
    EXPECT_EQ(inc[1].pos.line, 2);
    EXPECT_EQ(inc[1].pos.col, 33);
}

TEST(DSL024, EveryArchiveExtensionIsAccepted) {
    for (const std::string url : {"https://example.com/a.tar", "https://example.com/a.tar.gz", "https://example.com/a.tgz", "https://example.com/a.zip",
                                  "https://example.com:8443/x/a.tar.gz?token=1#frag"}) {
        auto r = load(remoteInclude(url, pkgsSha));
        EXPECT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << url << ": " << std::get<Error>(r).String();
    }
}

TEST(DSL024, S04_AUrlThatIsntHttpsNamesTheFileAndLine) {
    auto e = err(remoteInclude("http://example.com/pkgs/rev1.tar.gz", pkgsSha));
    EXPECT_EQ(e.path, "jolt.workspace");
    EXPECT_EQ(e.pos.line, 3);
    EXPECT_NE(e.message.find("\"http://example.com/pkgs/rev1.tar.gz\""), std::string::npos) << e.message;
    EXPECT_NE(e.message.find("https://"), std::string::npos) << e.message;
}

TEST(DSL024, MalformedRemoteIncludesAreErrorsOnTheirLine) {
    struct Case {
        std::string entry, message;
    };
    const std::string url = "url = \"https://example.com/pkgs/rev1.tar.gz\"";
    for (const auto& c : std::vector<Case>{
             {"{ " + url + " }", "needs sha256"},
             {"{ sha256 = \"" + pkgsSha + "\" }", "needs url"},
             {"{ " + url + ", sha256 = \"" + pkgsSha.substr(1) + "\" }", "isn't 64 lower-case hexadecimal"},
             {"{ " + url + ", sha256 = \"9F86D081884C7D659A2FEAA0C55AD015A3BF4F1B2B0B822CD15D6C15B0F00A08\" }", "isn't 64 lower-case hexadecimal"},
             // A single compressed file isn't an archive.
             {"{ url = \"https://example.com/pkgs/rev1.xz\", sha256 = \"" + pkgsSha + "\" }",
              "doesn't name a .tar, .tar.gz, .tgz, .tar.xz, .txz, .tar.bz2, .tbz2, .tbz, .tar.zst, .tzst, .tar.lz4 or .zip archive"},
             {"{ url = \"https://example.com/pkgs/rev1.tar.lzma\", sha256 = \"" + pkgsSha + "\" }", "doesn't name a .tar"},
             {"{ url = \"https://example.com/\", sha256 = \"" + pkgsSha + "\" }", "doesn't name a .tar"},
             {"{ url = \"https:///pkgs/rev1.tar.gz\", sha256 = \"" + pkgsSha + "\" }", "isn't an absolute https:// URL"},
             {"{ url = \"pkgs/rev1.tar.gz\", sha256 = \"" + pkgsSha + "\" }", "isn't an absolute https:// URL"},
             {"{ " + url + ", sha256 = \"" + pkgsSha + "\", strip = 1 }", "unknown key \"strip\""},
             {"{ " + url + ", " + url + ", sha256 = \"" + pkgsSha + "\" }", "url only once"},
         }) {
        auto e = err("workspace {\n  default_config = linux-amd64-gcc\n  include        = [" + c.entry + "]\n}\n");
        EXPECT_EQ(e.path, "jolt.workspace") << c.entry;
        EXPECT_EQ(e.pos.line, 3) << c.entry;
        EXPECT_NE(e.message.find(c.message), std::string::npos) << c.entry << ": " << e.message;
    }
}

TEST(DSL024, TheArchivesFileNameIsTheLastSegmentOfTheUrlsPath) {
    EXPECT_EQ(RemoteIncludeFilename("https://example.com/pkgs/rev1.tar.gz"), "rev1.tar.gz");
    EXPECT_EQ(RemoteIncludeFilename("https://example.com/a.zip?x=/b.tar#c"), "a.zip");
    EXPECT_EQ(RemoteIncludeFilename("https://example.com"), "");
}

// An include entry's object form, with its namespace and tasks (DSL-030).
TEST(DSL030, AnIncludeEntrysObjectHoldsDirOrUrlWithNamespaceAndTasks) {
    auto r = load("workspace {\n  include = [\n    \"a\",\n    { dir = \"third_party/protobuf\", namespace = \"third_party.protobuf\", tasks = [\"protoc\", \"protobuf\"] },\n"
                  "    { dir = \"b\" },\n    { url = \"https://example.com/pkgs/rev1.tar.gz\", sha256 = \"" +
                  pkgsSha + "\", namespace = \"pkgs\" },\n  ]\n}\n");
    ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
    const auto& inc = std::get<WorkspaceSettings>(r).include;
    ASSERT_EQ(inc.size(), 4u);
    EXPECT_EQ(inc[0].dir, "a");
    EXPECT_FALSE(inc[0].has_namespace);
    EXPECT_FALSE(inc[0].tasks);
    EXPECT_EQ(inc[1].dir, "third_party/protobuf");
    EXPECT_EQ(inc[1].pos.line, 4);
    EXPECT_TRUE(inc[1].has_namespace);
    EXPECT_EQ(inc[1].namespace_, "third_party.protobuf");
    ASSERT_TRUE(inc[1].tasks);
    EXPECT_EQ(*inc[1].tasks, (std::vector<std::string>{"protoc", "protobuf"}));
    // { dir = "b" } is the same as "b".
    EXPECT_EQ(inc[2].dir, "b");
    EXPECT_FALSE(inc[2].IsRemote());
    EXPECT_FALSE(inc[2].has_namespace);
    EXPECT_FALSE(inc[2].tasks);
    EXPECT_TRUE(inc[3].IsRemote());
    EXPECT_EQ(inc[3].namespace_, "pkgs");
    EXPECT_FALSE(CheckNamespace("jolt.workspace", inc[1]));
    EXPECT_FALSE(CheckNamespace("jolt.workspace", inc[0]));
}

TEST(DSL030, AnInvalidObjectIsAnErrorOnItsLine) {
    struct Case {
        std::string entry, message;
    };
    const std::string remote = "url = \"https://example.com/pkgs/rev1.tar.gz\", sha256 = \"" + pkgsSha + "\"";
    for (const auto& c : std::vector<Case>{
             {"{ dir = \"a\", " + remote + " }", "dir or url, not both"},
             {"{ namespace = \"pb\" }", "needs dir"},
             {"{ dir = \"a\", strip = 1 }", "unknown key \"strip\""},
             {"{ dir = \"a\", sha256 = \"" + pkgsSha + "\" }", "unknown key \"sha256\""},
             {"{ dir = \"a\", dir = \"b\" }", "dir only once"},
             {"{ dir = \"a\", tasks = \"protoc\" }", ""},
         }) {
        auto e = err("workspace {\n  default_config = linux-amd64-gcc\n  include        = [" + c.entry + "]\n}\n");
        EXPECT_EQ(e.path, "jolt.workspace") << c.entry;
        EXPECT_EQ(e.pos.line, 3) << c.entry;
        EXPECT_NE(e.message.find(c.message), std::string::npos) << c.entry << ": " << e.message;
    }
}

// Rule 2: a namespace breaking DSL-004's rule for a part.
TEST(DSL030, S05_ANamespaceThatBreaksTheNamingRuleNamesItsPartAndLine) {
    for (const auto& [ns, part] : std::vector<std::pair<std::string, std::string>>{
             {"third-party", "\"third-party\""}, {"a..b", "an empty part"}, {"a.1b", "\"1b\""}, {"", "an empty part"}}) {
        auto r = load("workspace {\n  default_config = linux-amd64-gcc\n  include        = [{ dir = \"third_party/protobuf\", namespace = \"" + ns + "\" }]\n}\n");
        ASSERT_TRUE(std::holds_alternative<WorkspaceSettings>(r)) << std::get<Error>(r).String();
        auto e = CheckNamespace("jolt.workspace", std::get<WorkspaceSettings>(r).include.at(0));
        ASSERT_TRUE(e) << ns;
        EXPECT_EQ(e->path, "jolt.workspace");
        EXPECT_EQ(e->pos.line, 3);
        EXPECT_NE(e->message.find("the namespace \"" + ns + "\""), std::string::npos) << e->message;
        EXPECT_NE(e->message.find(part), std::string::npos) << e->message;
    }
}

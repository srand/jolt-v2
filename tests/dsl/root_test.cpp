// Tests of a configuration's root = task <task>[@<config>] (SANDBOX-008,
// DSL-005): what it names, and the errors of rule 1 that jolt.workspace
// alone shows.
#include "dsl/config.hpp"
#include "dsl/parser.hpp"

#include <gtest/gtest.h>

using namespace jolt::dsl;

namespace {

using ConfigMap = std::map<std::string, Config>;

std::variant<ConfigMap, Error> configs(const std::string& text) {
    auto r = Parse(SourceFile{"jolt.workspace", text, FileKind::workspace});
    if (r.error) return *r.error;
    return LoadConfigs(*r.file);
}

std::string err(const std::variant<ConfigMap, Error>& r) {
    if (!std::holds_alternative<Error>(r)) {
        ADD_FAILURE() << "expected an error";
        return {};
    }
    return std::get<Error>(r).String();
}

std::string config(const std::string& name, const std::string& root) {
    return "config " + name + " {\n  os = \"linux\"\n  arch = \"amd64\"\n  toolchain = \"gcc\"\n" + (root.empty() ? "" : "  root = " + root + "\n") + "}\n";
}

}  // namespace

// root = task <task> names the task, built in host; with @<config>, in
// that configuration (rule 1).
TEST(SANDBOX008, RootNamesATaskBuiltInHostOrTheConfigurationAfterIt) {
    auto r = configs(config("py-env", "task py.env") + config("cross", "task py.env@linux-amd64-gcc") + config("linux-amd64-gcc", ""));
    ASSERT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
    const auto& c = std::get<ConfigMap>(r);
    ASSERT_TRUE(c.at("py-env").root);
    EXPECT_EQ(c.at("py-env").root->task, "py.env");
    EXPECT_EQ(c.at("py-env").root->config, "host");
    EXPECT_EQ(c.at("py-env").root->pos.line, 5);
    ASSERT_TRUE(c.at("cross").root);
    EXPECT_EQ(c.at("cross").root->task, "py.env");
    EXPECT_EQ(c.at("cross").root->config, "linux-amd64-gcc");
    EXPECT_FALSE(c.at("linux-amd64-gcc").root);
    // Recipes read it as config.root (DSL-005).
    EXPECT_EQ(c.at("cross").attrs.at("root").String(), "task py.env@linux-amd64-gcc");
}

TEST(SANDBOX008, RootIsATaskNotAString) {
    auto e = err(configs(config("py-env", "\"py.env\"")));
    EXPECT_NE(e.find("jolt.workspace:5:"), std::string::npos) << e;
    EXPECT_NE(e.find("\"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("root = task <task>[@<config>]"), std::string::npos) << e;
    e = err(configs(config("py-env", "host.python3")));
    EXPECT_NE(e.find("root = task <task>[@<config>]"), std::string::npos) << e;
}

TEST(SANDBOX008, ARootBuiltInAConfigurationThatIsntDefinedIsAnError) {
    auto e = err(configs(config("py-env", "task py.env@nowhere")));
    EXPECT_NE(e.find("\"py-env\""), std::string::npos) << e;
    EXPECT_NE(e.find("no configuration named \"nowhere\""), std::string::npos) << e;
}

TEST(SANDBOX008, ARootBuiltInItsOwnConfigurationIsACycle) {
    auto e = err(configs(config("py-env", "task py.env@py-env")));
    EXPECT_NE(e.find("form a cycle"), std::string::npos) << e;
    EXPECT_NE(e.find("\"py-env\", whose root task is built in \"py-env\""), std::string::npos) << e;
}

// Rule 1: the error names the configurations in the cycle.
TEST(SANDBOX008, ACycleThroughOtherRootsNamesEveryConfiguration) {
    auto e = err(configs(config("a", "task x@b") + config("b", "task y@c") + config("c", "task z@a")));
    EXPECT_NE(e.find("form a cycle"), std::string::npos) << e;
    for (const char* n : {"\"a\"", "\"b\"", "\"c\""}) EXPECT_NE(e.find(n), std::string::npos) << e;
    // A chain that ends in host, or in a configuration without a root, is fine.
    auto r = configs(config("a", "task x@b") + config("b", "task y") + config("c", "task z@b"));
    EXPECT_TRUE(std::holds_alternative<ConfigMap>(r)) << err(r);
}

TEST(SANDBOX008, ARootCantBeBuiltAtExec) {
    auto e = err(configs(config("py-env", "task py.env@exec")));
    EXPECT_NE(e.find("@exec"), std::string::npos) << e;
}

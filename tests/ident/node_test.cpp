// Unit tests of a node toolchain found outside Nix (NODE-001 rule 1).
#include "ident/node.hpp"

#include "sandbox/helper.hpp"

#include <gtest/gtest.h>

#include <gopp/os.hpp>

#include <algorithm>
#include <string>
#include <variant>
#include <vector>

using namespace jolt::ident;
using jolt::testing::Join;
using jolt::testing::WriteFile;

// SANDBOX-001 rule 3: a job may read all that its identity covers, npm's
// package directory and node's headers both.
TEST(NODE001, AJobReadsNodeNpmsPackageAndTheHeaders) {
    auto [home, ok] = gopp::os::LookupEnv("HOME");
    const std::string base = Join(ok ? std::string(home.view()) : ".", ".cache", "jolt-tests", "nodeid-" + std::to_string(gopp::os::Getpid()));
    const std::string prefix = Join(base, "node"), node = Join(prefix, "bin/node"), npm = Join(prefix, "lib/node_modules/npm"),
                      headers = Join(prefix, "include/node");
    WriteFile(node, "node\n");
    WriteFile(Join(npm, "package.json"), "{}\n");
    WriteFile(Join(npm, "bin/npm-cli.js"), "//\n");
    WriteFile(Join(headers, "node.h"), "#pragma once\n");
    jolt::testing::MkdirAll(Join(base, "ws"));
    WorkspaceIndex index(Join(base, "ws"), Join(base, "index"));
    std::vector<std::string> dirs;
    auto id = NodeIdentity("22.11.0", node, npm, prefix, index, &dirs);
    ASSERT_TRUE(std::holds_alternative<Digest>(id)) << std::get<std::string>(id);
    for (const auto& want : {node, npm, headers}) EXPECT_NE(std::find(dirs.begin(), dirs.end(), want), dirs.end()) << want;
    jolt::testing::RemoveAll(base);
}

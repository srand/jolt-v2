// The primitives of the npm rules rule.npm.run and rule.npm.test (NODE-001
// to NODE-003): npm.packages, which Jolt performs itself (npm.hpp);
// npm.install, which installs a package's dependencies with npm ci
// --offline from the npm cache of the packages artifact; npm.run, which
// runs a script of package.json; npm.test, which runs its tests and has the
// test framework write a JUnit report; and npm.report, which Jolt runs
// itself, merging the reports of the npm.test jobs into the task's report,
// as googletest.report does (CXX-008).
//
// npm.install, npm.run and npm.test run in the job's sandbox through Jolt's
// npm helper: this executable, at HelperPath, which answers under that name
// (ProgramMain). It copies what npm reads into a directory of the job's own,
// with the node_modules directories of the modules artifact, runs the node
// toolchain's npm with its node first on PATH and without network, and
// collects what the job publishes.
#pragma once

#include "cxx/primitives.hpp"
#include "dsl/rules.hpp"

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace jolt::node {

// npm.packages, npm.install, npm.run, npm.test or npm.report.
bool IsPrimitive(const std::string& kind);

// Whether a job of the kind runs the node toolchain: npm.install, npm.run
// and npm.test.
bool RunsNode(const std::string& kind);

// Whether a job runs packages' install scripts: an npm.install job with
// install_scripts (NODE-001 rule 8), which uses the configuration's C/C++
// toolchain.
bool RunsInstallScripts(const dsl::DeclaredJob& job);

// The fields of a kind of IsPrimitive.
const std::vector<cxx::FieldDecl>& Fields(const std::string& kind);

// The command of a job of the kind; an error names the task and what is
// wrong. npm.packages runs no command: its input is dir's package-lock.json
// and its output the npm cache.
std::variant<cxx::Command, std::string> Translate(const std::string& kind, const cxx::FieldValues& fields, const cxx::Context& ctx);

// The fields the client sets on a job that runs node when the node
// toolchain's definition sets task (NODE-001 rule 2): node and npm's
// package directory in the outputs of the task's jobs.
inline constexpr const char* TaskNodeField = "jolt.node";
inline constexpr const char* TaskNpmField = "jolt.npm";

// The output directory of an npm.packages job, the npm cache.
inline constexpr const char* CacheDir = "npm-cache";

// The field of an npm.packages job that the client sets when it declares
// the job: the value of its npm_config_registry (NODE-001 rule 4).
inline constexpr const char* RegistryField = "registry";

// Where the helper is in a job's sandbox, and the placeholders the
// executor fills in for a job that runs the node toolchain: the helper,
// node, npm's package directory and node's prefix (the directory above
// node's bin directory, which holds include/node).
inline constexpr const char* HelperPath = "/jolt/npm/bin/jolt-npm";
inline constexpr const char* HelperPlaceholder = "npm.helper";
inline constexpr const char* NodePlaceholder = "node.exe";
inline constexpr const char* NpmPlaceholder = "npm.dir";
inline constexpr const char* PrefixPlaceholder = "node.prefix";

// The files Jolt writes into a job's ${tmp}: the files it copies, one
// "<path relative to dir>\t<path>" per line.
inline constexpr const char* FilesFile = "jolt-npm-files";

// The text in test_args and the values of test_env that an npm.test job
// replaces with the path of its JUnit report (NODE-003 rule 3).
inline constexpr const char* JunitText = "${junit}";

// Why an npm.install, npm.run or npm.test job whose helper exited with
// exit_code failed: the helper's own error, npm's output, or for npm.test
// the failed tests its report names (NODE-003 rule 4).
std::string Failure(const dsl::DeclaredJob& job, int exit_code, const std::optional<std::string>& report, const std::string& output);

// The error of an npm.test job whose script exited with 0 without writing
// its report (NODE-003 rule 3), naming the path and test_args.
std::string MissingReport(const dsl::DeclaredJob& job);

// A JUnit report with every testcase in a testsuite: those directly in
// testsuites, as node --test writes them, go into a testsuite named suite;
// a report that has none is returned as it is.
std::string NormalizeReport(const std::string& xml, const std::string& suite);

// The helper's main, when this executable is started as jolt-npm; nothing
// otherwise.
std::optional<int> ProgramMain(int argc, char** argv);

}  // namespace jolt::node

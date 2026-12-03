// The reports of rule.rust.test (RUST-002): cargo test's output, with
// libtest's lines, converted into the packages and tests of a JUnit XML
// report in the format of rule.go.test's and rule.googletest.run's
// (golang::JUnit, CXX-007), so that rust.report merges them alike.
#pragma once

#include "golang/report.hpp"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace jolt::rust {

// What a test binary of cargo test's output belongs to.
struct TestBinaries {
    // A test executable's file name (as cargo test --no-run reports it,
    // parse-1a2b3c4d) -> its package's name.
    std::map<std::string, std::string> executables;
    // A library crate's name (with "_" for "-"), as "Doc-tests <crate>"
    // names it -> its package's name.
    std::map<std::string, std::string> libraries;
};

// The packages and tests of cargo test's output, stdout and stderr
// together, in their order (RUST-002 rule 3): each "Running <source>
// (<executable>)" line starts a test binary of the package its executable
// belongs to, and "Doc-tests <crate>" the documentation tests of a
// library. Each line "test <name> ... ok|FAILED|ignored" is a test case,
// named <crate>::<name> (the crate is the binary's, its file name without
// the hash; documentation tests keep libtest's name, which names their
// source); a failed test's "---- <name> stdout ----" section is its
// output. A binary that prints no "running <n> tests" line has a custom
// harness (harness = false) and is one test case named after it, failed
// when cargo says the binary failed. A package's action is fail when one of
// its tests failed, pass otherwise.
std::vector<golang::PackageResult> ParseCargoTest(std::string_view output, const TestBinaries& binaries);

// The crate of an executable's file name: parse-1a2b3c4d is parse.
std::string CrateOfExecutable(const std::string& file_name);

}  // namespace jolt::rust

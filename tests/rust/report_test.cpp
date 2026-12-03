// Unit tests of the reports of rule.rust.test (RUST-002): cargo test's
// output converted into packages and test cases, and their JUnit report.
#include "rust/report.hpp"

#include "golang/primitives.hpp"

#include <gtest/gtest.h>

using namespace jolt::rust;

namespace {

TestBinaries binaries() {
    TestBinaries b;
    b.executables = {{"parse-0123abcd", "parse"}, {"store-4567ef01", "store"}, {"custom-89ab0011", "store"}};
    b.libraries = {{"parse", "parse"}, {"store", "store"}};
    return b;
}

const char* output = R"(    Finished `test` profile [unoptimized + debuginfo] target(s) in 0.01s
     Running unittests src/lib.rs (/tmp/x/target/x86_64-unknown-linux-gnu/debug/deps/parse-0123abcd)

running 3 tests
test tests::other ... ok
test tests::escape ... FAILED
test tests::slow ... ignored, takes a minute

failures:

---- tests::escape stdout ----

thread 'tests::escape' panicked at src/lib.rs:9:5:
bad escape

failures:
    tests::escape

test result: FAILED. 1 passed; 1 failed; 1 ignored; 0 measured; 0 filtered out; finished in 0.00s

error: test failed, to rerun pass `-p parse --lib`
     Running unittests src/lib.rs (/tmp/x/target/x86_64-unknown-linux-gnu/debug/deps/store-4567ef01)

running 1 test
test tests::put ... ok

test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.00s

     Running tests/custom.rs (/tmp/x/target/x86_64-unknown-linux-gnu/debug/deps/custom-89ab0011)
custom harness says hello
error: test failed, to rerun pass `-p store --test custom`
   Doc-tests store

running 1 test
test src/lib.rs - put (line 3) ... ok

test result: ok. 1 passed; 0 failed; 0 ignored; 0 measured; 0 filtered out; finished in 0.00s

error: 2 targets failed:
    `-p parse --lib`
    `-p store --test custom`
)";

}  // namespace

TEST(RUST002, S01_EachLibtestLineIsATestCaseOfItsPackage) {
    auto packages = ParseCargoTest(output, binaries());
    ASSERT_EQ(packages.size(), 2u);
    EXPECT_EQ(packages[0].name, "parse");
    ASSERT_EQ(packages[0].tests.size(), 3u);
    EXPECT_EQ(packages[0].tests[0].name, "parse::tests::other");
    EXPECT_EQ(packages[0].tests[0].action, "pass");
    EXPECT_EQ(packages[0].tests[1].name, "parse::tests::escape");
    EXPECT_EQ(packages[0].tests[1].action, "fail");
    EXPECT_EQ(packages[0].tests[2].action, "skip");
    EXPECT_EQ(packages[0].tests[2].output, "takes a minute");
    EXPECT_EQ(packages[0].action, "fail");
    // A failed test's section of the output is its failure message.
    EXPECT_NE(packages[0].tests[1].output.find("bad escape"), std::string::npos) << packages[0].tests[1].output;
    EXPECT_EQ(packages[0].tests[1].output.find("failures:"), std::string::npos) << packages[0].tests[1].output;

    EXPECT_EQ(packages[1].name, "store");
    ASSERT_EQ(packages[1].tests.size(), 3u);
    EXPECT_EQ(packages[1].tests[0].name, "store::tests::put");
    // A test binary with a custom harness is one test case named after it.
    EXPECT_EQ(packages[1].tests[1].name, "custom");
    EXPECT_EQ(packages[1].tests[1].action, "fail");
    EXPECT_NE(packages[1].tests[1].output.find("custom harness says hello"), std::string::npos);
    // Documentation tests keep libtest's name, which names their source.
    EXPECT_EQ(packages[1].tests[2].name, "src/lib.rs - put (line 3)");
    EXPECT_EQ(packages[1].tests[2].action, "pass");
}

TEST(RUST002, S03_TheReportNamesTheFailedTestForTheBuildsError) {
    auto packages = ParseCargoTest(output, binaries());
    std::string xml = jolt::golang::JUnit(packages);
    EXPECT_NE(xml.find("<testsuite name=\"parse\""), std::string::npos) << xml;
    EXPECT_NE(xml.find("<testcase name=\"parse::tests::escape\" classname=\"parse\""), std::string::npos) << xml;
    std::string why = jolt::golang::TestFailure("cargo test", 101, xml);
    EXPECT_NE(why.find("cargo test failed: parse: parse::tests::escape"), std::string::npos) << why;
    EXPECT_NE(why.find("store: custom"), std::string::npos) << why;
}

TEST(RUST002, ACustomHarnessThatPassesIsAPassedCase) {
    auto packages = ParseCargoTest("     Running tests/custom.rs (target/debug/deps/custom-89ab0011)\nall fine\n", binaries());
    ASSERT_EQ(packages.size(), 1u);
    ASSERT_EQ(packages[0].tests.size(), 1u);
    EXPECT_EQ(packages[0].tests[0].action, "pass");
    EXPECT_EQ(packages[0].action, "pass");
}

TEST(RUST002, TheCrateOfAnExecutable) {
    EXPECT_EQ(CrateOfExecutable("parse-0123abcd"), "parse");
    EXPECT_EQ(CrateOfExecutable("my-tool-0123abcd.exe"), "my-tool");
    EXPECT_EQ(CrateOfExecutable("plain"), "plain");
}

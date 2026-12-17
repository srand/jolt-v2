@COVERAGE-001
Feature: Measure the code coverage of C/C++, Go and Rust tests in a coverage configuration and publish it as an HTML report, per test task and merged with rule.coverage.report
  As a developer or CI pipeline
  I want a configuration that builds and runs the tests with coverage, and an HTML report of what they ran
  So that I see which lines, functions and branches of the workspace's own code the tests leave untested

  Background:
    Given "jolt.build" contains:
      """
      preset coverage {
        cxx.coverage     = true
        go.coverage      = true
        rust.coverage    = true
        cxx.optimize     = "none"
        coverage.exclude = ["tests/**"]
      }

      task lib {
        use rule.cxx.library
        cxx.sources = ["src/parser.cpp", "src/lexer.cpp"]
      }

      task lib.tests {
        requires = [lib]
        use rule.cxx.executable
        cxx.sources = ["tests/parser_test.cpp", "tests/lexer_test.cpp"]
      }

      task unittests {
        requires = [lib.tests]
        use rule.googletest.run
      }
      """
    And "jolt.workspace" defines the configurations "linux-amd64-gcc" and "linux-amd64-clang", and "linux-amd64-gcc-cov" and "linux-amd64-clang-cov", which are equal to them except for the line use preset.coverage
    And the tests of "lib.tests" call 3 of the 4 functions of "src/parser.cpp" and none of "src/lexer.cpp"

  @COVERAGE-001-S01
  Scenario: A coverage configuration instruments the C/C++ tasks and publishes the test task's HTML report
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then every compile and link of "lib" and "lib.tests" runs g++ with --coverage and -O0
    And the coverage artifact of "unittests" holds "html/index.html"
    And "html/index.html" lists "src/lexer.cpp" and "src/parser.cpp", with "src/parser.cpp" at 3 of 4 functions, 75.0 %
    And "html/index.html" lists no file under "tests/"
    And the build succeeds

  @COVERAGE-001-S02
  Scenario: A file's page shows each line's hit count and marks what didn't run
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then "html/files/src/parser.cpp.html" shows every executable line of "src/parser.cpp" with its hit count
    And the lines of the function that no test calls show 0 and are marked as not covered
    And a line with an if whose else no test takes is marked 1/2 for its branches

  @COVERAGE-001-S03
  Scenario: With clang the compiles use clang's instrumentation and the report has the same files
    When the user runs "jolt build unittests@linux-amd64-clang-cov"
    Then every compile of "lib" runs clang++ with -fprofile-instr-generate -fcoverage-mapping
    And "html/index.html" lists "src/lexer.cpp" and "src/parser.cpp", with "src/parser.cpp" at 3 of 4 functions, 75.0 %

  @COVERAGE-001-S04
  Scenario: Without the preset nothing is instrumented and there is no coverage artifact
    When the user runs "jolt build unittests@linux-amd64-gcc"
    Then no compile or link runs with --coverage
    And no coverage.report job runs, and "unittests" has no coverage artifact

  @COVERAGE-001-S05
  Scenario: The coverage data of every suite job are merged into one report
    Given "unittests" also sets googletest.parallel = true
    And the suites "Parser" and "Lexer" of "lib.tests" each call the function "parse_number" of "src/parser.cpp" once
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then the two googletest.suite jobs each collect coverage data, and one coverage.report job merges them
    And the page of "src/parser.cpp" shows a call count of 2 for "parse_number"

  @COVERAGE-001-S06
  Scenario: Go tests measure every package of the module, without branches
    Given the task "go.tests" uses rule.go.test for a module with the packages "./parse" and "./cmd/tool", and only "./cmd/tool" has tests
    When the user runs "jolt build go.tests@linux-amd64-gcc-cov"
    Then go test runs with -cover, -covermode=count and -coverpkg naming both packages
    And the coverage artifact of "go.tests" lists the .go files of "parse" and "cmd/tool" with their lines and functions
    And every file and the totals show – for branches

  @COVERAGE-001-S07
  Scenario: Rust tests are instrumented with -C instrument-coverage and measured with the toolchain's llvm-tools
    Given the task "rust.tests" uses rule.rust.test for a Cargo workspace with the package "parser"
    When the user runs "jolt build rust.tests@linux-amd64-gcc-cov"
    Then cargo test runs with -C instrument-coverage in RUSTFLAGS
    And the coverage artifact of "rust.tests" lists "parser/src/lib.rs" and no file of a crate from Cargo.lock
    And every file shows – for branches

  @COVERAGE-001-S08
  Scenario: rule.coverage.report merges the coverage of several test tasks
    Given "go.tests" and "rust.tests" are defined as in the scenarios above
    And "jolt.build" also contains:
      """
      task coverage {
        requires = [unittests, go.tests, rust.tests]
        use rule.coverage.report
      }
      """
    When the user runs "jolt build coverage@linux-amd64-gcc-cov"
    Then its coverage.report job merges the coverage artifacts of "unittests", "go.tests" and "rust.tests"
    And its "html/index.html" lists the C++, Go and Rust files that the three test tasks' reports list, with totals over all of them

  @COVERAGE-001-S09
  Scenario: Files of included workspaces, generated sources and system headers aren't listed
    Given "lib" also compiles "gen/version.cpp", generated by an earlier rule into the output directory
    And "lib" requires "zlib" of the included workspace "third_party/zlib", which is built with cxx.coverage = true
    And "src/parser.cpp" includes <vector> from the toolchain
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then "html/index.html" lists no file under "third_party/zlib", no generated file and no header of the toolchain

  @COVERAGE-001-S10
  Scenario: A repeated coverage build is found in the cache and its report is the same
    Given "jolt build unittests@linux-amd64-gcc-cov" has succeeded
    When the user runs "jolt build unittests@linux-amd64-gcc-cov" again
    Then no compile, link, googletest.run or coverage.report job runs
    And the files of the coverage artifact are byte-identical to those of the first build

  @COVERAGE-001-S11
  Scenario: A failed test publishes no coverage report
    Given a test of "lib.tests" fails
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then the googletest.run job fails and the build's error names "unittests", "lib.tests" and the failed test
    And no coverage.report job runs, and no coverage artifact of "unittests" is published

  @COVERAGE-001-S12
  Scenario: Coverage with msvc is an evaluation error
    Given the configuration "windows-amd64-msvc-cov" uses the toolchain msvc and use preset.coverage
    When the user runs "jolt build unittests@windows-amd64-msvc-cov"
    Then evaluation fails with an error naming "lib", the toolchain msvc and saying msvc has no coverage support in Jolt
    And no job runs

  @COVERAGE-001-S13
  Scenario: Running an uninstrumented program with coverage fails its job
    Given "lib.tests" sets cxx.coverage = false and "lib" sets cxx.coverage = false
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then the googletest.run job fails with an error naming "unittests", "lib.tests" and cxx.coverage

  @COVERAGE-001-S14
  Scenario: An uninstrumented program links an instrumented library
    Given "lib.tests" sets cxx.coverage = false
    When the user runs "jolt build unittests@linux-amd64-gcc-cov"
    Then the compiles of "lib.tests" run without --coverage, and its link links gcc's coverage runtime
    And "html/index.html" lists "src/parser.cpp" and "src/lexer.cpp" and no file of "lib.tests"

  @COVERAGE-001-S15
  Scenario: A rust toolchain without llvm-tools is an evaluation error
    Given the rust toolchain's sysroot has no llvm-profdata and llvm-cov
    When the user runs "jolt build rust.tests@linux-amd64-gcc-cov"
    Then evaluation fails with an error naming the rust toolchain, llvm-profdata, llvm-cov and the llvm-tools component

  @COVERAGE-001-S16
  Scenario: rule.coverage.report without coverage data is an evaluation error
    Given the task "coverage" of COVERAGE-001-S08
    When the user runs "jolt build coverage@linux-amd64-gcc"
    Then evaluation fails with an error naming "coverage", the configuration "linux-amd64-gcc" and cxx.coverage, go.coverage and rust.coverage

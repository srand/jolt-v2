@LINT-001
Feature: Check or format-check files with a linter or formatter using rule.lint
  As a developer or CI pipeline
  I want any linter or formatter run over a task's files as cached jobs
  So that every failing file is named in one build and a clean file isn't checked again

  Background:
    Given "scripts/a.sh", "scripts/b.sh" and "scripts/c.sh" are shell scripts, and "src/parse.cpp" and "src/lex.cpp" are C++ sources
    And "src/.clang-format" holds "BasedOnStyle: LLVM"
    And "jolt.build" contains:
      """
      task lint.sh {
        use rule.lint {
          use preset.lint.shellcheck
          files = glob("scripts/*.sh")
        }
      }
      task format.cxx {
        use rule.lint {
          use preset.lint.clang_format
          files = glob("src/*.cpp")
        }
      }
      """

  @LINT-001-S01
  Scenario: A linter's finding fails the file's job and shows its file and line
    Given line 12 of "scripts/b.sh" holds "echo $1" without quotes
    When the user runs "jolt build lint.sh"
    Then the lint.run job "scripts/b.sh" fails, and its line is followed by shellcheck's "scripts/b.sh:12:6: note: Double quote to prevent globbing and word splitting. [SC2086]"
    And the build's error names "lint.sh" and "scripts/b.sh"

  @LINT-001-S02
  Scenario: Clean files are found in the cache
    Given "jolt build lint.sh" succeeded
    When the user runs "jolt build lint.sh" again
    Then no lint.run job runs shellcheck, and the lint artifact holds "scripts/a.sh.lint", "scripts/b.sh.lint" and "scripts/c.sh.lint"

  @LINT-001-S03
  Scenario: A changed file runs only its own job again
    Given "jolt build lint.sh" succeeded
    And "scripts/c.sh" was edited
    When the user runs "jolt build lint.sh"
    Then only the lint.run job "scripts/c.sh" runs shellcheck

  @LINT-001-S04
  Scenario: Every failing file is named in one build
    Given "scripts/a.sh" and "scripts/c.sh" each have a shellcheck finding
    When the user runs "jolt build lint.sh"
    Then the lint.run jobs of all three files run, and the build's error names "scripts/a.sh" and "scripts/c.sh" once each
    And ".jolt/out/linux-amd64-gcc/lint.sh/junit/lint.sh.xml" holds three testcases, of which "scripts/a.sh" and "scripts/c.sh" have a failure

  @LINT-001-S05
  Scenario: A file that isn't formatted fails with a unified diff
    Given "src/parse.cpp" has five lines, the third of which is "int  x;", which clang-format writes as "int x;"
    When the user runs "jolt build format.cxx"
    Then the lint.run job "src/parse.cpp" fails, and its output holds "--- a/src/parse.cpp", "+++ b/src/parse.cpp", a hunk "@@ -1,5 +1,5 @@", "-int  x;" and "+int x;"
    And ".jolt/out/linux-amd64-gcc/format.cxx/formatted/src/parse.cpp" holds the formatted file, and "src/parse.cpp" in the workspace is unchanged

  @LINT-001-S06
  Scenario: Editing a configuration file found in a parent directory checks the files again
    Given "jolt build format.cxx" succeeded
    And "src/.clang-format" now holds "BasedOnStyle: Google"
    When the user runs "jolt build format.cxx"
    Then the lint.run jobs "src/parse.cpp" and "src/lex.cpp" run clang-format again

  @LINT-001-S07
  Scenario: Files are checked in batches for a tool that starts slowly
    Given "big/" holds 20 Python files, and the task "lint.py" uses rule.lint with preset.lint.ruff_check, files = glob("big/*.py") and batch = 8
    When the user runs "jolt build lint.py"
    Then three lint.run jobs run ruff, on 8, 8 and 4 files, each once with its files appended after "check --no-cache --output-format=concise"

  @LINT-001-S08
  Scenario: A formatter reads the file from its standard input
    Given the task "format.py" uses rule.lint with preset.lint.ruff_format and files = ["tools/gen.py"]
    When the user runs "jolt build format.py"
    Then the lint.run job runs "ruff format --no-cache --stdin-filename tools/gen.py" in the workspace root with the content of "tools/gen.py" on its standard input

  @LINT-001-S09
  Scenario: A successful run publishes a JUnit report with one testcase per file
    When the user runs "jolt build lint.sh"
    Then the report artifact of "lint.sh" holds "lint.sh.xml" with the testcases "scripts/a.sh", "scripts/b.sh" and "scripts/c.sh" of classname "lint.check", none failed

  @LINT-001-S10
  Scenario: The tool is a program that a task builds
    Given the task "checker" builds the executable "checker" with rule.cxx.executable, and the task "lint.cfg" uses rule.lint with program = task checker@exec and files = glob("conf/*.ini")
    When the user runs "jolt build lint.cfg"
    Then the lint.run jobs wait for the link of "checker" and run it on each file, and their fingerprints change when "checker" is rebuilt with other sources

  @LINT-001-S11
  Scenario: A file placeholder inside an argument with batches is an evaluation error
    Given the task "lint.sh" also sets lint.batch = 4 and lint.args = ["--source-path=\${file}"]
    When the user runs "jolt build lint.sh"
    Then the build fails with an evaluation error naming "lint.sh", the element "--source-path=${file}" and its location

  @LINT-001-S12
  Scenario: Replacing the tool checks the files again
    Given "jolt build lint.sh" succeeded
    And the shellcheck on PATH was replaced by another version
    When the user runs "jolt build lint.sh"
    Then every lint.run job of "lint.sh" runs shellcheck again

@DSL-031
Feature: Declare one job per file that an earlier job of the rule writes into an output directory, with outputs("<dir>/<pattern>")
  As a rule author
  I want one job per part of the work that a program finds when it runs
  So that a test framework's suites run as separate, separately cached jobs

  Background:
    Given "rules/suites.rules" defines a rule "suites.run" with a job that runs the test program's listing and writes one file per suite into "suites/", each holding the suite's test cases
    And for each f in outputs("suites/*.txt") it declares a job with inputs [f] that runs the program on the test cases in f and writes f.stem + ".xml"
    And "unittests" uses rule.suites.run with a program whose suites are "Parser" and "Lexer"

  @DSL-031-S01
  Scenario: One job is created per listed file
    When the user runs "jolt build unittests"
    Then the listing job runs, and then two jobs run, one with "suites/Lexer.txt" and one with "suites/Parser.txt"
    And the task's report artifact holds "Lexer.xml" and "Parser.xml"

  @DSL-031-S02
  Scenario: A cached listing creates the same jobs without running
    Given "jolt build unittests" succeeded
    When the user runs "jolt build unittests" again
    Then the listing job and both created jobs are cache hits

  @DSL-031-S03
  Scenario: A changed suite reruns only its job
    Given "jolt build unittests" succeeded
    When a test case is added to the suite "Parser" and the program is rebuilt
    Then the listing job runs, the job of "suites/Parser.txt" runs, and the job of "suites/Lexer.txt" is a cache hit

  @DSL-031-S04
  Scenario: A failed listing creates nothing
    Given the program's listing exits with status 1
    When the user runs "jolt build unittests"
    Then the build fails naming the listing job, and no job is created

  @DSL-031-S05
  Scenario: A pattern outside a for each is an error
    Given line 7 of "rules/suites.rules" assigns outputs("suites/*.txt") to a job's inputs
    When the user runs "jolt build unittests"
    Then the build fails with an evaluation error naming "rules/suites.rules" line 7

  @DSL-031-S06
  Scenario: An export inside the created block is an error
    Given the body of the for each over outputs("suites/*.txt") holds an export block on line 12
    When the user runs "jolt build unittests"
    Then the build fails with an evaluation error naming "rules/suites.rules" line 12

  @DSL-031-S07
  Scenario: A file name outside the allowed characters fails the listing
    Given the listing writes "suites/Parser Tests.txt"
    When the user runs "jolt build unittests"
    Then the listing job fails with an error naming "suites/Parser Tests.txt"

  @DSL-031-S08
  Scenario: A merge job waits for the created jobs
    Given the rule also declares a job with after_failure = true that reads outputs(".xml") and writes "merged.xml"
    When the user runs "jolt build unittests"
    Then the merge job runs after both created jobs, and "merged.xml" holds the test cases of "Parser" and "Lexer"

  @DSL-031-S09
  Scenario: A created job's output can be requested
    Given "jolt build unittests" succeeded
    When the user runs "jolt build unittests:Parser.xml"
    Then only the job created from "suites/Parser.txt" is needed, and it is a cache hit

  @DSL-031-S10
  Scenario: On a cluster the client creates the jobs from the listing's file names
    Given a cluster with two workers
    When the user runs "jolt build --remote unittests"
    Then the listing job runs on a worker, and the created jobs run on the workers with their suite files staged as inputs

  @DSL-031-S11
  Scenario: A pattern that doesn't start with an output directory is an error
    Given line 9 of "rules/suites.rules" has for each f in outputs("*.txt")
    When the user runs "jolt build unittests"
    Then the build fails with an evaluation error naming "*.txt", "rules/suites.rules" line 9, and saying the pattern must start with an output directory

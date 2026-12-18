@JAVA-004
Feature: Run Java tests on the JUnit Platform with rule.java.test, in one job or one job per test class, and publish a JUnit report
  As a developer of Java code
  I want my JUnit tests run in Jolt's sandbox, cached and optionally one job per test class
  So that unchanged tests aren't run again and I get one JUnit report like the other test rules

  Background:
    Given the configuration "linux-amd64" names the toolchain jdk21, whose lock holds "org.junit.platform:junit-platform-console-standalone" 1.11.3
    And "text/jolt.build" has a task "text.test" that requires "text" and uses rule.java.test with sources ["test/WordsTest.java", "test/SplitTest.java"]
    And "WordsTest" has the tests "counts" and "empty", the latter tagged "fast", and "SplitTest" has the test "commas"

  @JAVA-004-S01
  Scenario: The tests run in one job and give one report
    When the user runs "jolt build text.test"
    Then one java.test job runs the console launcher's execute without network, and "text.test.xml" in the task's report artifact holds the three tests

  @JAVA-004-S02
  Scenario: One job per test class with parallel
    When the user runs "jolt build text.test:parallel=true"
    Then a java.list job creates the java.test jobs "example.text.WordsTest" and "example.text.SplitTest", and the java.report job merges their reports into "text.test.xml"

  @JAVA-004-S03
  Scenario: A filter and a tag expression select tests
    When the user runs "jolt build text.test:filter='.*WordsTest',tags=fast"
    Then the java.test job runs only "WordsTest.empty"

  @JAVA-004-S04
  Scenario: A failed test names the test and the other classes still run
    Given "SplitTest.commas" fails
    When the user runs "jolt build text.test:parallel=true"
    Then the build fails naming "text.test", "example.text.SplitTest" and "example.text.SplitTest.commas"
    And the java.test job of "example.text.WordsTest" ran, and the junit session artifact holds both classes' reports

  @JAVA-004-S05
  Scenario: Only the failed class runs again
    Given "jolt build text.test:parallel=true" failed only in "example.text.SplitTest"
    When the user runs "jolt build text.test:parallel=true" again with the same inputs
    Then the java.test job of "example.text.WordsTest" is a cache hit and that of "example.text.SplitTest" runs again

  @JAVA-004-S06
  Scenario: A lock without the console launcher is an evaluation error
    Given the lock of jdk21 has no entry for "org.junit.platform:junit-platform-console-standalone"
    When the user runs "jolt build text.test"
    Then the build fails with an evaluation error naming "text.test", "jdk21" and saying to add junit-platform-console-standalone to the toolchain's artifacts and run jolt generate maven.lock

  @JAVA-004-S07
  Scenario: A console launcher before 1.10 is an evaluation error
    Given the lock of jdk21 holds "org.junit.platform:junit-platform-console-standalone" 1.9.3
    When the user runs "jolt build text.test"
    Then the build fails with an evaluation error naming "text.test" and the version "1.9.3"

  @JAVA-004-S08
  Scenario: The Java example builds and its tests pass
    Given the repository's Nix shell, with network
    When the user runs "jolt build" in "examples/java"
    Then the build succeeds, its java.test jobs pass, and the program task's launcher prints what examples/java/README.md shows

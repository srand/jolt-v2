@JAVA-003
Feature: Compile Java sources into a jar with rule.java.library and rule.java.executable, and publish a program that runs with the configuration's JDK
  As a developer of Java code
  I want Jolt to compile my libraries and programs with the configuration's JDK against other tasks' jars and locked Maven artifacts
  So that they are cached and distributed like the rest of the build, and other tasks can run my programs as tools

  Background:
    Given the configuration "linux-amd64" names the toolchain jdk21, whose lock pins "com.google.guava:guava" 33.3.1-jre and its dependencies
    And "text/jolt.build" has a task "text" that uses rule.java.library with sources ["src/Words.java"] and java.maven = ["com.google.guava:guava"]
    And "greeter/jolt.build" has a task "greeter" that requires "text" and uses rule.java.executable with sources ["src/Main.java"] and main_class = "example.greeter.Main"

  @JAVA-003-S01
  Scenario: A library is compiled into a jar against its Maven artifacts
    When the user runs "jolt build text"
    Then a java.compile job runs javac with guava's and its dependencies' jars on the class path and -proc:none, without network
    And the task's java artifact holds "text.jar"

  @JAVA-003-S02
  Scenario: An executable runs with its dependencies' jars
    When the user runs "jolt build greeter" and then ".jolt/out/linux-amd64/greeter/bin/greeter ada"
    Then the launcher runs "example.greeter.Main" with "greeter.jar", "text.jar" and the guava jars of lib/ on the class path, and prints the greeting

  @JAVA-003-S03
  Scenario: The same inputs give a byte-identical jar
    Given "jolt build text" succeeded
    When the user runs "jolt build --force text"
    Then "text.jar" is byte-identical to the jar of the first build

  @JAVA-003-S04
  Scenario: Changing a library's source compiles its dependents again
    Given "jolt build greeter" succeeded
    When the user changes "text/src/Words.java" and runs "jolt build greeter"
    Then the java.compile jobs of "text" and "greeter" run again, and the java.artifacts job is a cache hit

  @JAVA-003-S05
  Scenario: A compile error fails the job with javac's output
    Given "text/src/Words.java" has a syntax error on line 7
    When the user runs "jolt build text"
    Then the java.compile job fails, and its line is followed by javac's error naming "Words.java" and line 7

  @JAVA-003-S06
  Scenario: A Maven artifact that isn't in the lock is an evaluation error
    Given the task "text" sets java.maven = ["org.slf4j:slf4j-api"], which the lock doesn't hold
    When the user runs "jolt build text"
    Then the build fails with an evaluation error naming "text", "org.slf4j:slf4j-api", "jdk21" and saying to add it to the toolchain's artifacts and run jolt generate maven.lock

  @JAVA-003-S07
  Scenario: A main class that isn't in the jar fails the job
    Given the task "greeter" sets main_class = "example.greeter.Missing"
    When the user runs "jolt build greeter"
    Then the java.compile job of "greeter" fails with an error naming "example.greeter.Missing"

  @JAVA-003-S08
  Scenario: Another task runs the program as a tool with the JDK
    Given a task "banner" with a rule whose job runs ${greeter} with tool greeter = task greeter
    When the user runs "jolt build banner"
    Then the job runs the launcher with JAVA_HOME set to the jdk21 home, and its fingerprint covers jdk21's identity

  @JAVA-003-S09
  Scenario: A configuration without a java toolchain is an error
    Given the configuration "linux-amd64" names no java toolchain
    When the user runs "jolt build text"
    Then the build fails with an evaluation error naming "text", rule.java.library and "linux-amd64"

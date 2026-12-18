@JAVA-002
Feature: Resolve a java toolchain's Maven artifacts with jolt generate maven.lock and write its lock file, the highest requested version of each artifact winning
  As a developer adding or upgrading a Maven dependency
  I want one command that resolves the dependency graph and writes a reviewable lock file
  So that builds never resolve anything and stay reproducible

  Background:
    Given "rules/java.rules" defines toolchain jdk21 : java { artifacts = ["com.example:app-lib:1.0"]  lock = "maven.lock" }
    And the test repository serves "com.example:app-lib:1.0", whose POM depends on "com.example:util:1.2" and "com.example:json:2.0"
    And the POM of "com.example:json:2.0" depends on "com.example:util:1.5", and on "com.example:mock:1.0" with scope test

  @JAVA-002-S01
  Scenario: The closure is resolved and the lock written with hashes and edges
    When the user runs "jolt generate maven.lock jdk21"
    Then "rules/maven.lock" holds the entries "com.example:app-lib:1.0", "com.example:json:2.0" and "com.example:util:1.5", each with the sha256 of its jar and its deps
    And it holds no entry of "com.example:mock" and no entry of util 1.2
    And the command prints the three added artifacts and exits with code 0

  @JAVA-002-S02
  Scenario: A version written in the definition wins over a higher transitive one
    Given the definition's artifacts are ["com.example:app-lib:1.0", "com.example:util:1.3"]
    When the user runs "jolt generate maven.lock jdk21"
    Then the lock's entry of "com.example:util" is version 1.3, and the deps of "com.example:json:2.0" name "com.example:util:1.3"

  @JAVA-002-S03
  Scenario: A BOM manages a version left out of the definition
    Given the definition sets boms = ["com.example:platform-bom:4.0"], which manages "com.example:util" at 1.4, and its artifacts are ["com.example:app-lib:1.0", "com.example:util"]
    When the user runs "jolt generate maven.lock jdk21"
    Then the lock's entry of "com.example:util" is version 1.4

  @JAVA-002-S04
  Scenario: The definition's exclusions remove an artifact from the whole graph
    Given the definition sets exclusions = ["com.example:util"]
    When the user runs "jolt generate maven.lock jdk21"
    Then the lock holds no entry of "com.example:util", and no entry's deps name it

  @JAVA-002-S05
  Scenario: Locking the same inputs again gives the same file
    Given "jolt generate maven.lock jdk21" wrote "rules/maven.lock"
    When the user runs "jolt generate maven.lock jdk21" again
    Then "rules/maven.lock" is byte-identical and the command prints that it is unchanged

  @JAVA-002-S06
  Scenario: A missing artifact names the chain that requires it and leaves the lock unchanged
    Given "rules/maven.lock" exists and the repository answers 404 for the POM of "com.example:util:1.5"
    When the user runs "jolt generate maven.lock jdk21"
    Then the command exits with code 1 and an error naming "jdk21", "com.example:util:1.5" and the chain "com.example:app-lib:1.0" > "com.example:json:2.0" > "com.example:util:1.5"
    And "rules/maven.lock" is unchanged

  @JAVA-002-S07
  Scenario: A dependency that isn't a jar is an error
    Given the POM of "com.example:json:2.0" also depends on "com.example:widget:1.0" with type aar
    When the user runs "jolt generate maven.lock jdk21"
    Then the command exits with code 1 and an error naming "com.example:widget:1.0" and the type "aar"

  @JAVA-002-S08
  Scenario: A toolchain that isn't a java toolchain with artifacts is an error
    When the user runs "jolt generate maven.lock gcc"
    Then the command fails with an error naming "gcc" and writes no lock file

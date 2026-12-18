@JAVA-001
Feature: Name a java toolchain in configurations, with Maven artifacts pinned in a lock file and fetched by Jolt against their hashes
  As a developer of Java code
  I want a JDK toolchain and the Maven artifacts my code uses pinned by a lock file and fetched by Jolt
  So that builds of it are reproducible and no build job needs the network

  Background:
    Given "rules/java.rules" defines toolchain jdk21 : java { version = "21"  artifacts = ["com.google.guava:guava:33.3.1-jre"]  lock = "maven.lock" }
    And "rules/maven.lock" was written by jolt generate maven.lock for that definition, and pins guava 33.3.1-jre and its dependency failureaccess 1.0.2 with their sha256 hashes
    And the configuration "linux-amd64" names the toolchain jdk21
    And the javac on PATH reports "javac 21.0.5"

  @JAVA-001-S01
  Scenario: The locked jars are fetched by Jolt and checked against their hashes
    When the user runs "jolt build app" for a task that uses a rule of the family java
    Then a java.artifacts job named by "jdk21" and "linux-amd64" fetches "com/google/guava/guava/33.3.1-jre/guava-33.3.1-jre.jar" and "failureaccess-1.0.2.jar" from the repository and checks their sha256
    And no job of the build has network access

  @JAVA-001-S02
  Scenario: An unchanged lock file is found in the cache
    Given "jolt build app" succeeded
    When the user changes a Java source file of "app" and runs "jolt build app"
    Then the java.artifacts job is a cache hit and fetches nothing

  @JAVA-001-S03
  Scenario: A tampered jar fails the fetch
    Given the repository serves "guava-33.3.1-jre.jar" with content whose sha256 differs from the lock's
    When the user runs "jolt build app"
    Then the java.artifacts job fails with an error naming "com.google.guava:guava", "33.3.1-jre" and both hashes, and nothing is published

  @JAVA-001-S04
  Scenario: A stale lock is an error that says to lock again
    Given the definition's artifacts are changed to guava "33.4.0-jre" and "rules/maven.lock" is not written again
    When the user runs "jolt build app"
    Then the build fails before it starts with an evaluation error naming "jdk21", "rules/maven.lock" and saying to run "jolt generate maven.lock jdk21"

  @JAVA-001-S05
  Scenario: client.conf replaces the definition's repository without changing fingerprints
    Given "jolt build app" succeeded fetching from Maven Central
    And the user's client.conf holds maven { repository = "https://maven.example.com/releases" }
    When the user runs "jolt clean app" and "jolt build app"
    Then the java.artifacts job has the same fingerprint as before
    And when it runs it fetches "https://maven.example.com/releases/com/google/guava/guava/33.3.1-jre/guava-33.3.1-jre.jar"

  @JAVA-001-S06
  Scenario: A repository without https is refused
    Given the user's client.conf holds maven { repository = "http://maven.example.com/releases" }
    When the user runs "jolt build app"
    Then the build fails before it starts with an error naming client.conf, its line and the value, and fetches nothing

  @JAVA-001-S07
  Scenario: The JDK's identity changes the fingerprints of the jobs that use it
    Given "jolt build app" succeeded with the JDK 21.0.5
    When the JDK on PATH is replaced by 21.0.6 and the user runs "jolt build app"
    Then the jobs of "app" that use the toolchain run again, and the java.artifacts job is a cache hit

  @JAVA-001-S08
  Scenario: A SNAPSHOT version is an evaluation error
    Given the definition's artifacts are ["com.example:util:1.0-SNAPSHOT"]
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming "jdk21", the entry "com.example:util:1.0-SNAPSHOT" and its location

  @JAVA-001-S09
  Scenario: A machine without a matching JDK fails the build before it starts
    Given the javac on PATH reports "javac 17.0.13"
    When the user runs "jolt build app"
    Then the build fails before it starts with an error naming "jdk21", the version "21" and the version found "17.0.13"

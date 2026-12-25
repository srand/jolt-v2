@NINJA-001
Feature: Build a Ninja build file with rule.ninja, one job per edge or as one opaque job
  As a recipe author
  I want to build a project's build.ninja with Jolt
  So that each edge is cached and distributed like CMake and Meson projects' edges

  Background:
    Given "hello/build.ninja" in the workspace compiles "main.c" and "util.c" with "cc" and links them into "hello"
    And the task "hello" in "hello/jolt.build" uses rule.ninja

  @NINJA-001-S01
  Scenario: Each edge is a job
    When the user runs "jolt build hello"
    Then the build shows the jobs "ninja.edge main.o", "ninja.edge util.o" and "ninja.edge hello", which ran with the configuration's toolchain
    And the files artifact of hello lists "hello"

  @NINJA-001-S02
  Scenario: A changed source rebuilds only its edges
    Given "jolt build hello" succeeded
    When the user changes "util.c" and runs "jolt build hello"
    Then only the jobs of util.o and hello run, and main.o's is a cache hit

  @NINJA-001-S03
  Scenario: A header change reruns the compiles that read it
    Given the compile edges have deps = gcc and depfile = $out.d, and only "main.c" includes "util.h"
    And "jolt build hello" succeeded
    When the user changes "util.h" and runs "jolt build hello"
    Then the jobs of main.o and hello run, and util.o's is a cache hit

  @NINJA-001-S04
  Scenario: A build file another job generates
    Given the task "gen" uses a workspace rule whose job runs a generator that writes "out/build.ninja" for the sources of "src/"
    And gen sets ninja.file to that job's "out/build.ninja"
    When the user runs "jolt build gen"
    Then the import job waits for the generator's job and the edges of "out/build.ninja" run as jobs

  @NINJA-001-S05
  Scenario: The opaque mode runs ninja once
    Given hello sets ninja.opaque = true
    When the user runs "jolt build hello"
    Then one ninja job runs "ninja -C" over hello's directory and the files artifact lists "hello"

  @NINJA-001-S06
  Scenario: A program that isn't granted
    Given an edge of "hello/build.ninja" runs "python3 gen.py" and hello grants no host python3
    When the user runs "jolt build --audit hello"
    Then that edge's job fails with the sandbox's error naming the job and the python3 it tried to run

  @NINJA-001-S07
  Scenario: An absolute path outside what the jobs may read
    Given an edge of "hello/build.ninja" reads "/opt/vendor/lib/libv.a"
    When the user runs "jolt build hello"
    Then the import job fails with an error naming the edge's first output and "/opt/vendor/lib/libv.a"

  @NINJA-001-S08
  Scenario: An output that overwrites a source file
    Given an edge of "hello/build.ninja" outputs "util.c"
    When the user runs "jolt build hello"
    Then the import job fails with an error naming the edge and "util.c"

  @NINJA-001-S09
  Scenario: A missing input that no edge makes
    Given an edge of "hello/build.ninja" reads "missing.c", which doesn't exist and no edge outputs
    When the user runs "jolt build hello"
    Then the import job fails with an error naming the edge's first output and "missing.c"

  @NINJA-001-S10
  Scenario: A typed artifact from the outputs
    Given hello's recipe has "r = use rule.ninja" and "export bin { program = r.out / \"hello\" }"
    And the task "run" uses a workspace rule whose job runs deps.bin.program
    When the user runs "jolt build run"
    Then run's job runs hello's program

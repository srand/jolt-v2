@ENGINE-006
Feature: Show build progress and the output of jobs, and keep their logs
  As a developer or CI pipeline
  I want to see what the build is doing and every warning and error as it happens
  So that I can follow a build live and read its full output afterwards

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "lib" with compile jobs whose first outputs are "a.o" and "b.o"
    And the local cache and the shared cache are empty

  @ENGINE-006-S01
  Scenario: A finished job prints one line with its state, name and duration
    Given compiling "a.o" takes 1.2 seconds and prints nothing
    When the user runs "jolt build lib" in "ws"
    Then the output has the line "succeeded lib@linux-amd64-gcc cxx.compile a.o (1.2 s)"
    And no line follows it that belongs to that job

  @ENGINE-006-S02
  Scenario: A failed job's complete output follows its line
    Given compiling "b.o" fails and prints 300 lines to stderr
    When the user runs "jolt build lib" in "ws"
    Then the line for "lib@linux-amd64-gcc cxx.compile b.o" starts with "failed"
    And all 300 lines follow it

  @ENGINE-006-S03
  Scenario: A succeeded job's warnings are shown
    Given compiling "a.o" succeeds and prints "a.cpp:7: warning: unused variable 'x'" to stderr
    When the user runs "jolt build lib" in "ws"
    Then "a.cpp:7: warning: unused variable 'x'" follows the line for "lib@linux-amd64-gcc cxx.compile a.o"

  @ENGINE-006-S04
  Scenario: Output of jobs running at the same time is never interleaved
    Given compiling "a.o" and compiling "b.o" both print 100 lines while running at the same time
    When the user runs "jolt build lib" in "ws"
    Then the 100 lines of each job are printed together, directly after that job's line

  @ENGINE-006-S05
  Scenario: A terminal gets a status line
    Given the client's stdout is a terminal 80 columns wide
    When the user runs "jolt build lib" in "ws"
    Then the bottom line shows the numbers of succeeded, cached, running, waiting and failed jobs and the longest-running job
    And the bottom line is updated at least once per second and is at most 80 columns wide

  @ENGINE-006-S06
  Scenario: Output that isn't a terminal has no status line and no escape codes
    Given the client's stdout is a pipe
    When the user runs "jolt build lib" in "ws"
    Then the output contains no terminal escape codes
    And the output has one line for each compile job of "lib"

  @ENGINE-006-S07
  Scenario: A cache hit doesn't replay the job's output
    Given "jolt build lib" has succeeded in "ws" and compiling "a.o" printed a warning
    When the user runs "jolt build lib" in "ws" again
    Then the output doesn't contain the warning
    And the output has no line for "lib@linux-amd64-gcc cxx.compile a.o"

  @ENGINE-006-S08
  Scenario: A build's logs are kept under .jolt/log
    Given the build starts at 2026-11-26 20:33:09 UTC
    When the user runs "jolt build lib" in "ws"
    Then ".jolt/log/20261126T203309Z/jolt.log" holds everything the client printed, without the status line
    And ".jolt/log/20261126T203309Z/linux-amd64-gcc/lib/cxx.compile-a.o.log" holds the complete output of compiling "a.o"
    And ".jolt/log/latest" holds "20261126T203309Z"

  @ENGINE-006-S09
  Scenario: Two builds starting in the same second get separate log directories
    Given ".jolt/log/20261126T203309Z" already exists
    When a build starts at 2026-11-26 20:33:09 UTC
    Then its logs are written to ".jolt/log/20261126T203309Z-2"

  @ENGINE-006-S10
  Scenario: Only the 10 most recent builds' logs are kept
    Given ".jolt/log" holds the logs of 10 earlier builds
    When the user runs "jolt build lib" in "ws"
    Then ".jolt/log" holds exactly 10 log directories
    And the oldest earlier build's log directory is removed

  @ENGINE-006-S11
  Scenario: Workspace paths in job output point at the client's checkout
    Given the client's workspace is at "/home/alice/ws"
    And compiling "a.o" ran on a worker whose copy of the workspace is at "/var/jolt/work/17/ws"
    And it printed "/var/jolt/work/17/ws/lib/a.cpp:7: warning: unused variable 'x'" and "assert failed in /jolt/ws/lib/a.cpp"
    When the client prints the job's output
    Then it prints "/home/alice/ws/lib/a.cpp:7: warning: unused variable 'x'" and "assert failed in /home/alice/ws/lib/a.cpp"

@ENGINE-005
Feature: Run jobs on the client's machine unless the build is sent to the cluster
  As a developer
  I want builds to run on my own machine without a cluster
  So that I can build anywhere without overloading the machine

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And the client's machine runs Linux on amd64, has gcc installed and has 4 logical CPUs
    And a task "lib" with 10 compile jobs that each take 5 seconds
    And the local cache and the shared cache are empty

  @ENGINE-005-S01
  Scenario: Jobs run locally by default even when a scheduler is configured
    Given jolt.workspace has a scheduler block
    When the user runs "jolt build lib" in "ws"
    Then every compile job of "lib" runs on the client's machine
    And the scheduler receives no connection from the client

  @ENGINE-005-S02
  Scenario: --remote without a scheduler is an error
    Given jolt.workspace has no scheduler block and the user's client.conf names no scheduler
    When the user runs "jolt build --remote lib" in "ws"
    Then the command exits with exit code 2
    And the error names "--remote" and says it needs a scheduler in jolt.workspace or client.conf
    And no job is executed

  @ENGINE-005-S03
  Scenario: At most one executing job runs per logical CPU
    When the user runs "jolt build lib" in "ws"
    Then at no time are more than 4 compile jobs of "lib" running

  @ENGINE-005-S04
  Scenario: The CPU limit is shared by every build on the machine
    Given a task "tool" in "ws" with 10 compile jobs that each take 5 seconds
    When the user runs "jolt build lib" and "jolt build tool" at the same time in "ws"
    Then at no time are more than 4 compile jobs running on the machine, counted over both builds

  @ENGINE-005-S05
  Scenario: Lookups don't wait for the CPU limit
    Given 4 compile jobs of "lib" are running
    When a lookup job is added to the build
    Then the lookup job runs before any of those compile jobs finishes

  @ENGINE-005-S06
  Scenario: Low memory delays new jobs and never stops running ones
    Given the machine has 16 GiB of RAM
    And 2 compile jobs of "lib" are running
    When available memory falls to 1 GiB
    Then no new compile job of "lib" starts while available memory stays below 1.6 GiB
    And the 2 running compile jobs are not stopped
    And new compile jobs start again once available memory is at or above 1.6 GiB

  @ENGINE-005-S07
  Scenario: A job the machine can't run fails with what it needs and what the machine has
    Given a configuration "windows-amd64-msvc" with os = "windows", arch = "amd64" and toolchain = "msvc"
    When the user runs "jolt build lib@windows-amd64-msvc" in "ws"
    Then the compile jobs of "lib" fail
    And the error names execution platform windows/amd64 and toolchain msvc as needed
    And the error names linux/amd64 and gcc as what the machine has
    And the command exits with exit code 1

  @ENGINE-005-S08
  Scenario: A dependency artifact only in the shared cache is fetched during staging
    Given a task "app" that requires "lib" and whose job "app/link" reads the archive of "lib"
    And the artifacts of the compile jobs of "lib" are in the shared cache but not in the local cache
    When the user runs "jolt build app" in "ws"
    Then the compile jobs of "lib" are not executed
    And the artifacts of the compile jobs of "lib" are in the local cache
    And "app/link" runs on the client's machine with the archive of "lib" in its sandbox

  @ENGINE-005-S09
  Scenario: A job that ran locally is a local cache hit next time
    Given "jolt build lib" has succeeded in "ws"
    And the shared cache is unreachable
    When the user runs "jolt build lib" in "ws" again
    Then no compile job of "lib" is executed

  @ENGINE-005-S10
  Scenario: A job takes as many CPUs of the limit as it declares
    Given an independent task "app" whose link job declares cpus = 4
    When the user runs "jolt build app lib" in "ws"
    Then no compile job of "lib" runs while the link job of "app" runs
    And at no time do running jobs take more than 4 CPUs in total

  @ENGINE-005-S11
  Scenario: A job that asks for more CPUs than the limit gets the whole limit
    Given a task "app" whose link job declares cpus = 16 and runs ["g++", "-flto=${cpus}", ...]
    When the user runs "jolt build app" in "ws"
    Then the link job of "app" runs with "-flto=4"
    And no other job that executes commands runs while it does

  @ENGINE-005-S12
  Scenario: Declared memory is reserved across running jobs
    Given the machine has 16 GiB of RAM and the threshold is 1.6 GiB
    And a running job on the machine declares memory = 10 GiB
    And a ready job of "lib" declares memory = 6 GiB
    When available memory is 5 GiB
    Then the job of "lib" doesn't start until the 10 GiB job has finished

  @ENGINE-005-S13
  Scenario: A job that declares more memory than the machine can give fails
    Given the machine has 16 GiB of RAM and the threshold is 1.6 GiB
    And a task "app" whose link job declares memory = 15 GiB
    When the user runs "jolt build app" in "ws"
    Then the link job of "app" fails
    And the error names the link job of "app", 15 GiB and 14.4 GiB
    And the command exits with exit code 1

  @ENGINE-005-S14
  Scenario: A job that has waited more than 60 seconds for capacity starts before newer jobs
    Given an independent task "app" whose link job declares cpus = 4
    And the link job of "app" has been ready for 61 seconds while compile jobs of "lib" kept the CPUs busy
    When a running compile job of "lib" finishes
    Then no other compile job of "lib" starts
    And the link job of "app" starts once the running compile jobs of "lib" have finished

  @ENGINE-005-S15
  Scenario: -j limits the CPUs one build uses
    Given the machine's CPU limit is 16 and the task "lib" has 10 independent compile jobs with cpus = 1
    When the user runs "jolt build -j 4 lib" in "ws"
    Then at most 4 compile jobs of "lib" run at the same time

  @ENGINE-005-S16
  Scenario: A job that needs more CPUs than -j gets the -j limit
    Given a task "app" whose link job declares cpus = 8 and runs ["g++", "-flto=${cpus}", ...]
    When the user runs "jolt build -j 2 app" in "ws"
    Then the link job of "app" runs with -flto=2

  @ENGINE-005-S17
  Scenario: -j 0 is a usage error
    When the user runs "jolt build -j 0 app" in "ws"
    Then the command fails with a usage error naming -j and the value 0
    And the command exits with exit code 2

  @ENGINE-005-S18
  Scenario: Jobs take their slots from an external jobserver
    Given "/tmp/js" is a FIFO holding 3 tokens, and the task "lib" has 10 independent compile jobs with cpus = 1
    When the user runs "jolt build --jobserver /tmp/js lib" in "ws"
    Then at most 4 compile jobs of "lib" run at the same time
    And "/tmp/js" holds 3 tokens again when the build ends

  @ENGINE-005-S19
  Scenario: A build started by make uses make's jobserver
    Given make runs "jolt build lib" with MAKEFLAGS containing --jobserver-auth=fifo:/tmp/js, a FIFO holding 1 token
    When the build runs
    Then at most 2 compile jobs of "lib" run at the same time

  @ENGINE-005-S20
  Scenario: A character device serves as the jobserver
    Given "/dev/steve" is a character device jobserver holding 7 tokens
    When the user runs "jolt build --jobserver /dev/steve lib" in "ws"
    Then at most 8 compile jobs of "lib" run at the same time

  @ENGINE-005-S21
  Scenario: Jobs pass the jobserver to make inside them
    Given the task "ext" has a job that runs make, and "/tmp/js" is a FIFO holding 3 tokens
    When the user runs "jolt build --jobserver /tmp/js ext" in "ws"
    Then the job's environment has MAKEFLAGS=--jobserver-auth=fifo:/tmp/js and make inside it reads tokens from "/tmp/js"
    And the job's fingerprint is the same as without --jobserver

  @ENGINE-005-S22
  Scenario: -j overrides the jobserver
    Given MAKEFLAGS contains --jobserver-auth=fifo:/tmp/js
    When the user runs "jolt build -j 2 lib" in "ws"
    Then no token is read from "/tmp/js" and jobs get no MAKEFLAGS jobserver
    And at most 2 compile jobs of "lib" run at the same time

  @ENGINE-005-S23
  Scenario: A jobserver path that isn't a FIFO or character device is a usage error
    When the user runs "jolt build --jobserver /etc/hosts lib" in "ws"
    Then the command fails with a usage error naming --jobserver and "/etc/hosts"
    And the command exits with exit code 2

  @ENGINE-005-S24
  Scenario: Builds with different temp directories share the CPU limit
    Given the machine's CPU limit is 4
    And one build runs with TMPDIR="/run/user/1000" and another with TMPDIR="/tmp", each with 4 independent compile jobs with cpus = 1
    When both builds run at the same time on the machine
    Then at most 4 compile jobs run at the same time across both builds

  @ENGINE-005-S25
  Scenario: A process configured with another limit uses the recorded one
    Given a worker on the machine runs with the CPU limit 8 and has jobs running
    And the client's machine file sets cpus = 4
    When the user runs "jolt build lib" on the machine
    Then the build prints a warning naming the limits 4 and 8
    And at most 8 jobs run at the same time across the build and the worker

  @ENGINE-005-S26
  Scenario: The CPU affinity of a process doesn't change the machine's limit
    Given the machine has 16 logical CPUs and no cpus setting
    When the user runs "taskset -c 0-3 jolt build lib" while a worker on the machine runs without an affinity
    Then both count the same CPU limit of 16

  @ENGINE-005-S27
  Scenario: Indexing a changed workspace hashes with at most the build's -j threads
    Given a workspace in which 1000 files changed since the last build, on a machine with a CPU limit of 16
    When the user runs "jolt build -j 4 lib"
    Then at most 4 files are hashed at the same time

  @ENGINE-005-S28
  Scenario: Indexing proceeds on one thread when no CPU is free
    Given another Jolt process holds every CPU of the machine's limit
    And 1000 files of the workspace changed since the last build
    When the user runs "jolt build lib"
    Then the index is completed by hashing one file at a time, without waiting for a CPU

  @ENGINE-005-S29
  Scenario: Only jobs that hold their CPUs have a staging directory
    Given the machine's CPU limit is 1 and the task "lib" has 10 independent compile jobs with cpus = 1
    When the user runs "jolt build lib" in "ws"
    Then at no time does the local cache hold more than 1 staging directory of the build's jobs
    And the build succeeds

  @ENGINE-005-S30
  Scenario: A client that uses a jobserver takes no jobs from the cluster
    Given jolt.workspace configures a scheduler whose workers' CPUs are all taken by jobs of another build
    And MAKEFLAGS is "--jobserver-auth=fifo:/tmp/js" for a jobserver FIFO with 8 free slots
    When the user runs "jolt build --remote lib" in "ws"
    Then no compile job of "lib" runs on the client's machine
    And the client takes no slot from the jobserver for a compile job of "lib"

  @ENGINE-005-S31
  Scenario: On Windows, a build started by make takes its slots from make's semaphore
    Given GNU make on Windows started "jolt build app" with -j3, so that MAKEFLAGS holds "--jobserver-auth=gmake_semaphore_4242" and make's semaphore has 2 free counts
    And app has 4 independent jobs that each execute commands and need 1 CPU
    When the build runs
    Then at most 3 of the jobs run at once: one on jolt's implicit slot and two on counts taken from the semaphore
    And no job's environment holds MAKEFLAGS
    And when the build ends the semaphore has 2 free counts again

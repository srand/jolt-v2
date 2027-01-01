@DIST-002
Feature: Start, register and stop a worker
  As a cluster operator
  I want to run workers from one configuration file and take them down cleanly
  So that the cluster grows and shrinks without failing anyone's build

  Background:
    Given a Linux machine with "/etc/jolt/worker.conf" naming the scheduler, the shared cache and a worker token file
    And gcc 13 and gcc 14 (as "gcc" and "gcc-14") and clang 18 on PATH

  @DIST-002-S01
  Scenario: A worker detects and reports its toolchains
    When the operator runs "jolt worker"
    Then it prints gcc 13, gcc 14 and clang 18 with their paths
    And it registers with the scheduler, reporting their three identities, its OS, architecture, CPUs and memory

  @DIST-002-S02
  Scenario: A configured toolchain list replaces detection
    Given "/etc/jolt/worker.conf" lists only the gcc toolchain "/opt/gcc-14/bin/gcc"
    When the operator runs "jolt worker"
    Then it reports only that toolchain

  @DIST-002-S03
  Scenario: Command-line options override the file
    When the operator runs "jolt worker --cache-dir /scratch/jolt"
    Then the worker's local cache is "/scratch/jolt"

  @DIST-002-S04
  Scenario: An invalid configuration stops the worker
    Given "/etc/jolt/worker.conf" names the scheduler url "http://sched.example:9091"
    When the operator runs "jolt worker"
    Then it exits with a non-zero code and an error naming the file, the scheduler url and that https is required

  @DIST-002-S05
  Scenario: A worker without a working sandbox doesn't register
    Given unprivileged user namespaces are disabled on the machine
    When the operator runs "jolt worker"
    Then it exits with a non-zero code and an error naming user namespaces and how to enable them
    And the scheduler has no registration from it

  @DIST-002-S06
  Scenario: A toolchain upgrade is noticed before the next job
    Given the worker is registered with the identity of gcc 13
    And gcc 13 is upgraded on the machine
    When the worker is assigned a job that needs the old gcc 13 identity
    Then it registers again with the new identity
    And the job returns to ready and is assigned to another worker

  @DIST-002-S07
  Scenario: Stopping drains running jobs
    Given the worker is running 2 jobs
    When it receives SIGTERM
    Then it takes no new jobs
    And it exits with code 0 after both jobs have finished and uploaded their artifacts

  @DIST-002-S08
  Scenario: A second stop request stops at once
    Given the worker is draining after SIGTERM with 2 jobs running
    When it receives SIGTERM again
    Then both jobs are stopped, publish nothing and return to ready on the scheduler
    And the worker exits with code 1

  @DIST-002-S09
  Scenario: A worker is named by its host name across restarts
    Given the machine's host name is "build-07"
    And "/etc/jolt/worker.conf" sets no worker id
    When the operator runs "jolt worker", stops it and runs it again
    Then it registers as "build-07" both times

  @DIST-002-S10
  Scenario: A configured worker id replaces the host name
    Given the machine's host name is "build-07"
    And "/etc/jolt/worker.conf" sets the worker id "gpu-a"
    When the operator runs "jolt worker"
    Then it registers as "gpu-a"

  @DIST-002-S11
  Scenario: A worker with another fingerprint format version is refused
    Given the scheduler's fingerprint format version is 2
    And the worker's Jolt has fingerprint format version 1
    When the operator runs "jolt worker"
    Then the scheduler refuses its registration
    And the worker exits with a non-zero code and an error naming the scheduler and the versions 1 and 2

  @DIST-002-S12
  Scenario: A worker with Nix reports it at registration
    Given the machine has a store at "/nix/store" and "nix-store" on its PATH
    And "/etc/jolt/worker.conf" names the Nix binary cache "https://nixcache.example" and a Nix store size limit of 50 GiB
    When the operator runs "jolt worker"
    Then it registers with the scheduler, reporting that it has Nix
    And it realises store paths for jobs that need a Nix environment from "https://nixcache.example" (DIST-005)

  @DIST-002-S13
  Scenario: A disconnected worker gets no new jobs before it is lost
    Given worker "w1" is running a job of a remote build
    And "w1" lost its connection to the scheduler 20 seconds ago and hasn't reconnected
    When another job of the build that "w1" could run becomes ready
    Then the job isn't assigned to "w1"
    And the job "w1" is running stays assigned to it

  @DIST-002-S14
  Scenario: A worker whose capabilities change registers again
    Given a worker registered with the capabilities kvm and secret.deploy, running one job
    When the file "deploy" is removed from its secrets directory
    Then the worker registers again with the capability kvm only
    And the job it was running keeps running
    And a job that needs caps.secret.deploy is no longer placed on it

  @DIST-002-S15
  Scenario: A worker reports its go and rust toolchains
    Given go 1.23.4 and rustc 1.83.0 with cargo are also on the PATH of the machine
    When the operator runs "jolt worker"
    Then it prints go 1.23.4 and rust 1.83.0 with their paths, besides gcc 13, gcc 14 and clang 18
    And it registers with the scheduler, reporting the kind, version, path and identity of each of the five toolchains

  @DIST-002-S16
  Scenario: A worker reports the triple of each toolchain
    Given gcc 13 on the PATH of the machine reports the target x86_64-linux-gnu, and rustc 1.83.0 with cargo the host triple x86_64-unknown-linux-gnu
    When the operator runs "jolt worker"
    Then it registers with the scheduler, reporting the triple x86_64-linux-gnu for gcc 13 and x86_64-unknown-linux-gnu for rust 1.83.0

  @DIST-002-S17
  Scenario: A Windows worker detects the gcc and clang on its PATH
    Given a Windows machine with MinGW-w64's gcc.exe and g++.exe 14 and LLVM's clang.exe and clang++.exe 19 on its PATH, and no worker.conf toolchains list
    When the operator runs "jolt worker"
    Then it prints gcc 14 and clang 19 with their paths
    And it registers with the scheduler, reporting both toolchains

  @DIST-002-S18
  Scenario: A regular user's own worker.conf is read instead of the system's
    Given the user "ada" isn't root and has ~/.config/jolt/worker/worker.conf with the worker id "ada-w1"
    When "ada" runs "jolt worker"
    Then the worker registers with the id "ada-w1"
    When "ada" removes the file and runs "jolt worker"
    Then the worker reads "/etc/jolt/worker.conf"

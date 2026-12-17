@DIST-001
Feature: Run a build's executing jobs on the cluster with --remote
  As a developer or CI pipeline
  I want the jobs that need to run sent to a shared cluster of workers
  So that big builds finish sooner and the cluster starts before the client knows the whole build

  Background:
    Given a workspace whose jolt.workspace configures a scheduler and a shared cache
    And its default configuration is "linux-amd64-gcc"
    And registered Linux amd64 workers that report the same gcc identity
    And a task "lib" with compile jobs and a task "app" that requires "lib"
    And the local cache and the shared cache are empty

  @DIST-001-S01
  Scenario: The first job reaches the cluster before discovery finishes
    Given listing the directory "huge" of the workspace takes 10 seconds
    When the user runs "jolt build --remote app"
    Then the scheduler receives the first compile job of "lib" before the listing of "huge" finishes

  @DIST-001-S02
  Scenario: Only changed workspace files are pushed
    Given "jolt build --remote app" has succeeded
    And one source file of "lib" is edited
    When the user runs "jolt build --remote app" again
    Then the client pushes only the edited file's object and the tree objects above it
    And only that file is hashed again

  @DIST-001-S03
  Scenario: A worker fetches only the job's declared inputs
    When a compile job of "lib" that declares "lib/a.cpp" and the headers of "lib" is staged on a worker
    Then the worker fetches exactly those files from the workspace object store
    And no other file of the workspace is in the job's sandbox

  @DIST-001-S04
  Scenario: A developer with a read-only token can push workspace objects
    Given a developer client whose token has read-only access to the shared cache
    When the developer runs "jolt build --remote app"
    Then the workspace objects are pushed
    And the build succeeds
    And the developer client uploads no artifact

  @DIST-001-S05
  Scenario: A damaged workspace object is refused
    When the client pushes a file object whose content doesn't match its BLAKE3 hash
    Then the workspace object store refuses it

  @DIST-001-S06
  Scenario: Jobs go only to workers with the build's toolchain identity
    Given 3 workers report gcc identity "A" and 1 worker reports gcc identity "B"
    When the user runs "jolt build --remote app"
    Then every job of the build is fingerprinted with identity "A"
    And no job is assigned to the worker with identity "B"

  @DIST-001-S07
  Scenario: A job no worker can run fails after 60 seconds
    Given a configuration "windows-amd64-msvc" and no registered Windows worker
    When the user runs "jolt build --remote lib@windows-amd64-msvc"
    And no matching worker registers within 60 seconds
    Then the compile jobs of "lib" fail with an error naming windows/amd64 and msvc
    And the command exits with exit code 1

  @DIST-001-S08
  Scenario: A job on another worker waits for its dependency's upload
    Given the compile jobs of "lib" ran on worker "w1"
    When the link job of "app" is assigned to worker "w2"
    Then it is staged only after "w1" has uploaded the artifacts it reads

  @DIST-001-S09
  Scenario: Higher-priority builds go first, equal ones take turns
    Given a single worker with 1 CPU
    And builds "ci" with priority 5, and "dev1" and "dev2" with priority 0, each with many ready jobs
    When the worker becomes free 4 times
    Then it runs a job of "ci" each time while "ci" has ready jobs
    And once "ci" has none, it alternates between "dev1" and "dev2"

  @DIST-001-S10
  Scenario: A developer can't raise the priority of a build
    Given a developer client
    When the developer runs "jolt build --remote --priority 3 app"
    Then the command exits with exit code 2
    And the error names the priority 3 and says the token allows at most 0

  @DIST-001-S11
  Scenario: A worker's output is shown on the client
    Given a compile job of "lib" prints a warning on its worker
    When the user runs "jolt build --remote lib"
    Then the client prints the warning after the job's line, as in ENGINE-006

  @DIST-001-S12
  Scenario: An artifact only in the local cache is built again on the cluster
    Given "jolt build lib" has succeeded without --remote, so the artifacts of "lib" are only in the local cache
    When the user runs "jolt build --remote app"
    Then the compile jobs of "lib" run on workers and their artifacts are uploaded to the shared cache
    And the link job of "app" is staged with them from the shared cache

  @DIST-001-S13
  Scenario: A toolchain that no worker reports yet is chosen once a worker registers
    Given no registered worker reports a clang identity
    And a configuration "linux-amd64-clang"
    And the user has run "jolt build --remote lib@linux-amd64-clang"
    When 20 seconds later a Linux amd64 worker that reports clang identity "C" registers
    Then the compile jobs of "lib" are fingerprinted with identity "C" and run on that worker

  @DIST-001-S14
  Scenario: A job that declares more memory than any worker has fails after 60 seconds
    Given every registered worker has 32 GiB of memory, and the client's machine has 32 GiB too
    And the compile jobs of "lib" declare 64 GiB of memory (DSL-014)
    And no worker with more memory registers
    When the user runs "jolt build --remote lib"
    Then after 60 seconds the compile jobs of "lib" fail with an error naming linux/amd64 and the gcc identity
    And the command exits with exit code 1

  @DIST-001-S15
  Scenario: A worker that can't upload returns the job to ready
    Given worker "w1" ran a compile job of "lib" successfully
    When "w1" can't reach the shared cache to upload its artifact
    Then the job returns to ready with a cause naming the failed upload
    And it is assigned again, without failing the build

  @DIST-001-S16
  Scenario: The artifacts a build produced stay in the shared cache while it runs
    Given the shared cache is over its size limit
    And the compile jobs of "lib" have run on worker "w1" and uploaded their artifacts
    When the link job of "app" is staged on worker "w2"
    Then "w2" fetches the artifacts of "lib" from the shared cache

  @DIST-001-S17
  Scenario: Without a Nix shell, a host program that differs on the worker fails the job
    Given a task "proj" that uses rule.cmake
    And jolt.workspace names no Nix shell
    And the cmake on the worker is another build than the cmake on the client
    When the user runs "jolt build --remote proj"
    Then the cmake job of "proj" fails with a fingerprint mismatch naming "host cmake"

  @DIST-001-S18
  Scenario: A client with another fingerprint format version is refused when it opens the build
    Given the scheduler's fingerprint format version is 2
    And the client's Jolt has fingerprint format version 1
    When the user runs "jolt build --remote app"
    Then the scheduler refuses the build when it is opened
    And the command exits with exit code 2 and an error naming the scheduler and the versions 1 and 2
    And no job of the build is sent to the scheduler

  @DIST-001-S19
  Scenario: A configuration's toolchain version matches the worker versions it is a prefix of
    Given a configuration "linux-amd64-gcc13" whose toolchain is defined with version "13" (DSL-023)
    And 2 workers report gcc version "13.2.0" with identity "A"
    And 1 worker reports gcc version "13" with identity "B"
    And 3 workers report gcc version "130.1" with identity "D"
    When the user runs "jolt build --remote lib@linux-amd64-gcc13"
    Then every job of the build is fingerprinted with identity "A"
    And no job is assigned to a worker that reports gcc version "130.1"

  @DIST-001-S20
  Scenario: Of identities reported by equally many workers, the smallest digest is chosen
    Given 2 workers report a gcc identity whose digest starts with "1f" and 2 workers report one whose digest starts with "0a"
    When the user runs "jolt build --remote app"
    Then every job of the build is fingerprinted with the identity whose digest starts with "0a"

  @DIST-001-S21
  Scenario: The scheduler counts a worker's free CPUs itself, not from its heartbeats
    Given a single worker with 8 logical CPUs and a CPU limit of 4
    And the scheduler has assigned it 4 compile jobs of "lib" that each declare 1 CPU
    And the worker's heartbeats report 8 free CPUs
    When another compile job of "lib" becomes ready
    Then it isn't assigned to the worker until one of the 4 jobs has finished

  @DIST-001-S22
  Scenario: Each checkout keeps its own index of hashes
    Given two worktrees "a" and "b" of one repository, each built once
    And "src/x.cpp" is changed in "b" only
    When the user runs "jolt build lib" in "a"
    Then only the files of "a" whose size or modification time changed are hashed, and the index of "b" in the local cache is unchanged

  @DIST-001-S23
  Scenario: A deleted file leaves the index
    Given the workspace has been built and "src/old.cpp" is then deleted
    When the user runs "jolt build lib"
    Then the workspace's index in the local cache no longer lists "src/old.cpp"

  @DIST-001-S24
  Scenario: A workspace file changed during the build fails the job that reads it
    Given the build of "lib" has indexed the workspace
    And "src/a.cpp" is changed before the job that compiles it is staged
    When that job is staged
    Then the job fails with an error naming "src/a.cpp" and saying it changed during the build
    And no artifact of that job is stored

  @DIST-001-S25
  Scenario: Toolchain files are hashed again only when they change
    Given "lib" has been built once with the toolchain's compiler unchanged since
    When the user runs "jolt build lib" again after a change to "src/a.cpp"
    Then the compiler's files are not hashed again, and only "src/a.cpp" is

  @DIST-001-S26
  Scenario: A Go job goes only to workers with the chosen go toolchain
    Given the configuration "linux-amd64-gcc" also names the toolchain go, and the task "svc" uses rule.go.executable (GO-001)
    And worker "w1" reports go 1.23.4 and worker "w2" reports no go toolchain
    When the user runs "jolt build --remote svc"
    Then the scheduler chooses the go identity that "w1" reports, and the go.build job of "svc" is assigned to "w1" only

  @DIST-001-S27
  Scenario: A rust job that links with the C/C++ toolchain needs both identities
    Given the configuration "linux-amd64-gcc" also names the toolchain rust, and the task "tool" uses rule.rust.executable (RUST-001)
    And worker "w1" reports the chosen gcc and rust identities, and worker "w2" only the chosen rust identity
    When the user runs "jolt build --remote tool"
    Then the description of the rust.build job of "tool" names the chosen rust and gcc identities, and the job is assigned to "w1" only

  @DIST-001-S28
  Scenario: A cross-compiling rust job gets the host configuration's C/C++ toolchain of its execution platform
    Given the client runs on macos arm64, where the builtin configuration host has the toolchain clang
    And the configuration "linux-arm64" names the toolchains gcc-aarch64 and rust, with the execution platform linux amd64, so that its rust.build job cross-compiles
    And worker "w1" of linux amd64 reports gcc-aarch64, rust and clang
    When the user runs "jolt build --remote tool@linux-arm64"
    Then the client asks the scheduler for the clang toolchain of the platform linux amd64, not of macos arm64
    And the description of the rust.build job of "tool" lists the chosen identities of gcc-aarch64, rust and that clang, in no particular order, and the job is assigned to "w1"

  @DIST-001-S29
  Scenario: A rust job whose target is its execution platform's rustc's host triple doesn't cross-compile, whatever the client has
    Given the client runs on linux amd64 and has no rustc
    And the configuration "linux-arm64" names the toolchains gcc and rust, with the execution platform linux arm64, so that its target is aarch64-unknown-linux-gnu
    And worker "w1" of linux arm64 reports gcc and rust, whose rustc's host triple is aarch64-unknown-linux-gnu
    When the user runs "jolt build --remote tool@linux-arm64"
    Then the description of the rust.build job of "tool" lists the chosen identities of gcc and rust only, and its fingerprint covers no C/C++ toolchain of the configuration host
    And the job is assigned to "w1"

  @DIST-001-S30
  Scenario: A rust job cross-compiles when its execution platform's rustc has another host triple than the client's
    Given the client's rustc has the host triple x86_64-unknown-linux-gnu
    And the configuration "amd64-on-arm" has os = "linux", arch = "amd64" and toolchain = ["gcc-amd64", "rust"], with the execution platform linux arm64, so that its target is x86_64-unknown-linux-gnu
    And worker "w1" of linux arm64 reports gcc-amd64, rust, whose rustc's host triple is aarch64-unknown-linux-gnu, and gcc, the host configuration's kind, whose target is aarch64-linux-gnu
    When the user runs "jolt build --remote tool@amd64-on-arm"
    Then the description of the rust.build job of "tool" lists the chosen identities of gcc-amd64, rust and that gcc, and the job is assigned to "w1"

  @DIST-001-S31
  Scenario: The client runs jobs that the busy cluster would make wait
    Given the client runs on Linux amd64, its gcc has the identity the scheduler chose, and its machine has a CPU limit of 4 and runs nothing else
    And a single registered worker, whose CPUs are all taken by jobs of another build for the next 10 minutes
    And "lib" has 8 compile jobs that each declare 1 CPU
    When the user runs "jolt build --remote lib"
    Then 4 compile jobs of "lib" run on the client's machine at once, without waiting for the worker
    And the build succeeds before the worker has finished the other build's jobs

  @DIST-001-S32
  Scenario: A free worker gets a job before the client
    Given the client runs on Linux amd64 and its gcc has the identity the scheduler chose
    And a single registered worker with 8 free CPUs
    And "lib" has 8 compile jobs that each declare 1 CPU and become ready together
    When the user runs "jolt build --remote lib"
    Then every compile job of "lib" is assigned to the worker
    And none runs on the client's machine

  @DIST-001-S33
  Scenario: -j limits the cluster jobs the client takes
    Given the client runs on Linux amd64, its gcc has the identity the scheduler chose, and its machine has a CPU limit of 16
    And every registered worker's CPUs are taken by jobs of another build for the whole build
    And "lib" has 10 compile jobs that each declare 1 CPU
    When the user runs "jolt build --remote -j 2 lib"
    Then at no time do more than 2 compile jobs of "lib" run on the client's machine

  @DIST-001-S34
  Scenario: A client whose toolchain differs from the cluster's takes no job that uses it
    Given every registered worker reports gcc identity "A", and the client's gcc has identity "B"
    And every registered worker's CPUs are taken by jobs of another build
    When the user runs "jolt build --remote lib"
    Then the compile jobs of "lib" are fingerprinted with identity "A"
    And none of them runs on the client's machine; they run on the workers once their CPUs are free

  @DIST-001-S35
  Scenario: A job the client ran for the cluster is published under the fingerprint a worker would give it
    Given a CI client whose token may write to the shared cache, on Linux amd64 with the gcc identity the scheduler chose
    And "jolt build --remote lib" ran the compile job of "lib/a.cpp" on the client's machine, while every worker was busy
    When another client runs "jolt build --remote lib" with an empty local cache
    Then the lookup of the compile job of "lib/a.cpp" hits in the shared cache
    And the job runs nowhere

  @DIST-001-S36
  Scenario: A client with a read-only token keeps what it runs for the cluster in its local cache
    Given a developer client whose token has read-only access to the shared cache, on Linux amd64 with the gcc identity the scheduler chose
    And every registered worker's CPUs are taken by jobs of another build
    When the compile job of "lib/a.cpp" succeeds on the client's machine in "jolt build --remote lib"
    Then its artifact is in the client's local cache
    And the client uploads no artifact to the shared cache

  @DIST-001-S37
  Scenario: A job that only the client can run doesn't fail after 60 seconds
    Given every registered worker has 32 GiB of memory, and the client's machine, on Linux amd64 with the gcc identity the scheduler chose, has 128 GiB
    And the compile jobs of "lib" declare 64 GiB of memory (DSL-014)
    When the user runs "jolt build --remote lib"
    Then the compile jobs of "lib" run on the client's machine, one at a time
    And the build succeeds

  @DIST-001-S38
  Scenario: With a read-only token, a job that reads what the client ran stays on the client
    Given a developer client whose token has read-only access to the shared cache, on Linux amd64 with the gcc identity the scheduler chose
    And the compile jobs of "lib" ran on the client's machine while every worker was busy
    When the link job of "app", which reads their artifacts, becomes ready while a worker with free CPUs can run it
    Then the link job is assigned to the client, not to the worker
    And the build succeeds

  @DIST-001-S39
  Scenario: --remote-only keeps the client from taking cluster jobs
    Given the client runs on Linux amd64 and its gcc has the identity the scheduler chose
    And every registered worker's CPUs are taken by jobs of another build for the next minute
    When the user runs "jolt build --remote-only lib"
    Then no compile job of "lib" runs on the client's machine
    And the compile jobs of "lib" run on the workers once their CPUs are free

  @DIST-001-S40
  Scenario: --remote-only without a scheduler is an error
    Given jolt.workspace and the user's client.conf name no scheduler
    When the user runs "jolt build --remote-only lib"
    Then the command exits with exit code 2 before the build starts
    And the error names "--remote-only" and says it needs a scheduler in jolt.workspace or client.conf

  @DIST-001-S41
  Scenario: The client's own toolchain is never chosen for the cluster
    Given no registered worker reports a clang identity, and the client runs on Linux amd64 with clang
    And a configuration "linux-amd64-clang"
    And no worker that reports clang registers
    When the user runs "jolt build --remote lib@linux-amd64-clang"
    Then no compile job of "lib" runs on the client's machine
    And after 60 seconds the compile jobs of "lib" fail with an error naming linux/amd64 and clang

  @DIST-001-S42
  Scenario: A python job goes only to workers with the chosen python toolchain
    Given the configuration "linux-amd64-gcc" also names the toolchain python, and the task "tests" uses rule.pytest (PYTHON-002)
    And worker "w1" reports python 3.12.4 and worker "w2" reports no python toolchain
    When the user runs "jolt build --remote tests"
    Then the scheduler chooses the python identity that "w1" reports, and the python.venv and pytest.test jobs of "tests" are assigned to "w1" only

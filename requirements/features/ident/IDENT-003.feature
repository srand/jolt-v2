@IDENT-003
Feature: Reuse a machine's toolchain discovery between runs until the toolchain or its environment changes
  As a developer or a worker
  I want a toolchain discovered once and reused while it is unchanged
  So that a build starts its first job without running every driver again

  Background:
    Given a workspace whose configuration "linux-amd64-gcc" names the toolchain "/opt/tc/bin/g++"
    And "/opt/tc/bin/g++" is a wrapper of the machine's g++ that appends a line to "/tmp/drivers.log" each time it runs
    And "jolt build lib" succeeded once in the workspace

  @IDENT-003-S01
  Scenario: A second build with an unchanged toolchain runs none of its drivers to discover it
    Given "/tmp/drivers.log" is emptied
    When the user runs "jolt build lib" again
    Then "/tmp/drivers.log" is empty
    And every job of "lib" is found in the cache under the fingerprint it had in the first build

  @IDENT-003-S02
  Scenario: A replaced driver is discovered again
    Given "/tmp/drivers.log" is emptied
    And "/opt/tc/bin/g++" is rewritten with the same content, so that its modification time changes
    When the user runs "jolt build lib"
    Then "/tmp/drivers.log" holds the driver's discovery runs
    And every job of "lib" is found in the cache under the fingerprint it had in the first build

  @IDENT-003-S03
  Scenario: A replaced assembler is discovered again
    Given "/tmp/drivers.log" is emptied
    And the as that "/opt/tc/bin/g++" runs is replaced with another as
    When the user runs "jolt build lib"
    Then "/tmp/drivers.log" holds the driver's discovery runs

  @IDENT-003-S04
  Scenario: A program added to a directory discovery searched is noticed
    Given "/tmp/drivers.log" is emptied
    And an executable "ld" is added to "/opt/tc/bin", which the driver's program directories hold before the directory of the ld it ran
    When the user runs "jolt build lib"
    Then "/tmp/drivers.log" holds the driver's discovery runs
    And the toolchain's identity covers "/opt/tc/bin/ld"

  @IDENT-003-S05
  Scenario: A changed PATH is discovered again
    Given "/tmp/drivers.log" is emptied
    When the user runs "jolt build lib" with "/usr/local/bin" added at the front of PATH
    Then "/tmp/drivers.log" holds the driver's discovery runs

  @IDENT-003-S06
  Scenario: --probe-toolchains discovers again though nothing changed
    Given "/tmp/drivers.log" is emptied
    When the user runs "jolt build --probe-toolchains lib"
    Then "/tmp/drivers.log" holds the driver's discovery runs
    And every job of "lib" is found in the cache under the fingerprint it had in the first build

  @IDENT-003-S07
  Scenario: A Nix toolchain is reused while its store paths exist
    Given the configuration's toolchain is the g++ of a Nix shell, whose drivers and PATH lie in /nix/store
    And "jolt build lib" succeeded once in that shell
    When the user runs "jolt build lib" again in that shell
    Then no driver of the toolchain runs before the first job of "lib"

  @IDENT-003-S08
  Scenario: A rust toolchain's discovery is kept too
    Given "ws" has a task that builds with rule.rust.binary, and "jolt build app" in "ws" discovered the rust toolchain on PATH
    When the user runs "jolt build app" in "ws" again, with rustc and cargo unchanged
    Then rustc isn't run to discover the toolchain
    And with -v the output has the line "succeeded toolchain.discover linux-amd64-gcc rust: kept (<time>)"

  @IDENT-003-S09
  Scenario: A rustup proxy's toolchain is discovered on every build
    Given the rustc on PATH is rustup's proxy, and "jolt build app" in "ws" discovered the rust toolchain it selects
    When the user runs "rustup default" to select another toolchain and then "jolt build app" in "ws"
    Then rustc is run to discover the toolchain again, and the job's toolchain identity is the newly selected toolchain's


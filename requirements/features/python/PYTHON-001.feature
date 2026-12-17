@PYTHON-001
Feature: A python toolchain with packages pinned by their hashes
  As a developer whose build steps and tests are written in Python
  I want each configuration to name one interpreter and one set of pinned packages
  So that every machine runs the same Python with the same packages, fetched without network in jobs

  Background:
    Given "rules/requirements.lock" contains:
      """
      pyyaml==6.0.2 \
          --hash=sha256:1c8c2fd0b8a7e0b2a1d5f7e1b3a6c9d4e8f2a0b1c3d5e7f9a2b4c6d8e0f1a3b5
      """
    And that hash is the sha256 of the PyYAML 6.0.2 wheel for cp312 manylinux x86_64 that the index serves
    And "rules/toolchains.rules" defines toolchain py312 : python { version = "3.12"  packages = "requirements.lock" }
    And the configuration "linux-amd64" has os = "linux", arch = "amd64" and toolchain = ["gcc", "py312"]
    And the python3 on PATH is CPython 3.12.4 for linux amd64
    And the test program serves a package index over HTTPS that holds PyYAML 6.0.2's wheels and its source distribution
    And "gen/jolt.build" has the task "gen", whose rule's job runs python { import yaml; ... } (DSL-025)

  @PYTHON-001-S01
  Scenario: A python job imports a package of the configuration's python toolchain
    When the user runs "jolt build gen@linux-amd64"
    Then one python.wheels job fetches the PyYAML 6.0.2 wheel for cp312 manylinux x86_64, and no other file
    And one python.venv job installs it into an environment
    And the python job of "gen" runs the environment's interpreter and imports yaml

  @PYTHON-001-S02
  Scenario: Two configurations with different packages build side by side
    Given "rules/requirements-old.lock" pins pyyaml==5.4.1 with its hash
    And toolchain py312old : python { version = "3.12"  packages = "requirements-old.lock" } is named by the configuration "linux-amd64-old"
    When the user runs "jolt build gen@linux-amd64 gen@linux-amd64-old"
    Then two python.venv jobs run, one per configuration
    And the python job of "gen@linux-amd64" sees yaml 6.0.2 and that of "gen@linux-amd64-old" sees yaml 5.4.1, with different fingerprints

  @PYTHON-001-S03
  Scenario: The environment is found in the cache while the interpreter and the packages file are unchanged
    Given "jolt build gen@linux-amd64" succeeded
    When the user edits the python code of the task "gen" and runs "jolt build gen@linux-amd64"
    Then the python.wheels and python.venv jobs are found in the cache and nothing is fetched

  @PYTHON-001-S04
  Scenario: A wheel whose hash isn't in the packages file fails the job
    Given the index serves a PyYAML 6.0.2 wheel whose sha256 differs from the one in "rules/requirements.lock"
    When the user runs "jolt build gen@linux-amd64"
    Then the python.wheels job fails with an error naming pyyaml, 6.0.2, the expected hash and the actual one
    And no environment is published

  @PYTHON-001-S05
  Scenario: A requirement that isn't pinned is an evaluation error
    Given line 1 of "rules/requirements.lock" is "pyyaml>=6.0 --hash=sha256:1c8c2fd0b8a7e0b2a1d5f7e1b3a6c9d4e8f2a0b1c3d5e7f9a2b4c6d8e0f1a3b5"
    When the user runs "jolt build gen@linux-amd64"
    Then the build fails with an evaluation error naming "rules/requirements.lock", line 1 and the entry "pyyaml>=6.0"

  @PYTHON-001-S06
  Scenario: A package with only a source distribution for the platform is refused
    Given "rules/requirements.lock" pins "pyyaml==6.0.2" with only the hash of its source distribution
    When the user runs "jolt build gen@linux-amd64"
    Then the python.wheels job fails with an error naming pyyaml, 6.0.2 and the tags the interpreter supports, saying that source distributions aren't built

  @PYTHON-001-S07
  Scenario: Without a python toolchain, python jobs run host python3
    Given the configuration "linux-amd64" has toolchain = "gcc"
    When the user runs "jolt build gen@linux-amd64"
    Then no python.wheels or python.venv job runs
    And the python job of "gen" runs host python3 with -I, -S and -B, as DSL-025 says

  @PYTHON-001-S08
  Scenario: An interpreter of another version is not used
    Given the only python3 on PATH is 3.11.9
    When the user runs "jolt build gen@linux-amd64"
    Then the build fails before it starts with an error naming the toolchain "py312", the version "3.12" and the version found, 3.11.9

  @PYTHON-001-S09
  Scenario: A task provides the interpreter
    Given toolchain pyembed : python { task = python.build  packages = "requirements.lock" } is named by the configuration "linux-amd64-embed"
    And the task "python.build" builds CPython and exports export toolchain { kind = python  python = "install/bin/python3" }
    When the user runs "jolt build gen@linux-amd64-embed"
    Then the python.venv job waits for the toolchain artifact of "python.build" and creates the environment with its interpreter
    And the python job of "gen" runs that environment's interpreter

  @PYTHON-001-S10
  Scenario: A dependency of a wheel that the packages file doesn't list fails the job
    Given "rules/requirements.lock" pins "requests==2.32.3" with its hash and none of the packages requests requires
    When the user runs "jolt build gen@linux-amd64"
    Then the python.wheels job fails with an error naming requests, charset-normalizer and "rules/requirements.lock"

  @PYTHON-001-S11
  Scenario Outline: The index comes from the client's PIP_INDEX_URL, https only
    Given the client runs with PIP_INDEX_URL=<value>
    When the user runs "jolt build gen@linux-amd64"
    Then <outcome>

    Examples:
      | value                            | outcome                                                                                         |
      | https://index.example/simple     | the python.wheels job fetches from "https://index.example/simple" and its fingerprint covers it |
      | http://index.example/simple      | the python.wheels job fails without fetching, with an error naming PIP_INDEX_URL and its value |

  @PYTHON-001-S12
  Scenario: The machine's site-packages are not visible
    Given the machine's python3 has the package "requests" in its site-packages, and "rules/requirements.lock" doesn't list it
    When the python job of "gen" runs import requests
    Then the import fails with ModuleNotFoundError and the job fails

  @PYTHON-001-S13
  Scenario: A python toolchain in a configuration with an image root is an evaluation error
    Given the configuration "linux-amd64-img" sets root = task py.env (SANDBOX-008) and toolchain = ["gcc", "py312"]
    When the user runs "jolt build gen@linux-amd64-img"
    Then the build fails with an evaluation error naming the configuration "linux-amd64-img" and the toolchain "py312", saying that python jobs there run the image's python3

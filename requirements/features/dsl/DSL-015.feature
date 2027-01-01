@DSL-015
Feature: Define host programs once and use them in rules
  As a rule author
  I want to run programs installed on the machine by writing use host.<name>
  So that scripts and archivers work, their directories are defined once, and an updated program rebuilds what it produced

  Background:
    Given jolt.workspace sets rules = "build/rules"
    And "build/rules/hosts.rules" contains:
      """
      host python3 {
        switch config.os {
          case "linux" { dirs = ["/usr/lib/python3.12"] }
          case "macos" { dirs = ["/opt/homebrew/lib/python3.12"] }
        }
      }
      """
    And "build/rules/gen.rules" contains:
      """
      rule codegen {
        param script: path
        use host.python3
        job {
          inputs  = [script]
          outputs = ["gen.h"]
          run     = ["${host.python3}", script, "${out}/gen.h"]
        }
      }
      """
    And the task "api" has use rule.codegen { script = "gen.py" }
    And the Linux machine running the job has "/usr/bin/python3" on its PATH

  @DSL-015-S01
  Scenario: A host program used by a rule runs in the sandbox
    When the user runs "jolt build api"
    Then the job runs "/usr/bin/python3" with "gen.py"
    And the job may read "/usr/lib/python3.12"
    And the job succeeds

  @DSL-015-S02
  Scenario: The host program's executable is part of the fingerprint
    Given "jolt build api" has succeeded and its artifact is cached
    And "/usr/bin/python3" is replaced by a different executable
    When the user runs "jolt build api"
    Then the codegen job has a different fingerprint
    And the codegen job is executed

  @DSL-015-S03
  Scenario: The placeholder stays symbolic in the fingerprint
    Given a second Linux machine with python3 at "/opt/py/bin/python3", identical to "/usr/bin/python3"
    When the codegen job's fingerprint is computed on both machines
    Then the fingerprints are equal

  @DSL-015-S04
  Scenario: A host program that isn't on the PATH fails the job
    Given the machine running the job has no "python3" on its PATH
    When the user runs "jolt build api"
    Then the codegen job fails
    And the error names "python3" and the machine

  @DSL-015-S05
  Scenario: Using an undefined host program is an error
    Given "build/rules/gen.rules" has use host.perl on line 3 and no host perl is defined
    When the task "api" is evaluated
    Then evaluation fails
    And the error names "host.perl" and "build/rules/gen.rules" line 3

  @DSL-015-S06
  Scenario: Two definitions of one host program are an error
    Given "build/rules/more.rules" also defines host python3 on line 1
    When the task "api" is evaluated
    Then evaluation fails
    And the error names "build/rules/hosts.rules" line 1 and "build/rules/more.rules" line 1

  @DSL-015-S07
  Scenario: A relative directory in a definition is an error
    Given the definition of host python3 has dirs = ["lib/python3"] on line 2 of "build/rules/hosts.rules"
    When the task "api" is evaluated
    Then evaluation fails
    And the error names "lib/python3" and "build/rules/hosts.rules" line 2

  @DSL-015-S08
  Scenario: A directory relative to the executable is found beside it
    Given "build/rules/hosts.rules" defines host cmake with dirs = ["../share/cmake-*"]
    And cmake resolves to "/opt/cmake/bin/cmake", a link to "/nix/store/abc-cmake-4.1/bin/cmake", beside "/nix/store/abc-cmake-4.1/share/cmake-4.1"
    When a job of a rule that uses host.cmake runs
    Then the job can read "/nix/store/abc-cmake-4.1/share/cmake-4.1"

  @DSL-015-S09
  Scenario: In a Nix shell, a host program in a store path is identified by its store path name
    Given jolt.workspace names a Nix shell whose PATH finds python3 at "/nix/store/k2v8q1-python3-3.12.4/bin/python3", a store path of the shell's closure
    And a second machine in the same nix-shell holds "/nix/store/k2v8q1-python3-3.12.4" (DIST-005)
    When the codegen job's fingerprint is computed on both machines
    Then the fingerprints are equal
    And the identity of host python3 is "k2v8q1-python3-3.12.4" with "bin/python3", without hashing the executable

  @DSL-015-S10
  Scenario: A task grants a host program to one rule's jobs in its use block
    Given the task "lib" uses rule.cxx.library and has use rule.googletest.run { use host.sh }
    When the user runs "jolt build lib"
    Then the googletest.run job may run sh and sh's identity is part of its fingerprint
    And the compile jobs of rule.cxx.library can't run sh

  @DSL-015-S11
  Scenario: Apple's stand-in for make is replaced by the tool it runs
    Given a macOS machine whose PATH finds make at "/usr/bin/make", one of Apple's stand-ins
    And "xcrun -f make" prints "/Applications/Xcode.app/Contents/Developer/usr/bin/make"
    When a job of a rule that uses host.make runs
    Then the job runs "/Applications/Xcode.app/Contents/Developer/usr/bin/make"
    And the identity of host make is the content hash of that file, not of "/usr/bin/make"

  @DSL-015-S12
  Scenario: On macOS, a job reads a Homebrew program's data by the paths of Homebrew's links
    Given a macOS machine whose PATH finds aclocal at "/opt/homebrew/bin/aclocal", a link to "/opt/homebrew/Cellar/automake/1.20/bin/aclocal"
    And "/opt/homebrew/share/automake-1.20" is a link to "/opt/homebrew/Cellar/automake/1.20/share/automake-1.20"
    And "/opt/homebrew/share/aclocal" is a directory that holds the link "libtool.m4" to a file of the package libtool
    When a job of a rule that uses host.aclocal, whose dirs are "../share/automake-*" and "../share/aclocal*", runs
    Then the job can read the files below "/opt/homebrew/share/automake-1.20" and "/opt/homebrew/share/aclocal/libtool.m4"
    And it can't read "/opt/homebrew/share/man"

@IDENT-001
Feature: Compute a job's fingerprint identically on every machine
  As anyone who shares the cache
  I want equal influences to give equal fingerprints everywhere
  So that cache hits are shared and workers can check fingerprints exactly

  Background:
    Given a workspace whose default configuration is "linux-amd64-gcc"
    And a task "gen" whose job declares the inputs "gen/a.txt" and "gen/b.txt" and runs ["${host.python3}", "gen.py"]

  @IDENT-001-S01
  Scenario: The fingerprint is a 64-character BLAKE3 hash
    When the fingerprint of the job is computed
    Then it is 64 lower-case hexadecimal characters

  @IDENT-001-S02
  Scenario: Different machines and checkout paths give the same fingerprint
    Given the same commit is checked out at "/home/alice/ws" on one Linux machine and at "/srv/ci/ws" on another
    And both machines have identical toolchains and python3
    When each machine computes the fingerprint of the job
    Then the fingerprints are equal

  @IDENT-001-S03
  Scenario: A Windows client and a Linux worker agree on a Linux job's fingerprint
    Given a Windows client computes the fingerprint of the job using the toolchain identity the worker reported
    When a Linux worker recomputes the fingerprint from what it staged
    Then the fingerprints are equal

  @IDENT-001-S04
  Scenario Outline: What changes a fingerprint
    Given the fingerprint of the job is known
    When <change>
    Then the fingerprint <result>

    Examples:
      | change                                                   | result         |
      | one byte of "gen/a.txt" changes                          | changes        |
      | "gen/a.txt" is renamed to "gen/c.txt"                    | changes        |
      | "gen/a.txt" gets its owner execute bit set               | changes        |
      | "gen/a.txt" is touched without changing its content      | doesn't change |
      | "gen/a.txt" gets group write permission                  | doesn't change |
      | "gen/a.txt" is converted from LF to CRLF line endings     | changes        |
      | the inputs are declared as ["gen/b.txt", "gen/a.txt"]    | doesn't change |
      | the command's arguments are swapped                      | changes        |

  @IDENT-001-S05
  Scenario: A symbolic link input is identified by its target string
    Given "gen/a.txt" is a symbolic link to "real.txt"
    And the fingerprint of the job is known
    When the content of "gen/real.txt" changes
    Then the fingerprint doesn't change
    But when the link is changed to point to "other.txt", the fingerprint changes

  @IDENT-001-S06
  Scenario: A changed system header changes the toolchain identity
    Given a compile job of a task that uses rule.cxx.library
    And its fingerprint is known
    When a header in one of gcc's default include directories changes
    Then the toolchain identity changes
    And the compile job's fingerprint changes

  @IDENT-001-S07
  Scenario: An unrelated library install doesn't change the toolchain identity
    Given the toolchain identity of gcc is known
    When an unrelated shared library is added to "/usr/lib/x86_64-linux-gnu"
    Then the toolchain identity doesn't change

  @IDENT-001-S08
  Scenario: A changed C++ runtime library changes the toolchain identity
    Given the toolchain identity of gcc is known
    When the libstdc++.so that gcc reports for linking changes
    Then the toolchain identity changes

  @IDENT-001-S09
  Scenario: A Jolt upgrade without a format change keeps fingerprints
    Given a fingerprint computed by one Jolt release with fingerprint format version 1
    When a later Jolt release with fingerprint format version 1 computes the fingerprint of the same job
    Then the fingerprints are equal

  @IDENT-001-S10
  Scenario: A new fingerprint format version changes every fingerprint
    Given a fingerprint computed with fingerprint format version 1
    When a Jolt release with fingerprint format version 2 computes the fingerprint of the same job
    Then the fingerprints differ

  @IDENT-001-S11
  Scenario: A go toolchain is the go on PATH, identified by its GOROOT
    Given "/usr/local/bin/go" on PATH is a symbolic link to "/usr/local/go/bin/go"
    And go env GOROOT prints "/usr/local/go" and go env GOVERSION prints "go1.23.4"
    When the toolchain identity of go is computed
    Then it is made of the kind go, the version "1.23.4" and the content hash of every file under "/usr/local/go"

  @IDENT-001-S12
  Scenario: A changed file under GOROOT changes the go toolchain identity
    Given the toolchain identity of go is known
    When "/usr/local/go/src/fmt/print.go" changes
    Then the toolchain identity changes, and the go.build jobs that use it get other fingerprints

  @IDENT-001-S13
  Scenario: The files under GOROOT are hashed again only when one changes
    Given the toolchain identity of go is known on this machine
    When the user runs "jolt build svc" again without changing a file under GOROOT
    Then no file under GOROOT is hashed again and the identity is the same

  @IDENT-001-S14
  Scenario: A go from the Nix store is identified by its store paths
    Given the build has a Nix environment whose PATH has go from "/nix/store/k2b9x-go-1.23.4/bin/go"
    When the toolchain identity of go is computed
    Then it is made of the kind go, the version "1.23.4" and the sorted names of its store paths, and no file under its GOROOT is hashed

  @IDENT-001-S15
  Scenario: The client's PATH doesn't choose a toolchain's as, ld and ar
    Given the configuration's toolchain is the machine's gcc, /usr/bin/g++
    And the client's PATH has first a directory with other programs named as, ld and ar, as a Nix shell's PATH has
    When the toolchain identity of gcc is computed
    Then it covers /usr/bin/as and /usr/bin/ld and no program of that directory
    And its archiver, which cxx.archive runs, is /usr/bin/x86_64-linux-gnu-ar, of the directory of its driver, and not the ar of that directory
    And it is the same as without that directory on PATH

  @IDENT-001-S16
  Scenario: A static link's and libc++'s files are part of a clang toolchain's identity
    Given the configuration's toolchain is the machine's clang, /usr/bin/clang++, with which -stdlib=libc++ works
    When the toolchain identity of clang is computed
    Then it covers libc.a, and libm.a and the files it names, of its static link
    And libc++.so, libc++.so.1 and libc++abi.so of its libc++ link
    And the files of /usr/lib/llvm-21/include/c++/v1

  @IDENT-001-S17
  Scenario: Homebrew's GCC uses the assembler, linker and archiver of Xcode
    Given a macOS machine whose g++-16 is Homebrew's, with no as, ld or ar in its program directories or beside it
    And "xcrun -f ar" prints "/Applications/Xcode.app/Contents/Developer/Toolchains/XcodeDefault.xctoolchain/usr/bin/ar"
    When the user builds a C/C++ library with that toolchain
    Then the build succeeds
    And the toolchain's identity covers the content hash of that ar

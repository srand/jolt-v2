@SANDBOX-001
Feature: Confine each job to its declared inputs, its output directory and no network
  As anyone who shares the cache
  I want every job confined to what its fingerprint covers
  So that a cached artifact never depends on something hidden

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "gen" whose job declares the input "gen/in.txt" and the output "out.txt"
    And unless a scenario says otherwise, the job runs on a Linux machine
    And the file "ws/gen/secret.txt" exists and is not declared as an input

  @SANDBOX-001-S01
  Scenario: A job that stays inside its sandbox succeeds
    Given the job copies its input to "${out}/out.txt" with the host program "cp", which its rule uses (use host.cp)
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds
    And its artifact holds "out.txt"

  @SANDBOX-001-S02
  Scenario: Reading an existing undeclared file fails the job even if its command succeeds
    Given the job's command reads "ws/gen/secret.txt", ignores the error and exits with 0
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails
    And the error names the job, the path "ws/gen/secret.txt" and the access "read"
    And no artifact is published for the job

  @SANDBOX-001-S03
  Scenario: Undeclared paths look as if they don't exist
    Given the job's command checks whether "ws/gen/secret.txt" exists
    When the user runs "jolt build gen" in "ws"
    Then the command sees that "ws/gen/secret.txt" doesn't exist

  @SANDBOX-001-S04
  Scenario: Probing a path that doesn't exist isn't a violation
    Given the job's command tries to open "/opt/nothing-here/config" and continues when it isn't found
    And "/opt/nothing-here" doesn't exist on the machine
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds

  @SANDBOX-001-S05
  Scenario: Writing outside the output directory fails the job
    Given the job's command writes "ws/gen/generated.h"
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails
    And the error names the job, the path "ws/gen/generated.h" and the access "write"

  @SANDBOX-001-S06
  Scenario: Running an undeclared host program fails the job
    Given the job runs ["sh", "-c", "echo hi"] and its rule doesn't use host.sh
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails
    And the error names the access "execute" and the path of "sh"

  @SANDBOX-001-S07
  Scenario: The private loopback interface works
    Given the job's command starts a server on 127.0.0.1 port 8080 and connects to it
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds

  @SANDBOX-001-S08
  Scenario Outline: Reaching beyond loopback fails the job
    Given the job's command <attempt>
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails
    And the error names the job and "<target>"

    Examples:
      | attempt                                 | target          |
      | connects to 93.184.216.34 port 443      | 93.184.216.34   |
      | looks up the host name "example.com"    | example.com     |

  @SANDBOX-001-S09
  Scenario: The environment is minimal and fixed
    Given the client was started with the environment variable "SECRET_TOKEN" set
    And the job's command prints its environment
    When the user runs "jolt build gen" in "ws"
    Then the job's environment has LANG=C.UTF-8 and TZ=UTC
    And HOME and TMPDIR point to empty private directories, /jolt/home and /jolt/tmp
    And the job's environment has no variable "SECRET_TOKEN"

  @SANDBOX-001-S10
  Scenario: Processes left behind are killed when the command ends
    Given the job's command starts a background process that runs for 1 hour, then exits with 0
    When the user runs "jolt build gen" in "ws"
    Then the background process is no longer running when the job finishes

  @SANDBOX-001-S11
  Scenario: A missing declared output fails the job
    Given the job's command exits with 0 without writing "out.txt"
    When the user runs "jolt build gen" in "ws"
    Then the job fails
    And the error names the job and the missing output "out.txt"

  @SANDBOX-001-S12
  Scenario: Undeclared files in the output directory are left out of the artifact
    Given the job's command writes "out.txt" and "scratch.tmp" in "${out}"
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds
    And its artifact holds "out.txt" and not "scratch.tmp"

  @SANDBOX-001-S13
  Scenario: On macOS, an undeclared path is denied but still fails the job
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And the job's command reads "ws/gen/secret.txt", ignores the error and exits with 0
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command gets a permission error for "ws/gen/secret.txt"
    And the job fails
    And the error names the job, the path "ws/gen/secret.txt" and the access "read"

  @SANDBOX-001-S14
  Scenario: On Windows, an undeclared path is blocked without failing the job
    Given a configuration "windows-amd64-msvc" and a Windows machine with msvc
    And the job's command reads "ws\gen\secret.txt", ignores the error and exits with 0
    When the user runs "jolt build gen@windows-amd64-msvc" in "ws"
    Then the command gets an access-denied error for "ws\gen\secret.txt"
    And the job succeeds

  @SANDBOX-001-S15
  Scenario: A Go job can read its toolchain's GOROOT
    Given the go toolchain's GOROOT is "/usr/local/go", outside the workspace
    And the task "svc" uses rule.go.executable (GO-001)
    When the user runs "jolt build svc"
    Then the go.build job reads the standard library below "/usr/local/go/src" without breaking a sandbox rule

  @SANDBOX-001-S16
  Scenario: A job can't change a dependency artifact
    Given a task "lib" whose artifact holds "lib.a"
    And "gen" depends on "lib" and its command appends to the staged "lib.a"
    When the user runs "jolt build --audit gen" in "ws"
    Then the command gets a permission or read-only file system error for "lib.a"
    And the job fails
    And the local cache's "lib.a" of "lib" is unchanged

  @SANDBOX-001-S17
  Scenario: A large dependency artifact is staged without a file per job
    Given a task "sdk" whose artifact holds 10,000 files
    And 20 jobs of "gen" read files of the artifact of "sdk"
    When the user runs "jolt build gen" in "ws" on Linux
    Then every job sees the artifact's files at the same paths as before
    And no job's staging directory holds a file or link of the artifact
    And each file of the artifact in the local cache still has a link count of 1

  @SANDBOX-001-S18
  Scenario: A job of a machine toolchain can't link an undeclared system library
    Given the configuration's toolchain is the machine's clang, /usr/bin/clang++, which reports the library directories /usr/lib/gcc/x86_64-linux-gnu/16 and /usr/lib/x86_64-linux-gnu
    And /usr/lib/x86_64-linux-gnu holds libz.so and libz.a
    And the task "app" uses rule.cxx.executable with cxx.libs = ["z"] and requires no system library
    When the user runs "jolt build app"
    Then its cxx.compile job finds <iostream> of the GCC installation in /usr/lib/gcc/x86_64-linux-gnu/16
    And its cxx.link job fails: libz.so and libz.a of /usr/lib/x86_64-linux-gnu aren't in its sandbox
    And without cxx.libs = ["z"] the build succeeds, linking with the runtime files Scrt1.o, crti.o, crtn.o, libc.so, libm.so and libgcc_s.so.1 of /usr/lib/x86_64-linux-gnu

  @SANDBOX-001-S19
  Scenario: A -static link with the machine's gcc builds
    Given the configuration's toolchain is the machine's gcc, /usr/bin/g++, whose library directory /usr/lib/x86_64-linux-gnu holds libc.a, and libm.a, a linker script that names libm-2.43.a and libmvec.a
    And the task "app" uses rule.cxx.executable with cxx.ldflags = ["-static"]
    When the user runs "jolt build app"
    Then its cxx.link job reads crt1.o, crti.o, crtn.o, libc.a, libm.a, libm-2.43.a and libmvec.a of /usr/lib/x86_64-linux-gnu and crtbeginT.o of the compiler's own directory
    And the build succeeds, and app is a static executable that prints "hello"

  @SANDBOX-001-S20
  Scenario: A toolchain that can't link statically is no error
    Given the configuration's toolchain is a clang whose library directories hold no libc.a, so that its static link fails
    And the task "app" uses rule.cxx.executable
    When the user runs "jolt build app"
    Then the build succeeds, the toolchain having no runtime files of a static link
    And with cxx.ldflags = ["-static"] its cxx.link job fails with its linker's error

  @SANDBOX-001-S21
  Scenario: A libc++ program with the machine's clang builds
    Given the configuration's toolchain is the machine's clang, /usr/bin/clang++, with which -stdlib=libc++ works and which reports the include directory /usr/lib/llvm-21/include/c++/v1 with -stdlib=libc++
    And the task "app" uses rule.cxx.executable with cxx.flags = ["-stdlib=libc++"] and cxx.ldflags = ["-stdlib=libc++"], and its main.cpp includes <iostream>
    When the user runs "jolt build app"
    Then its cxx.compile job finds <iostream> in /usr/lib/llvm-21/include/c++/v1
    And its cxx.link job reads libc++.so, libc++.so.1 and libc++abi.so of /usr/lib/x86_64-linux-gnu
    And the build succeeds, and app prints "hello"

  @SANDBOX-001-S22
  Scenario: A cross toolchain's job can't link an undeclared library of /usr/<triple>/lib
    Given the configuration's toolchain is a cross toolchain for aarch64-linux-gnu, which reports the library directories /usr/lib/gcc-cross/aarch64-linux-gnu/14 and /usr/aarch64-linux-gnu/lib
    And /usr/aarch64-linux-gnu/lib holds crt1.o, libc.so and libz.so
    And the task "app" uses rule.cxx.executable with cxx.libs = ["z"] and requires no system library
    When the user runs "jolt build app"
    Then its cxx.link job fails: libz.so of /usr/aarch64-linux-gnu/lib isn't in its sandbox
    And without cxx.libs = ["z"] the build succeeds, linking with crt1.o and libc.so of /usr/aarch64-linux-gnu/lib

  @SANDBOX-001-S23
  Scenario: A machine clang toolchain links with the machine's ld inside a Nix shell
    Given the user works in a Nix shell whose PATH has first a directory with ld, a wrapper script of the Nix store that a machine toolchain's job can't run
    And the configuration's toolchain is the machine's clang, /usr/bin/clang++, whose program directories hold no ld
    When the user runs "jolt build app"
    Then its cxx.link job's clang runs /usr/bin/ld, of the directory of its driver
    And the build succeeds

  @SANDBOX-001-S24
  Scenario: Looking for hidden system files isn't a violation
    Given "/etc/ssl" and "/sys/kernel/mm/transparent_hugepage/enabled" exist on the machine
    And the job's command checks whether "/etc/ssl" exists, tries to read "/sys/kernel/mm/transparent_hugepage/enabled", tries to open "/dev/tty" for reading and writing and looks for "git" in each directory of PATH, continuing when each isn't found
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds

  @SANDBOX-001-S25
  Scenario: Running a hidden program fails the job wherever it is
    Given "/usr/bin/git" exists on the machine and the job's rule doesn't use host.git
    And the job's command runs "/usr/bin/git --version", ignores the error and exits with 0
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails
    And the error names the job, the path "/usr/bin/git" and the access "execute"

  @SANDBOX-001-S26
  Scenario: A job sees its own directories at fixed paths
    Given the user who runs the client is named "alice", and the local cache is "/home/alice/.cache/jolt"
    And the job's command prints ${out}, HOME and TMPDIR and lists "/" and "/jolt"
    When the user runs "jolt build gen" in "ws"
    Then the job prints "/jolt/out", "/jolt/home" and "/jolt/tmp"
    And "/jolt" holds no directory of the local cache, and the name "alice" appears in none of these paths

  @SANDBOX-001-S27
  Scenario: A Python program doesn't try to write bytecode next to its read-only modules
    Given the job's command runs a Python program whose modules are in a read-only directory without __pycache__
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds and reports no violation
    And its environment holds PYTHONDONTWRITEBYTECODE=1

  @SANDBOX-001-S28
  Scenario: A search of PATH that tries a program the job can't run before one it can is no violation
    Given the job's PATH is "/usr/bin:/bin", where the job can run "/bin/sh" but not "/usr/bin/sh", which exists on the machine
    And the job's command runs "sh -c true" through execvp
    When the user runs "jolt build gen" in "ws"
    Then the job succeeds and reports no violation

  @SANDBOX-001-S29
  Scenario: A search of PATH that finds no program the job can run reports what exists on the machine
    Given the job's PATH is "/usr/bin", where the job can't run "/usr/bin/sh", which exists on the machine
    And the job's command runs "sh -c true" through execvp
    When the user runs "jolt build --audit gen" in "ws"
    Then the job fails with an error saying the sandbox forbids "execute /usr/bin/sh"

  @SANDBOX-001-S30
  Scenario: A job runs a program built against the system's libstdc++
    Given the configuration's toolchain is the machine's glibc gcc, which links "tests" dynamically against libstdc++.so.6 in /usr/lib/x86_64-linux-gnu
    And the task "unittests" has a workspace rule job whose command runs the bin artifact's program of "tests"
    When the user runs "jolt build unittests" in "ws"
    Then the program runs in the job's sandbox and the job succeeds
    And the job can't read libbz2.so.1.0 in /usr/lib/x86_64-linux-gnu, which neither the program nor the toolchain's programs load

  @SANDBOX-001-S31
  Scenario: On macOS, an audit names the program and the port of a blocked connection
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And the job's command runs "nc" to connect to 93.184.216.34 port 443, ignores the error and exits with 0
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the connection fails
    And the job fails
    And the error names the job, the program "nc" and the port 443

  @SANDBOX-001-S32
  Scenario: On macOS, only checking whether an undeclared path exists isn't reported
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And the job's command only checks, with access(2) and F_OK, whether "ws/gen/secret.txt" exists
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command sees that "ws/gen/secret.txt" exists
    And the job succeeds

  @SANDBOX-001-S33
  Scenario: On macOS, a job can list its working directory
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And the job's command lists its working directory, which holds the undeclared "secret.txt"
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command sees the name "secret.txt"
    And the job succeeds

  @SANDBOX-001-S34
  Scenario: On macOS, reading the text encoding settings of Apple's frameworks isn't reported
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And the user's home directory has a file ".CFUserTextEncoding"
    And the job's command reads that file, ignores the error and exits with 0
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command gets a permission error for the file
    And the job succeeds

  @SANDBOX-001-S35
  Scenario: On macOS, the machine's own addresses are loopback
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And a service listens on port 8080 of the machine's address 192.168.1.20
    And the job's command connects to 192.168.1.20 port 8080
    When the user runs "jolt build gen@macos-arm64-clang" in "ws"
    Then the connection succeeds

  @SANDBOX-001-S36
  Scenario: On macOS, a job can list a directory that holds a file it can read
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And the user's account is an administrator of the machine
    And "ws/rules" holds "gen.py", an input of the job, and the undeclared "secret.txt"
    And the job's command lists "ws/rules"
    When the user runs "jolt build --audit gen@macos-arm64-clang" in "ws"
    Then the command sees the names "gen.py" and "secret.txt"
    And the job succeeds

  @SANDBOX-001-S37
  Scenario: On macOS, what a job writes doesn't name its private directory
    Given a configuration "macos-arm64-clang" and a macOS machine with clang
    And a job that a rule shows its build directory at "/jolt/build"
    And its command writes the path of its working directory to "where.txt", and prints it
    When the user runs "jolt build gen@macos-arm64-clang" in "ws"
    Then the job's working directory is "/private/tmp/jolt-job-<id>/build", where <id> is 12 characters
    And the output "where.txt" holds "/private/tmp/jolt-job-000000000000/build"
    And the build shows "/jolt/build"

  @SANDBOX-001-S38
  Scenario: On macOS, a program links the names of the standard C library
    Given a macOS machine and a gcc toolchain
    And the task "app" uses rule.cxx.executable with ldflags = ["-lm", "-lpthread", "-lc"] and requires no system library
    When the user runs "jolt build app"
    Then the link of "app" succeeds

  @SANDBOX-001-S39
  Scenario: On macOS, an audit doesn't report dsymutil's search for an application bundle
    Given a configuration "macos-arm64-clang" and a macOS machine with Apple's clang
    And the user's account is an administrator of the machine
    And the task "app" uses rule.cxx.executable with cxx.split_debug = true
    When the user runs "jolt build --audit app@macos-arm64-clang" in "ws"
    Then the build succeeds
    And debug holds "app.dSYM"

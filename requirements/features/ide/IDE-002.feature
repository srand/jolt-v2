@IDE-002
Feature: Write a compilation database of the requested tasks and their dependencies with jolt generate compdb
  As a C or C++ developer
  I want one compile_commands.json for what I'm working on, with every path real on my machine
  So that clangd completes, checks and navigates my code and its dependencies' headers

  Background:
    Given a workspace at "/home/dev/ws" with the configuration "linux-amd64-gcc" as its default
    And "lib/jolt.build" defines a task "lib" that uses rule.cxx.library with cxx.sources = ["a.cpp", "b.cpp"] and exports the headers incpaths ["include"]
    And "app/jolt.build" defines a task "app" that uses rule.cxx.executable with cxx.sources = ["main.cpp"] and requires = [lib]

  @IDE-002-S01
  Scenario: The database merges the requested task's compiles with its dependencies'
    When the user runs "jolt generate compdb app"
    Then "/home/dev/ws/compile_commands.json" holds 3 entries, for "app/main.cpp", "lib/a.cpp" and "lib/b.cpp" in that order
    And the entry for "app/main.cpp" has the directory "/home/dev/ws/app" and an argument "-I/home/dev/ws/lib/include"
    And no compile job ran, and no object was built
    And the last line printed names "/home/dev/ws/compile_commands.json" and 3 entries

  @IDE-002-S02
  Scenario: A dependency's generated headers are placed where the entries name them
    Given a task "msgs" that uses rule.protobuf.cxx on "msgs.proto", and "app" also requires msgs
    When the user runs "jolt generate compdb app"
    Then the job that generates "msgs.pb.h" ran, and no compile of "msgs.pb.cc" ran
    And the entry for "app/main.cpp" has an -I argument below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/msgs/"
    And "msgs.pb.h" exists in that directory
    And the database has an entry for "msgs.pb.cc" whose file exists below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/msgs/"

  @IDE-002-S03
  Scenario: A native-mode CMake project's compiles are entries in its assembled build directory
    Given a task "zlib" that uses rule.cmake with cmake.srcdir = "third_party/zlib", whose configure writes "zconf.h" in the build directory
    When the user runs "jolt generate compdb zlib"
    Then the configure and import jobs of "zlib" ran, and no imported compile ran
    And each entry's directory is the same directory below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/zlib/", which holds "zconf.h"
    And the entry for "deflate.c" has the file "/home/dev/ws/third_party/zlib/deflate.c"

  @IDE-002-S04
  Scenario: A native-mode Meson project's compiles are entries
    Given a task "pixman" that uses rule.meson with meson.srcdir = "third_party/pixman"
    When the user runs "jolt generate compdb pixman"
    Then the database has an entry for each source that the project's build.ninja compiles, with deps = gcc
    And each header that those compiles read from the build directory exists below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/pixman/"

  @IDE-002-S05
  Scenario: An opaque job's compiles are recorded when it builds and reused from the cache
    Given a task "z" that uses rule.cmake with cmake.opaque = true and cmake.srcdir = "third_party/zlib"
    And "jolt build z" has succeeded
    When the user runs "jolt generate compdb z"
    Then no job's command ran, because the cmake job of "z" hit in the local cache
    And the database has an entry for "deflate.c" whose file is "/home/dev/ws/third_party/zlib/deflate.c"
    And "zconf.h", which the project's configure generated, exists in the directory an -I argument of that entry names below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/z/"
    And "jolt inspect -vv z" shows the same fingerprint for the cmake job as before the recording was read

  @IDE-002-S06
  Scenario: The C files of a Go program with cgo are entries
    Given a task "svc" that uses rule.go.executable with go.cgo = true and a package with "hash.c"
    When the user runs "jolt generate compdb svc"
    Then the go.build job of "svc" ran or hit, and the database has an entry for "hash.c" with the file below "/home/dev/ws/"
    And every header that the entry's compile read below the job's temp directory, such as "_cgo_export.h", exists in a directory an -I argument names below "/home/dev/ws/.jolt/compdb/linux-amd64-gcc/svc/"

  @IDE-002-S07
  Scenario: The C files that a Rust build script compiles with cc are entries
    Given a task "codec" that uses rule.rust.executable with rust.cc = true, whose build script compiles "csrc/fast.c"
    When the user runs "jolt generate compdb codec"
    Then the database has an entry for "fast.c" whose arguments start with the C driver of the configuration's toolchain

  @IDE-002-S08
  Scenario: A toolchain from a task is placed, and its system include directories are named
    Given the configuration "sdk" whose toolchain is a gcc cross compiler for aarch64 exported by the task "poky_sdk" (DSL-016)
    When the user runs "jolt generate compdb app@sdk"
    Then the entry for "app/main.cpp" starts with the driver below "/home/dev/ws/.jolt/compdb/sdk/poky_sdk/toolchain/"
    And it has "-nostdinc" right after the driver, and neither "--target" nor "-nostdlibinc"
    And each of its -isystem arguments names an existing directory below "/home/dev/ws/.jolt/compdb/sdk/poky_sdk/toolchain/"
    And the only run of a driver of "poky_sdk" to write the database was in a sandboxed job

  @IDE-002-S09
  Scenario: Paths inside a configuration's image are placed under its root
    Given the configuration "deb" with root = task debian.img, whose image has "/usr/bin/gcc" and "/usr/include/stdio.h"
    When the user runs "jolt generate compdb app@deb"
    Then the entry for "app/main.cpp" starts with "/home/dev/ws/.jolt/compdb/deb/root/usr/bin/gcc"
    And it has an -isystem argument "/home/dev/ws/.jolt/compdb/deb/root/usr/include"
    And "/home/dev/ws/.jolt/compdb/deb/root/usr/include/stdio.h" exists

  @IDE-002-S10
  Scenario: Module interfaces are compiled for the compiles that import them
    Given "lib" uses rule.cxx.library with cxx.modules = true, where "a.cpp" imports the module that "m.cppm" exports, with clang as its toolchain
    When the user runs "jolt generate compdb lib@linux-amd64-clang"
    Then the compile of "m.cppm" ran, and the compiles of "a.cpp" and "b.cpp" didn't
    And the module file that the entry for "a.cpp" names exists below "/home/dev/ws/.jolt/compdb/linux-amd64-clang/lib/"
    And the database has no entry for a cxx.scan job

  @IDE-002-S11
  Scenario: -o writes the database elsewhere
    When the user runs "jolt generate compdb -o build/cc.json app" in "/home/dev/ws"
    Then "/home/dev/ws/build/cc.json" holds the 3 entries of S01
    And "/home/dev/ws/compile_commands.json" doesn't exist

  @IDE-002-S12
  Scenario: An -o path whose directory doesn't exist is refused before anything runs
    When the user runs "jolt generate compdb -o missing/cc.json app"
    Then it fails with exit code 2 and an error naming "missing/cc.json"
    And no job ran

  @IDE-002-S13
  Scenario: A failed job leaves the earlier database unchanged
    Given "jolt generate compdb app" has written "compile_commands.json"
    And "msgs.proto", which the generator of "msgs" reads, has a syntax error, and "app" requires msgs
    When the user runs "jolt generate compdb app"
    Then it fails with the exit code jolt build gives a failed job, and shows the generator's error
    And "compile_commands.json" and ".jolt/compdb" are as the earlier run left them

  @IDE-002-S14
  Scenario: A request without compiles writes an empty database and warns
    Given a task "docs" that uses rule.archive only and requires nothing
    When the user runs "jolt generate compdb docs"
    Then "compile_commands.json" holds an empty array
    And a warning names "docs" and says that it and its dependencies have no C or C++ compiles

  @IDE-002-S15
  Scenario: jolt build leaves the database alone, and jolt clean removes what it placed
    Given "jolt generate compdb app" has succeeded
    When the user runs "jolt build app" and then "jolt clean --yes"
    Then after "jolt build app", "compile_commands.json" and ".jolt/compdb" are unchanged
    And after "jolt clean --yes", ".jolt/compdb" doesn't exist and "compile_commands.json" is unchanged

  @IDE-002-S16
  Scenario Outline: Build options that don't apply are usage errors
    When the user runs "jolt generate compdb <option> app"
    Then it fails with the usage error for an unknown option naming "<option>"

    Examples:
      | option   |
      | --force  |
      | --remote |

  @IDE-002-S17
  Scenario: A source compiled by two task instances has an entry for each
    Given "app" also requires lib:debug=true, whose cxx.defines are ["DEBUG"]
    When the user runs "jolt generate compdb app"
    Then the database has 2 entries for "lib/a.cpp", the one without "-DDEBUG" first, since lib comes first in app's dependency order

  @IDE-002-S18
  Scenario: A gcc toolchain's entries are commands its driver accepts
    Given the configuration "linux-amd64-gcc" whose toolchain is gcc, and "app/main.cpp" includes <string>
    When the user runs "jolt generate compdb app"
    Then the entry for "app/main.cpp" has "-nostdinc" right after the driver, then an -isystem argument for each of the toolchain's C++ system include directories, in its search order
    And it has neither "--target" nor "-nostdlibinc"
    And the entry's driver, run with the entry's arguments and -fsyntax-only in place of its output, succeeds

  @IDE-002-S19
  Scenario: A clang toolchain's entries keep clang's builtin headers and name its target
    Given the configuration "linux-amd64-clang" whose toolchain is clang, and "app/main.cpp" includes <string> and <immintrin.h>
    When the user runs "jolt generate compdb app@linux-amd64-clang"
    Then the entry for "app/main.cpp" has "--target=" with the target clang reports and "-nostdlibinc" right after the driver
    And the entry's driver, run with the entry's arguments and -fsyntax-only in place of its output, succeeds

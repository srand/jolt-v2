@MESON-001
Feature: Build and install a Meson project with rule.meson and use it from C/C++ tasks
  As a recipe author
  I want to build a third-party Meson project with one rule
  So that C/C++ tasks link its libraries or run its programs without rewriting its build

  Background:
    Given "third_party/pix/src" holds a Meson project whose meson.build builds and installs the library "pix", its header "pix.h" and the program "pixtool"
    And "third_party/pix/jolt.build" contains:
      """
      task pix {
        use rule.meson {
          opaque   = true
          srcdir   = "src"
          libs     = ["pix"]
          programs = ["pixtool"]
        }
      }
      """
    And the task "app" uses rule.cxx.executable, requires "pix", and its "main.cpp" includes "pix.h" and calls the library

  @MESON-001-S01
  Scenario: An executable links the static library a Meson project installs
    When the user runs "jolt build app"
    Then one meson job of "pix" runs configure, build and install, in that order
    And "app" compiles against the install/include of "pix" and links install/lib/libpix.a
    And the build succeeds

  @MESON-001-S02
  Scenario: A shared library is placed beside the executable under its soname
    Given the use block of "pix" also sets shared = true, and the project gives "pix" the soname "libpix.so.1"
    When the user runs "jolt build app"
    Then "libpix.so" and "libpix.so.1" are in the bin artifact of "app", beside its executable
    And running "app" finds the library

  @MESON-001-S03
  Scenario: A program the project installs is used as a tool
    Given a rule in the task "gen" declares tool t = task pix and runs "${t}"
    When the user runs "jolt build gen"
    Then the job of "gen" runs install/bin/pixtool from the artifact of "pix"

  @MESON-001-S04
  Scenario: Options override the rule's own settings
    Given the use block of "pix" also sets options = ["buildtype=debug", "tests=false"]
    When the user runs "jolt build pix"
    Then configure gets buildtype=debug in place of the rule's buildtype=release, and -Dtests=false
    And the project is built as a debug build

  @MESON-001-S05
  Scenario: A subproject Meson would download fails configure with Meson's message
    Given the project's meson.build uses the subproject "zlib" through subprojects/zlib.wrap, whose sources aren't in srcdir
    When the user runs "jolt build pix"
    Then the meson job fails at configure with Meson's message naming the subproject "zlib"
    And no network access is attempted

  @MESON-001-S06
  Scenario: A dependency built with rule.cmake is found through the CMake prefix path
    Given the task "zlib" uses rule.cmake and installs zlib's CMake package
    And "pix" requires "zlib" and its meson.build has dependency('ZLIB', method : 'cmake')
    When the user runs "jolt build pix"
    Then configure gets cmake_prefix_path naming the staged install/ of "zlib"
    And the dependency is found and the build succeeds

  @MESON-001-S07
  Scenario: A srcdir without meson.build is an evaluation error
    Given the use block of "pix" sets srcdir = "empty", a directory without a meson.build
    When the user runs "jolt build pix"
    Then the build fails with an evaluation error naming "third_party/pix/empty" and the task "pix"

  @MESON-001-S08
  Scenario: A library named in libs that isn't installed fails the job
    Given the use block of "pix" sets libs = ["pix", "missing"]
    When the user runs "jolt build pix"
    Then the meson job fails after install with an error naming the job and "install/lib/libmissing.a"

  @MESON-001-S09
  Scenario: A failing step is named in the error
    Given "src/pix.c" has a syntax error
    When the user runs "jolt build pix"
    Then the meson job fails with an error naming the job and the step "build"
    And the compiler's output is shown

  @MESON-001-S10
  Scenario: rule.meson with an msvc toolchain is an evaluation error
    Given the configuration "windows-amd64-msvc" has toolchain = "msvc"
    When the user runs "jolt build pix@windows-amd64-msvc"
    Then the build fails with an evaluation error naming "pix", "windows-amd64-msvc" and "msvc"

  @MESON-001-S11
  Scenario: Cross-compiling a Meson project is an evaluation error
    Given the configuration "linux-arm64-gcc" has arch = "arm64" and an execution platform with arch = "amd64"
    When the user runs "jolt build pix@linux-arm64-gcc"
    Then the build fails with an evaluation error naming "pix" and "linux-arm64-gcc" and saying cross-compiling Meson projects isn't supported yet

  @MESON-001-S12
  Scenario: A project that writes into srcdir fails the job
    Given the project's meson.build runs a command that writes "src/generated.h"
    When the user runs "jolt build pix"
    Then the meson job fails with an error naming the path "third_party/pix/src/generated.h"

  @MESON-001-S13
  Scenario: An unchanged project is found in the cache
    Given "jolt build pix" succeeded
    When the user runs "jolt build pix" again without changing any file below "src"
    Then the meson job is found in the cache and doesn't run

  @MESON-001-S14
  Scenario: A task exports an include directory inside its install tree
    Given the task "eigen" has r = use rule.meson and export headers { incpaths = [r.install / "include/eigen3"] }, and the project installs "include/eigen3/Eigen/Dense"
    And the task "app" uses rule.cxx.executable, requires eigen, and its "main.cpp" has #include <Eigen/Dense>
    When the user runs "jolt build app"
    Then the compile of "main.cpp" finds "Eigen/Dense" in the staged install/include/eigen3 of eigen's artifact

  @MESON-001-S15
  Scenario: A task's libraries and their link order come from its installed pkg-config modules
    Given the task "abseil" has use rule.meson { pkgconfig = ["absl_log", "absl_strings"] }, and the project installs those modules with Requires on further absl modules
    When the user runs "jolt build app", where "app" requires abseil and links statically
    Then the link of "app" names every absl library those modules need, in the order pkg-config --static --libs gives them, followed by pthread

  @MESON-001-S16
  Scenario: A module's requirements are found in a dependency's install
    Given the task "protobuf.lib" requires abseil and has use rule.meson { pkgconfig = ["protobuf"] }, and protobuf.pc has Requires.private on absl modules that abseil installed
    When the user runs "jolt build app", where "app" requires protobuf.lib and links statically
    Then the link of "app" names libprotobuf, then the absl libraries from abseil's artifact, in pkg-config's order

  @MESON-001-S17
  Scenario: A module the project doesn't install fails the job
    Given the task "abseil" has use rule.meson { pkgconfig = ["absl_nonesuch"] }
    When the user runs "jolt build abseil"
    Then the meson job fails with an error naming the job and the module "absl_nonesuch"

  @MESON-001-S18
  Scenario: srcdir is a directory a job of the same task produces
    Given the task "zlib" has src = use rule.http.get with extract = true and strip = 1 on an archive holding "meson.build"
    And then use rule.meson { srcdir = src.dir }
    When the user runs "jolt build zlib"
    Then the meson job waits for the http job and builds the project from its tree
    And changing only the archive's sha256 and url to another version builds the project again

  @MESON-001-S19
  Scenario: pkgconfig with shared libraries is an evaluation error
    Given the task "abseil" has use rule.meson { pkgconfig = ["absl_log"]  shared = true }
    When the user runs "jolt build abseil"
    Then the build fails with an evaluation error naming "abseil", meson.pkgconfig and meson.shared

  @MESON-001-S20
  Scenario: With pkgconfig, the archive artifact names the file that lists the libraries
    Given the task "abseil" has use rule.meson { pkgconfig = ["absl_log", "absl_strings"] }
    When the user runs "jolt inspect abseil"
    Then the archive artifact of "abseil" shows the file "jolt-pkgconfig.libs", which a link expands into the libraries it lists when it runs

  @MESON-001-S21
  Scenario: A Meson project finds the pkg-config module of a rule.autotools dependency
    Given the task "ffi" builds libffi with rule.autotools (AUTOTOOLS-001), which installs "lib/pkgconfig/libffi.pc"
    And the task "glib" requires "ffi" and sets meson.opaque = true on a project whose meson.build has dependency('libffi')
    When the user runs "jolt build glib@linux-amd64-gcc"
    Then the meson job waits for the autotools artifact of "ffi"
    And dependency('libffi') finds it with the cflags and libs of the staged install of "ffi"

  @MESON-001-S22
  Scenario: A project links a shared library that needs another package's
    Given the tasks "low" and "mid" build shared libraries with rule.cmake, and libmid.so needs liblow.so
    And the files that "mid" installs for find_package and pkg-config don't name low
    And the task "app" builds a project with rule.meson that finds mid with dependency() and links it, and requires "mid"
    When the user runs "jolt build app"
    Then the build succeeds

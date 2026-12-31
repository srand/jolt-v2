@CMAKE-001
Feature: Build and install a CMake project with rule.cmake and use it from C/C++ tasks
  As a recipe author
  I want to build a project that has a CMakeLists.txt with one rule
  So that I can link its libraries and run its programs from other tasks, cached like any artifact

  The scenarios below build in one opaque job, with cmake.opaque = true;
  CMAKE-002 describes the default, one job per edge of the project's Ninja
  graph.

  Background:
    Given "third_party/zlib/src" holds a CMake project that installs "include/zlib.h" and "lib/libz.a"
    And "third_party/zlib/jolt.build" contains:
      """
      task zlib {
        use rule.cmake
        cmake.opaque  = true
        cmake.srcdir  = "src"
        cmake.options = ["ZLIB_BUILD_EXAMPLES=OFF"]
        cmake.libs    = ["z"]
      }
      """
    And the configuration "linux-amd64-gcc" uses the gcc installed on the machine

  @CMAKE-001-S01
  Scenario: The installed tree is the task's artifact
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then one cmake job of "zlib" configures, builds and installs the project
    And the headers artifact of "zlib" has incpaths ["install/include"] and holds "install/include/zlib.h"
    And the archive artifact of "zlib" has files ["install/lib/libz.a"]
    And no file of the build directory is in any artifact of "zlib"

  @CMAKE-001-S02
  Scenario: A C/C++ executable compiles and links against a CMake library
    Given "app/jolt.build" has a task "app" with use rule.cxx.executable, requires = [zlib] and cxx.sources = ["main.c"]
    And "app/main.c" includes <zlib.h> and calls zlibVersion()
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the compile of "main.c" gets -I with the staged "install/include" of "zlib"
    And the link of "app" uses "main.o" and then the staged "install/lib/libz.a"
    And ".jolt/out/linux-amd64-gcc/app/bin/app" runs and prints the zlib version

  @CMAKE-001-S03
  Scenario: The project is built with the configuration's toolchain and the given settings
    Given "zlib" sets cmake.build_type = Debug
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then cmake configures with -DCMAKE_BUILD_TYPE=Debug, -DCMAKE_INSTALL_LIBDIR=lib and -DBUILD_SHARED_LIBS=OFF
    And with CMAKE_C_COMPILER and CMAKE_CXX_COMPILER set to the toolchain's gcc and g++
    And with -DZLIB_BUILD_EXAMPLES=OFF after every entry that the rule sets

  @CMAKE-001-S04
  Scenario: A toolchain from a task is passed with its sysroot
    Given the configuration "sdk" names a toolchain defined with task = yocto-sdk (DSL-023), whose export toolchain names cc, cxx, ar and a sysroot
    When the user runs "jolt build zlib@sdk"
    Then cmake configures with CMAKE_C_COMPILER, CMAKE_CXX_COMPILER and CMAKE_AR set to the staged programs of "yocto-sdk"
    And with CMAKE_SYSROOT set to the staged sysroot of "yocto-sdk"

  @CMAKE-001-S05
  Scenario: The build uses the CPUs the job was given, which don't change the fingerprint
    Given "zlib" has resources cmake { cpus = 8 }
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then cmake --build runs with 8 parallel jobs
    And the fingerprint of the cmake job equals its fingerprint with cpus = 2

  @CMAKE-001-S06
  Scenario: A CMake dependency is found with find_package
    Given "third_party/png/src" holds a CMake project that calls find_package(ZLIB CONFIG REQUIRED)
    And a task "png" with use rule.cmake, cmake.opaque = true, cmake.srcdir = "src", cmake.libs = ["png"] and requires = [zlib]
    When the user runs "jolt build png@linux-amd64-gcc"
    Then cmake configures "png" with CMAKE_PREFIX_PATH set to the staged "install" directory of "zlib"
    And find_package finds the CMake package that "zlib" installed

  @CMAKE-001-S07
  Scenario: A file outside srcdir doesn't rebuild the project
    Given "zlib@linux-amd64-gcc" has been built
    And "third_party/zlib/README.txt", outside srcdir, has been changed
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then no job of "zlib" runs

  @CMAKE-001-S08
  Scenario: A declared library that isn't installed fails the job
    Given "zlib" sets cmake.libs = ["zz"]
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake job of "zlib" and the missing output "install/lib/libzz.a"
    And no artifact of "zlib" is published

  @CMAKE-001-S09
  Scenario: A project that downloads during configure fails
    Given the CMakeLists.txt of "zlib" fetches "https://github.com/madler/zlib/archive/v1.3.1.tar.gz" with FetchContent
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake job of "zlib" and the host "github.com"

  @CMAKE-001-S10
  Scenario: A failing step names the step and shows CMake's output
    Given line 3 of "third_party/zlib/src/CMakeLists.txt" calls an unknown CMake command "zlib_bogus()"
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake job of "zlib" and the step "configure"
    And CMake's message naming "CMakeLists.txt:3" and "zlib_bogus" is shown and logged

  @CMAKE-001-S11
  Scenario: Two machines install byte-identical trees
    Given two workspaces with the same files at different paths, and different output, temp and home directories
    When "zlib@linux-amd64-gcc" is built in each workspace
    Then the fingerprints of the two cmake jobs are equal
    And the two install trees are byte-identical

  @CMAKE-001-S12
  Scenario: An installed program is used as a tool
    Given a task "protoc" with use rule.cmake, cmake.opaque = true and cmake.programs = ["protoc"]
    And a rule with tool protoc = task protoc@exec whose job runs "${protoc}"
    When a task using that rule is built
    Then the job runs the staged "install/bin/protoc" from the bin artifact of "protoc"

  @CMAKE-001-S13
  Scenario: A missing cmake fails the job
    Given cmake isn't on the PATH of the machine that runs the cmake job of "zlib"
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build fails
    And the error names the program "cmake" and the machine

  @CMAKE-001-S14
  Scenario: msvc isn't supported
    Given the configuration "windows-amd64-msvc" has toolchain = "msvc"
    When the user runs "jolt build zlib@windows-amd64-msvc"
    Then the build fails before any job runs
    And the error names the task "zlib", the configuration "windows-amd64-msvc" and the toolchain "msvc"

  @CMAKE-001-S15
  Scenario: A changed source file below srcdir rebuilds the project
    Given "zlib@linux-amd64-gcc" has been built
    And "third_party/zlib/src/zutil.c" has been changed
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the cmake job of "zlib" runs again, with a new fingerprint

  @CMAKE-001-S16
  Scenario: A downloaded source tree is built
    Given "third_party/protobuf/jolt.build" has a task "protobuf_src" with use rule.http.get whose download artifact has dir "tree/" holding protobuf's CMakeLists.txt
    And a task "protobuf" with use rule.cmake, cmake.opaque = true, requires = [protobuf_src], cmake.srcdir = protobuf_src.download.dir and cmake.libs = ["protobuf"]
    When the user runs "jolt build protobuf@linux-amd64-gcc"
    Then cmake configures with the source directory set to the staged "tree" of "protobuf_src"
    And the cmake job of "protobuf" starts after the http job of "protobuf_src" has succeeded
    And the archive artifact of "protobuf" has files ["install/lib/libprotobuf.a"]

  @CMAKE-001-S17
  Scenario: A downloaded tree without a CMakeLists.txt fails the job
    Given the download artifact of "protobuf_src" holds no "tree/CMakeLists.txt"
    And a task "protobuf" with use rule.cmake, cmake.opaque = true, requires = [protobuf_src] and cmake.srcdir = protobuf_src.download.dir
    When the user runs "jolt build protobuf@linux-amd64-gcc"
    Then the build fails
    And the error names the cmake job of "protobuf", the staged "tree" directory and the dependency "protobuf_src"

  @CMAKE-001-S18
  Scenario: Without cmake.opaque, rule.cmake builds one job per edge
    Given "third_party/zlib/jolt.build" doesn't set cmake.opaque
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build of "zlib" has a cmake.configure job, a cmake.import job, cmake.edge jobs and a cmake.install job (CMAKE-002)
    And no cmake job

  @CMAKE-001-S19
  Scenario: cmake.opaque = true selects the single cmake job
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the build of "zlib" has one cmake job
    And no cmake.configure, cmake.import, cmake.edge or cmake.install job

  @CMAKE-001-S20
  Scenario: Another generator than Ninja needs cmake.opaque = true
    Given "zlib" sets cmake.opaque = false instead of true
    And "zlib" sets cmake.generator = "Unix Makefiles" on line 7 of "third_party/zlib/jolt.build"
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then evaluation fails before any job runs
    And the error names the task "zlib", the param "cmake.generator", "third_party/zlib/jolt.build:7" and cmake.opaque = true

  @CMAKE-001-S21
  Scenario: A custom command runs a declared host program in the cmake job
    Given the CMakeLists.txt of "zlib" has a custom command that runs python3 to generate "gen.h"
    And "zlib" has use rule.cmake { use host.python3 }
    When the user runs "jolt build zlib@linux-amd64-gcc"
    Then the cmake job of "zlib" runs python3 and succeeds

  @CMAKE-001-S22
  Scenario: A task exports an include directory inside its install tree
    Given the task "eigen" has r = use rule.cmake and export headers { incpaths = [r.install / "include/eigen3"] }, and the project installs "include/eigen3/Eigen/Dense"
    And the task "app" uses rule.cxx.executable, requires eigen, and its "main.cpp" has #include <Eigen/Dense>
    When the user runs "jolt build app"
    Then the compile of "main.cpp" finds "Eigen/Dense" in the staged install/include/eigen3 of eigen's artifact

  @CMAKE-001-S23
  Scenario: A task's libraries and their link order come from its installed pkg-config modules
    Given the task "abseil" has use rule.cmake { pkgconfig = ["absl_log", "absl_strings"] }, and the project installs those modules with Requires on further absl modules
    When the user runs "jolt build app", where "app" requires abseil and links statically
    Then the link of "app" names every absl library those modules need, in the order pkg-config --static --libs gives them, followed by pthread

  @CMAKE-001-S24
  Scenario: A module's requirements are found in a dependency's install
    Given the task "protobuf.lib" requires abseil and has use rule.cmake { pkgconfig = ["protobuf"] }, and protobuf.pc has Requires.private on absl modules that abseil installed
    When the user runs "jolt build app", where "app" requires protobuf.lib and links statically
    Then the link of "app" names libprotobuf, then the absl libraries from abseil's artifact, in pkg-config's order

  @CMAKE-001-S25
  Scenario: A module the project doesn't install fails the job
    Given the task "abseil" has use rule.cmake { pkgconfig = ["absl_nonesuch"] }
    When the user runs "jolt build abseil"
    Then the cmake job fails with an error naming the job and the module "absl_nonesuch"

  @CMAKE-001-S26
  Scenario: srcdir is a directory a job of the same task produces
    Given the task "zlib" has src = use rule.http.get with extract = true and strip = 1 on an archive holding "CMakeLists.txt"
    And then use rule.cmake { srcdir = src.dir }
    When the user runs "jolt build zlib"
    Then the cmake job waits for the http job and builds the project from its tree
    And changing only the archive's sha256 and url to another version builds the project again

  @CMAKE-001-S27
  Scenario: pkgconfig with shared libraries is an evaluation error
    Given the task "abseil" has use rule.cmake { pkgconfig = ["absl_log"]  shared = true }
    When the user runs "jolt build abseil"
    Then the build fails with an evaluation error naming "abseil", cmake.pkgconfig and cmake.shared

  @CMAKE-001-S28
  Scenario: With pkgconfig, the archive artifact names the file that lists the libraries
    Given the task "abseil" has use rule.cmake { pkgconfig = ["absl_log", "absl_strings"] }
    When the user runs "jolt inspect abseil"
    Then the archive artifact of "abseil" shows the file "jolt-pkgconfig.libs", which a link expands into the libraries it lists when it runs

  @CMAKE-001-S29
  Scenario: A CMake dependency's dependency is found with find_package
    Given "third_party/mid/jolt.build" has a task "mid" with requires = [zlib] and no rule
    And the task "png" of CMAKE-001-S06 has requires = [mid] instead of [zlib]
    When the user runs "jolt build png@linux-amd64-gcc"
    Then cmake configures "png" with CMAKE_PREFIX_PATH set to the staged "install" directory of "zlib"
    And find_package finds the CMake package that "zlib" installed

  @CMAKE-001-S30
  Scenario: A C/C++ executable compiles and links against a CMake library through a dependency
    Given the task "mid" of CMAKE-001-S29
    And the task "app" of CMAKE-001-S02 has requires = [mid] instead of [zlib]
    When the user runs "jolt build app@linux-amd64-gcc"
    Then the compile of "main.c" gets -I with the staged "install/include" of "zlib"
    And the link of "app" uses "main.o" and then the staged "install/lib/libz.a"

  @CMAKE-001-S31
  Scenario: A CMake project finds the pkg-config module of a rule.autotools dependency
    Given the task "ffi" builds libffi with rule.autotools (AUTOTOOLS-001), which installs "lib/pkgconfig/libffi.pc"
    And the task "glue" requires "ffi" and uses rule.cmake on a project that runs pkg_check_modules(FFI libffi)
    When the user runs "jolt build glue@linux-amd64-gcc"
    Then the cmake job waits for the autotools artifact of "ffi"
    And pkg_check_modules finds libffi with the cflags and libs of the staged install of "ffi"

  @CMAKE-001-S32
  Scenario: Homebrew's CMake is found with its data directory
    Given cmake resolves to "/opt/homebrew/Cellar/cmake/4.5.1/bin/cmake", beside "/opt/homebrew/Cellar/cmake/4.5.1/share/cmake"
    And no directory matches "/opt/homebrew/Cellar/cmake/4.5.1/share/cmake-*"
    When the user builds a task that uses rule.cmake
    Then the cmake job can read "/opt/homebrew/Cellar/cmake/4.5.1/share/cmake"

  @CMAKE-001-S33
  Scenario: CMake's own checks of a Mac are blocked and not reported
    Given a macOS machine
    When the user runs "jolt build --audit zlib@macos-arm64-gcc" for a task that uses rule.cmake
    Then the build succeeds
    And no sandbox violation names "/usr/bin/sw_vers", "/usr/bin/xcrun", "/usr/bin/xcode-select", "brew" or a directory above the project

  @CMAKE-001-S34
  Scenario: Another program that a configure step runs is still a violation on macOS
    Given a macOS machine
    And the project's CMakeLists.txt runs "/usr/bin/uuidgen", which the task doesn't grant
    When the user runs "jolt build --audit zlib@macos-arm64-gcc" for a task that uses rule.cmake
    Then the cmake job fails
    And the error names the path "/usr/bin/uuidgen" and the access "execute"

  @CMAKE-001-S35
  Scenario: A project links a shared library that needs another package's
    Given the tasks "low" and "mid" build shared libraries with rule.cmake, and libmid.so needs liblow.so
    And the files that "mid" installs for find_package and pkg-config don't name low
    And the task "app" builds a project with rule.cmake that finds mid with find_package and links it, and requires "mid"
    When the user runs "jolt build app"
    Then the build succeeds

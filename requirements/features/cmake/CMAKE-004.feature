@CMAKE-004
Feature: Expand CMake configure_file templates with rule.cmake.template
  As a recipe author who builds a project's sources with rule.cxx
  I want the project's config.h.in templates expanded as CMake's configure_file expands them
  So that I get its generated headers without running cmake, cached and in every configuration

  Background:
    Given "calc/config.h.in" contains:
      """
      #define CALC_VERSION "@CALC_VERSION@"
      #cmakedefine HAVE_UNISTD_H
      #cmakedefine HAVE_WINDOWS_H
      #cmakedefine CALC_NAME "@CALC_NAME@"
      #cmakedefine01 HAVE_THREADS
      """
    And "calc/jolt.build" contains:
      """
      task calc {
        cfg = use rule.cmake.template {
          templates = ["config.h.in"]
          values    = {
            "CALC_VERSION" = "1.2.3",
            "HAVE_UNISTD_H" = "1",
            "CALC_NAME" = "calc",
            "HAVE_THREADS" = "ON",
          }
        }
        use rule.cxx.library {
          sources     = ["calc.c"]
          incpaths   += cfg.incpaths
          candidates += cfg.headers
        }
      }
      """
    And "calc/calc.c" includes "config.h"

  @CMAKE-004-S01
  Scenario: @-references, #cmakedefine and #cmakedefine01 are expanded
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then one cmake.template job writes "config.h" with the lines:
      """
      #define CALC_VERSION "1.2.3"
      #define HAVE_UNISTD_H
      /* #undef HAVE_WINDOWS_H */
      #define CALC_NAME "calc"
      #define HAVE_THREADS 1
      """

  @CMAKE-004-S02
  Scenario: The task's compile includes the expanded header
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the compile of "calc.c" waits for the cmake.template job of "config.h" and succeeds, reading "config.h" from its output

  @CMAKE-004-S03
  Scenario: A false value undefines and gives 0
    Given values maps "HAVE_UNISTD_H" to "OFF" and "HAVE_THREADS" to "no"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then "config.h" holds the lines "/* #undef HAVE_UNISTD_H */" and "#define HAVE_THREADS 0"

  @CMAKE-004-S04
  Scenario: A value ending in -NOTFOUND is false
    Given values maps "HAVE_UNISTD_H" to "UNISTD-NOTFOUND"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then "config.h" holds the line "/* #undef HAVE_UNISTD_H */"

  @CMAKE-004-S05
  Scenario: Any value that isn't off is true
    Given values maps "HAVE_UNISTD_H" to "0.0"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then "config.h" holds the line "#define HAVE_UNISTD_H"

  @CMAKE-004-S06
  Scenario: A reference without a value fails the job and names file, line and name
    Given values has no entry for "CALC_VERSION"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.template job fails with the error "config.h.in:1: no value for CALC_VERSION"
    And the compile of "calc.c" doesn't run

  @CMAKE-004-S07
  Scenario: ${NAME} is kept, so a shell script can be a template
    Given "calc/run.sh.in" contains "echo ${HOME} @CALC_VERSION@" and is executable, and templates is ["config.h.in", "run.sh.in"]
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.template job of "run.sh" writes "run.sh" containing "echo ${HOME} 1.2.3", executable

  @CMAKE-004-S08
  Scenario: The expanded file is the one CMake's configure_file writes
    Given a script for cmake -P that sets the 4 values of "calc" and calls configure_file("config.h.in" "config.h" @ONLY)
    When the user runs "jolt build calc@linux-amd64-gcc" and that script
    Then the two "config.h" files are byte for byte identical

  @CMAKE-004-S09
  Scenario: A template whose name doesn't end in .in or .cmake is an evaluation error
    Given templates is ["config.h"]
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc", "config.h" and the location of templates, saying that a template's name must end in .in or .cmake

  @CMAKE-004-S10
  Scenario: A .cmake suffix is dropped too
    Given "calc/version.h.cmake" contains "#define V \"@CALC_VERSION@\"", and templates is ["config.h.in", "version.h.cmake"]
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.template jobs write "config.h" and "version.h"

  @CMAKE-004-S11
  Scenario: template_dir places the expanded files below a directory
    Given the use block of rule.cmake.template sets template_dir = "calc"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.template job writes "calc/config.h" in its output, and cfg.incpaths names the output directory, so that "#include \"calc/config.h\"" finds it

  @CMAKE-004-S12
  Scenario: Two templates with the same output are an evaluation error
    Given templates is ["config.h.in", "sub/config.h.in"]
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the build fails with an evaluation error naming "calc", "config.h", "config.h.in" and "sub/config.h.in"

  @CMAKE-004-S13
  Scenario: Changing a value runs the job again
    Given "calc@linux-amd64-gcc" has been built
    And values maps "CALC_VERSION" to "1.2.4"
    When the user runs "jolt build calc@linux-amd64-gcc"
    Then the cmake.template job of "config.h" runs again and writes "#define CALC_VERSION \"1.2.4\""

  @CMAKE-004-S14
  Scenario: The same template and values are found in the cache in another configuration
    Given "calc@linux-amd64-gcc" has been built
    When the user runs "jolt build calc@linux-amd64-clang"
    Then the cmake.template job of "config.h" is found in the cache

  @CMAKE-004-S15
  Scenario: rule.cmake.template works where rule.cmake doesn't
    Given the configuration "windows-amd64-msvc" has the toolchain msvc
    When the user runs "jolt build calc@windows-amd64-msvc"
    Then the cmake.template job of "config.h" succeeds without cmake on the machine

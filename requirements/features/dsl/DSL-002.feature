@DSL-002
Feature: Check types during evaluation
  As a recipe author
  I want type mistakes reported where I made them
  So that I don't find them through a wrong build

  @DSL-002-S01
  Scenario: A value of the wrong type is rejected
    Given a task "lib" that uses a rule whose param "sources" has type list<path>
    And line 4 of "lib/jolt.build" is "  cxx.sources = true"
    When the user runs "jolt build lib"
    Then the build fails
    And the error names "lib/jolt.build", line 4, the expected type "list<path>" and the actual type "bool"

  @DSL-002-S02
  Scenario: Paths are relative to the file they are written in
    Given "lib/jolt.build" sets sources to ["src/a.cpp"]
    When the task "lib" is evaluated
    Then its sources are the workspace path "lib/src/a.cpp"

  @DSL-002-S03
  Scenario: A path that escapes the workspace is rejected
    Given line 5 of "lib/jolt.build" is "  cxx.sources = [\"../../outside.cpp\"]"
    And "lib" is directly below the workspace root
    When the user runs "jolt build lib"
    Then the build fails
    And the error names the path "../../outside.cpp" and "lib/jolt.build" line 5

  @DSL-002-S04
  Scenario Outline: Path members
    Given a path value "src/net/socket.cpp"
    When a recipe reads its member "<member>"
    Then the value is "<value>"

    Examples:
      | member | value      |
      | stem   | socket     |
      | ext    | .cpp       |
      | name   | socket.cpp |
      | dir    | src/net    |

  @DSL-002-S05
  Scenario: A path default of a builtin rule is relative to the task's recipe directory
    Given "third_party/top/jolt.build" defines a task "top" that uses rule.cmake without setting cmake.srcdir
    And "third_party/top/CMakeLists.txt" is a CMake project
    When the user runs "jolt build top"
    Then the build succeeds, configuring the project in "third_party/top"

  @DSL-002-S06
  Scenario: A subdirectory of a dependency's artifact is named with /
    Given the task "blake3_src" uses rule.http.get with extract = true, and its download.dir holds the directory "c" with a CMakeLists.txt
    And the task "blake3" requires blake3_src and has use rule.cmake { srcdir = blake3_src.download.dir / "c" }
    When the user runs "jolt build blake3"
    Then the cmake configure job of "blake3" reads "c/CMakeLists.txt" of blake3_src's download artifact

  @DSL-002-S07
  Scenario: A .. part on the right of / is an evaluation error
    Given line 6 of "blake3/jolt.build" is "  cmake.srcdir = blake3_src.download.dir / \"../c\""
    When the user runs "jolt build blake3"
    Then evaluation fails with an error naming ".." and "blake3/jolt.build" line 6

  @DSL-002-S08
  Scenario: A path on the right of / is an evaluation error
    Given line 6 of "blake3/jolt.build" has "blake3_src.download.dir / blake3_src.download.dir"
    When the user runs "jolt build blake3"
    Then evaluation fails with an error naming the expected type string, the actual type path and "blake3/jolt.build" line 6

  @DSL-002-S09
  Scenario: A subdirectory the artifact doesn't have fails the job that reads it
    Given the task "blake3" has cmake.srcdir = blake3_src.download.dir / "cc", and the artifact has no "cc"
    When the user runs "jolt build blake3"
    Then the cmake configure job of "blake3" fails with an error naming the job, "cc", blake3_src and its artifact download

  @DSL-002-S10
  Scenario: The dir of a file a job produces is a directory of that job's output
    Given the task "api" has pg = use rule.gen.proto, a rule of its own whose job produces "gen/api.proto" and which provides protos = outputs(".proto")
    And its use block of rule.protobuf.cxx sets protos = pg.protos and no import_paths, whose default is the dir of each of protos
    When the user runs "jolt build api"
    Then the protobuf.generate job of "api" runs after the job of rule.gen.proto, with the directory "gen" of that job's output as its import path
    And the build succeeds

  @DSL-002-S11
  Scenario Outline: A trailing / is ignored by the path members
    Given a rule whose job produces the directory "<output>" and provides it as d
    When a recipe reads its member "<member>"
    Then the value is <value>

    Examples:
      | output       | member | value                        |
      | tree/        | name   | "tree"                       |
      | tree/        | stem   | "tree"                       |
      | tree/        | ext    | ""                           |
      | tree/        | dir    | the job's whole output       |
      | out/pkg.d/   | name   | "pkg.d"                      |
      | out/pkg.d/   | stem   | "pkg"                        |
      | out/pkg.d/   | ext    | ".d"                         |
      | out/pkg.d/   | dir    | "out" of the job's output    |

  @DSL-002-S12
  Scenario: On Windows, the paths in a job's command are /-separated
    Given a workspace "C:\ws" with a task "gen" whose job runs ["${host.printargs}", "${out}/a.txt", src] with src = "data/in.txt", printargs being a host program that prints its arguments
    When the user runs "jolt build gen" in "C:\ws" on Windows
    Then the command's first argument starts with "C:/" and ends with "/a.txt", its second argument is "C:/ws/data/in.txt", and neither holds a "\"

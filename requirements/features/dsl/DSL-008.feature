@DSL-008
Feature: Write rules that declare jobs and compose within a task
  As a builtin maintainer or recipe author
  I want rules that state each job's inputs, outputs and command
  So that builds are debuggable and cache correctly

  Background:
    Given "build/rules/protobuf.rules" contains:
      """
      rule protobuf {
        param protos: list<path>
        tool protoc = task protoc [config = exec]
        for each p in protos {
          job {
            inputs  = [p]
            outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
            run     = ["${protoc}", "--cpp_out=${out}", p]
          }
        }
        provides cxx.sources += outputs(".pb.cc")
        provides cxx.headers += outputs(".pb.h")
      }
      """
    And "api/proto" contains "a.proto" and "b.proto"

  @DSL-008-S01
  Scenario: One job per file
    Given the task "api" has use rule.protobuf { protos = glob("proto/*.proto") }
    When the task "api" is evaluated
    Then it has a protobuf job for "api/proto/a.proto" and one for "api/proto/b.proto"

  @DSL-008-S02
  Scenario: Provided outputs feed the next rule
    Given the task "api" uses rule.protobuf and then rule.cxx.library
    When the task "api" is evaluated
    Then the cxx.sources that rule.cxx.library receives include "a.pb.cc" and "b.pb.cc"

  @DSL-008-S03
  Scenario: Values in a use block are seen only by that rule
    Given the task "api" sets cxx.defines = ["API"]
    And has use rule.cxx.library { cxx.defines += ["EXTRA"] }
    And has use rule.clang_tidy, which declares param cxx.defines: list<string>
    When the task "api" is evaluated
    Then rule.cxx.library receives cxx.defines ["API", "EXTRA"]
    And rule.clang_tidy receives cxx.defines ["API"]

  @DSL-008-S04
  Scenario: Assignment order doesn't matter
    Given the task "api" assigns cxx.sources after its use lines
    When the task "api" is evaluated
    Then the result is the same as when cxx.sources is assigned before its use lines

  @DSL-008-S05
  Scenario: An undeclared name is an error
    Given line 4 of "api/jolt.build" is "  sorces = [\"x.cpp\"]"
    When the user runs "jolt build api"
    Then the build fails
    And the error names "sorces" and "api/jolt.build" line 4

  @DSL-008-S06
  Scenario: Fingerprints don't depend on machine-specific paths
    Given a protobuf job of "api" for "api/proto/a.proto"
    When the job is fingerprinted on a Linux worker and on a Windows worker
    Then both fingerprints are equal

  @DSL-008-S07
  Scenario: Arguments are passed without a shell
    Given a job with run = ["echo", "a b", "$HOME"]
    When the job runs
    Then the command receives exactly the two arguments "a b" and "$HOME"

  @DSL-008-S08
  Scenario: A tool runs with the shared libraries beside it
    Given the task "protoc" uses rule.cxx.executable and requires a shared library task "protobuf"
    And the task "api" has use rule.protobuf { protos = glob("proto/*.proto") }
    When the user runs "jolt build api"
    Then the protobuf jobs of "api" start after the jobs that produce the bin artifact of "protoc"
    And they run the staged "protoc", which loads the staged "libprotobuf.so"
    And "api/proto/a.pb.cc" and "api/proto/a.pb.h" are produced

  @DSL-008-S09
  Scenario: A tool task without a bin artifact is an error
    Given the task "protoc" uses rule.cxx.library
    And line 3 of "build/rules/protobuf.rules" is "  tool protoc = task protoc [config = exec]"
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the tool "protoc", the task "protoc" and "build/rules/protobuf.rules" line 3

  @DSL-008-S10
  Scenario: A bin artifact without a program is an error
    Given the task "protoc" has export bin { files = ["protoc.sh"] } and no program
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the tool "protoc", the task "protoc" and "build/rules/protobuf.rules" line 3

  @DSL-008-S11
  Scenario: A rule runs one of a tool's named programs
    Given the task "binutils" exports bin { programs = { as = ..., objcopy = ... } } with "libbfd.so" beside them
    And "build/rules/firmware.rules" has tool binutils = task binutils [config = exec]
    And a job of rule.firmware with run = ["${binutils.objcopy}", "-O", "binary", elf, "${out}/fw.bin"]
    When the user runs "jolt build fw"
    Then the job runs the staged "objcopy", which loads the staged "libbfd.so"
    And "fw.bin" is produced

  @DSL-008-S12
  Scenario: A program the tool doesn't have is an error
    Given the task "binutils" exports bin { programs = { as = ..., objcopy = ... } }
    And line 2 of "build/rules/firmware.rules" is "  tool binutils = task binutils [config = exec]"
    And a job of rule.firmware with run = ["${binutils.strip}", elf]
    When the user runs "jolt build fw"
    Then the build fails before any job of "fw" runs
    And the error names the tool "binutils", the task "binutils", "build/rules/firmware.rules" line 2, and the programs "as" and "objcopy"

  @DSL-008-S13
  Scenario: A job outputs a whole directory
    Given a rule whose job has inputs = ["sdk.tar.xz"], outputs = ["sdk/"] and unpacks the tarball into ${out}/sdk
    When the task using the rule is built
    Then every file the tarball holds is in the job's artifact, below "sdk/"
    And a job that has the input "sdk/" of that job reads all of them

  @DSL-008-S14
  Scenario: A use block sets a rule's prefixed params by their short names
    Given "lib/jolt.build" contains:
      """
      task lib {
        use rule.cxx.library {
          sources  = ["a.cpp"]
          defines += ["LIB"]
        }
        cxx.defines = ["API"]
      }
      """
    When the task "lib" is evaluated
    Then rule.cxx.library receives cxx.sources ["lib/a.cpp"] and cxx.defines ["API", "LIB"]

  @DSL-008-S15
  Scenario: A short name outside a use block is an unknown name
    Given the task "lib" uses rule.cxx.library and sets sources = ["a.cpp"] on line 3 of "lib/jolt.build"
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "sources" and "lib/jolt.build" line 3, since no rule used by the task declares it

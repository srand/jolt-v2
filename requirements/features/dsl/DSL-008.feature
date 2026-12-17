@DSL-008
Feature: Write rules that declare jobs and compose within a task
  As a builtin maintainer or recipe author
  I want rules that state each job's inputs, outputs and command
  So that builds are debuggable and cache correctly

  Background:
    Given "build/rules/pb.rules" contains:
      """
      rule pb {
        param protos: list<path>
        tool protoc = task protoc@exec
        for each p in protos {
          job {
            inputs  = [p]
            outputs = ["${p.stem}.pb.cc", "${p.stem}.pb.h"]
            run     = ["${protoc}", "--cpp_out=${out}", p]
          }
        }
        provide sources += outputs(".pb.cc")
        provide headers += outputs(".pb.h")
      }
      """
    And "api/proto" contains "a.proto" and "b.proto"

  @DSL-008-S01
  Scenario: One job per file
    Given the task "api" has use rule.pb { protos = glob("proto/*.proto") }
    When the task "api" is evaluated
    Then it has a pb job for "api/proto/a.proto" and one for "api/proto/b.proto"

  @DSL-008-S02
  Scenario: Provided outputs feed a later rule through a result
    Given the task "api" has msgs = use rule.pb { protos = glob("proto/*.proto") }
    And then has use rule.cxx.library { sources = msgs.sources }
    When the task "api" is evaluated
    Then the sources that rule.cxx.library receives include "a.pb.cc" and "b.pb.cc"

  @DSL-008-S03
  Scenario: Values in a use block are seen only by that rule
    Given rule.lint.tidy and rule.lint.format both declare param defines: list<string>
    And the task "api" sets lint.defines = ["API"]
    And has use rule.lint.tidy { defines += ["EXTRA"] }
    And has use rule.lint.format
    When the task "api" is evaluated
    Then rule.lint.tidy receives defines ["API", "EXTRA"]
    And rule.lint.format receives defines ["API"]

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
    Given a pb job of "api" for "api/proto/a.proto"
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
    And the task "api" has use rule.pb { protos = glob("proto/*.proto") }
    When the user runs "jolt build api"
    Then the pb jobs of "api" start after the jobs that produce the bin artifact of "protoc"
    And they run the staged "protoc", which loads the staged "libprotobuf.so"
    And "api/proto/a.pb.cc" and "api/proto/a.pb.h" are produced

  @DSL-008-S09
  Scenario: A tool task without a bin artifact is an error
    Given the task "protoc" uses rule.cxx.library
    And line 3 of "build/rules/pb.rules" is "  tool protoc = task protoc@exec"
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the tool "protoc", the task "protoc" and "build/rules/pb.rules" line 3

  @DSL-008-S10
  Scenario: A bin artifact without a program is an error
    Given the task "protoc" has export bin { files = ["protoc.sh"] } and no program
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the tool "protoc", the task "protoc" and "build/rules/pb.rules" line 3

  @DSL-008-S11
  Scenario: A rule runs one of a tool's named programs
    Given the task "binutils" exports bin { programs = { as = ..., objcopy = ... } } with "libbfd.so" beside them
    And "build/rules/firmware.rules" has tool binutils = task binutils@exec
    And a job of rule.firmware with run = ["${binutils.objcopy}", "-O", "binary", elf, "${out}/fw.bin"]
    When the user runs "jolt build fw"
    Then the job runs the staged "objcopy", which loads the staged "libbfd.so"
    And "fw.bin" is produced

  @DSL-008-S12
  Scenario: A program the tool doesn't have is an error
    Given the task "binutils" exports bin { programs = { as = ..., objcopy = ... } }
    And line 2 of "build/rules/firmware.rules" is "  tool binutils = task binutils@exec"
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
  Scenario: A use block sets a rule's params by their short names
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
    Then rule.cxx.library receives sources ["lib/a.cpp"] and defines ["API", "LIB"]

  @DSL-008-S15
  Scenario: A short name outside a use block is an unknown name
    Given the task "lib" uses rule.cxx.library and sets sources = ["a.cpp"] on line 3 of "lib/jolt.build"
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "sources" and "lib/jolt.build" line 3, since no rule used by the task declares it

  @DSL-008-S16
  Scenario: A rule declares short names, addressed by its family in task scope
    Given "rules/demo.rules" contains:
      """
      rule demo.gen {
        param n: string
        job {
          outputs = ["n.txt"]
          run     = ["echo", n]
        }
      }
      """
    And the task "t" has use rule.demo.gen and demo.n = "x"
    When the task "t" is evaluated
    Then the job of rule.demo.gen has run ["echo", "x"]

  @DSL-008-S18
  Scenario: A workspace rule named in a builtin family is an error
    Given line 1 of "rules/x.rules" is "rule cxx.mine {"
    And the task "t" uses rule.demo.gen and no rule of "rules/x.rules"
    When the user runs "jolt build t"
    Then the build fails before any job runs
    And the error names the rule "cxx.mine" and the family "cxx"

  @DSL-008-S19
  Scenario: A value addressed by another family than the rule's is undeclared
    Given rule pp.gen declares param n: string, and the task "t" uses rule.pp.gen and no other rule
    And line 3 of "t/jolt.build" is "  demo.n = \"x\""
    When the task "t" is evaluated
    Then evaluation fails with an error naming "demo.n" and "t/jolt.build" line 3

  @DSL-008-S20
  Scenario: inherit none makes a use block see no task-scope values
    Given the task "lib" sets cxx.std = "c++26"
    And has a use rule.cxx.library block with the lines inherit none and sources = ["a.cpp"]
    When the task "lib" is evaluated
    Then its compile of "a.cpp" has std "c++20", the default of the param std

  @DSL-008-S21
  Scenario: inherit with a list lets only those values through
    Given the task "lib" sets cxx.std = "c++26" and cxx.defines = ["API"]
    And has a use rule.cxx.library block with the lines inherit [std] and sources = ["a.cpp"]
    When the task "lib" is evaluated
    Then its compile of "a.cpp" has std "c++26" and no define "API"

  @DSL-008-S22
  Scenario: inherit naming a param the rule doesn't declare is an error
    Given the task "lib" has a use rule.cxx.library block whose line 3 of "lib/jolt.build" is "    inherit [stdd]"
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "stdd", rule.cxx.library and "lib/jolt.build" line 3

  @DSL-008-S23
  Scenario: += with inherit none appends to the param's default
    Given rule.demo.opt declares param flags: list<string> = ["-O1"]
    And the task "t" sets demo.flags = ["-O3"]
    And has a use rule.demo.opt block with the lines inherit none and flags += ["-g"]
    When the task "t" is evaluated
    Then rule.demo.opt receives flags ["-O1", "-g"]

  @DSL-008-S24
  Scenario: An assigned use's provides are fields of its result only
    Given rule.pb.count declares param sources: list<path> = []
    And the task "api" has msgs = use rule.pb { protos = glob("proto/*.proto") }
    And then has use rule.pb.count
    When the task "api" is evaluated
    Then msgs.sources holds "a.pb.cc" and "b.pb.cc", and msgs.headers holds "a.pb.h" and "b.pb.h"
    And rule.pb.count receives sources []

  @DSL-008-S25
  Scenario: An unassigned use provides into its own family
    Given rule.pb.count declares param sources: list<path> = []
    And the task "api" has use rule.pb { protos = glob("proto/*.proto") }
    And then has use rule.pb.count
    When the task "api" is evaluated
    Then rule.pb.count receives sources "a.pb.cc" and "b.pb.cc"

  @DSL-008-S26
  Scenario: Providing into another family is an error
    Given line 11 of "build/rules/pb.rules" is "  provide cxx.sources += outputs(\".pb.cc\")"
    And the task "api" has use rule.pb { protos = glob("proto/*.proto") }
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the rule "pb", "cxx.sources" and "build/rules/pb.rules" line 11

  @DSL-008-S27
  Scenario: Reading a field the result doesn't have is an error
    Given the task "api" has msgs = use rule.pb { protos = glob("proto/*.proto") }
    And line 4 of "api/jolt.build" is "  use rule.cxx.library { sources = msgs.srcs }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming "srcs", the fields "sources" and "headers", and "api/jolt.build" line 4

  @DSL-008-S28
  Scenario: Reading a result before its use line is an error
    Given line 2 of "api/jolt.build" is "  use rule.cxx.library { sources = msgs.sources }"
    And line 3 is "  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming "msgs" and "api/jolt.build" line 2

  @DSL-008-S29
  Scenario: A result named like a dependency is an error
    Given a task "msgs" exists
    And the task "api" has requires = [msgs]
    And line 4 of "api/jolt.build" is "  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming the result "msgs", the dependency "msgs" and "api/jolt.build" line 4

  @DSL-008-S30
  Scenario: The same rule used twice unassigned sees the first use's provides
    Given rule.demo.step declares param names: list<string> = [], has the line provide names += ["step"], and has one job whose run lists names
    And the task "t" has use rule.demo.step twice, unassigned
    When the task "t" is evaluated
    Then the job of the first use receives names []
    And the job of the second use receives names ["step"]

  @DSL-008-S31
  Scenario: The right side of a use block reads the task body
    Given the task "tests" declares param filter: string = "*"
    And has use rule.googletest.run { filter = filter }
    When the user runs "jolt build tests:filter=DSL001*"
    Then rule.googletest.run receives filter "DSL001*"

  @DSL-008-S33
  Scenario: A use block's right side reads another family's task-scope value
    Given rule.tidy.run declares param sources: list<path> and param defines: list<string> = []
    And the task "net" sets cxx.sources = ["a.cpp"] and cxx.defines = ["NET"], and uses no rule of family cxx
    And has a use rule.tidy.run block with the lines sources = cxx.sources and defines = cxx.defines
    When the task "net" is evaluated
    Then evaluation succeeds without an undeclared-name error
    And rule.tidy.run receives sources ["net/a.cpp"] and defines ["NET"]

  @DSL-008-S34
  Scenario: A result named like a task param is an error
    Given the task "api" declares param msgs: bool = false
    And line 4 of "api/jolt.build" is "  msgs = use rule.pb { protos = glob(\"proto/*.proto\") }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming the result "msgs", the param "msgs" and "api/jolt.build" line 4

  @DSL-008-S35
  Scenario: A result named like the family of a rule the task uses is an error
    Given the task "api" uses rule.cxx.library
    And line 4 of "api/jolt.build" is "  cxx = use rule.pb { protos = glob(\"proto/*.proto\") }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming the result "cxx", the family "cxx" and "api/jolt.build" line 4

  @DSL-008-S36
  Scenario: Two results with the same symbol are an error
    Given line 3 of "api/jolt.build" is "  msgs = use rule.pb { protos = [\"proto/a.proto\"] }"
    And line 4 is "  msgs = use rule.pb { protos = [\"proto/b.proto\"] }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming the result "msgs", "api/jolt.build" line 4 and the other result on line 3

  @DSL-008-S37
  Scenario: Reading a result inside its own use block is an error
    Given line 3 of "api/jolt.build" is "  msgs = use rule.pb { protos = msgs.sources }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming "msgs" and "api/jolt.build" line 3

  @DSL-008-S38
  Scenario: A param declared from another family's address receives that task-scope value
    Given "rules/tidy.rules" contains rule tidy.run with param defines: list<string> from cxx.defines
    And the task "net" sets cxx.defines = ["FAST"] and uses rule.cxx.library and rule.tidy.run
    When the task "net" is evaluated
    Then rule.tidy.run receives defines ["FAST"]

  @DSL-008-S39
  Scenario: A per_file param declared from an address receives that address's per-file values
    Given rule tidy.run declares param defines: list<string> from cxx.defines per_file
    And the task "net" has the sources "a.cpp" and "b.cpp" and a file block "b.cpp" with cxx.defines += ["SLOW"]
    When the task "net" is evaluated
    Then rule.tidy.run's job for "b.cpp" receives defines ["SLOW"] and its job for "a.cpp" receives defines []

  @DSL-008-S40
  Scenario: A use block sets a param declared from an address by its short name
    Given rule tidy.run declares param defines: list<string> from cxx.defines
    And the task "net" sets cxx.defines = ["FAST"] and has use rule.tidy.run { defines += ["CHECK"] }
    When the task "net" is evaluated
    Then rule.tidy.run receives defines ["FAST", "CHECK"]

  @DSL-008-S41
  Scenario: A task may set an address that only a declared address names
    Given rule tidy.run declares param defines: list<string> from cxx.defines
    And the task "lint" uses only rule.tidy.run and sets cxx.defines = ["FAST"]
    When the task "lint" is evaluated
    Then rule.tidy.run receives defines ["FAST"] and no error names cxx.defines

  @DSL-008-S42
  Scenario: An address of one part is an error
    Given line 2 of "rules/tidy.rules" is "  param defines: list<string> from defines" in rule tidy.run
    And the task "t" uses rule.demo.gen and not rule.tidy.run
    When the user runs "jolt build t"
    Then the build fails before any job runs, with an error naming the param "defines" and "rules/tidy.rules" line 2

  @DSL-008-S43
  Scenario: use <result> in a use block appends the result's matching fields
    Given rule gen.pp provides sources, headers and incpaths, and the task "t" has pp = use rule.gen.pp
    And the task "t" has use rule.cxx.library { use pp  sources += ["main.cpp"] }
    When the task "t" is evaluated
    Then rule.cxx.library receives sources pp.sources followed by "main.cpp", and headers and incpaths from pp

  @DSL-008-S44
  Scenario: Fields the receiving rule doesn't declare are skipped
    Given pp also provides docs, which rule.cxx.library doesn't declare
    When the task "t" is evaluated
    Then rule.cxx.library receives sources, headers and incpaths from pp and no error names docs

  @DSL-008-S45
  Scenario: use <result> with no matching field is an error
    Given rule gen.pp provides only docs, and line 4 of "t/jolt.build" is "  use rule.cxx.library { use pp }"
    When the task "t" is evaluated
    Then evaluation fails with an error naming pp, rule.cxx.library, the field docs and "t/jolt.build" line 4

  @DSL-008-S46
  Scenario: Reading an address the task never sets gives the receiving param its default
    Given rule tidy.run declares param defines: list<string> = ["TIDY"]
    And the task "net" has use rule.tidy.run { defines = cxx.defines } and never sets cxx.defines
    When the task "net" is evaluated
    Then rule.tidy.run receives defines ["TIDY"]

  @DSL-008-S47
  Scenario: Two inherit statements in one use block are an error
    Given lines 3 and 4 of "t/jolt.build" are "    inherit [std]" and "    inherit [warnings]" in one use block
    When the task "t" is evaluated
    Then evaluation fails with an error naming "t/jolt.build" lines 3 and 4

  @DSL-008-S48
  Scenario: An unset address inside an expression reads as the receiving param's default
    Given rule tidy.run declares param defines: list<string> = ["TIDY"]
    And the task "net" uses rule.cxx.library and has use rule.tidy.run { defines = cxx.defines + ["X"] } and never sets cxx.defines
    When the task "net" is evaluated
    Then rule.tidy.run receives defines ["TIDY", "X"]

  @DSL-008-S49
  Scenario: Reading an address no used rule declares is an error
    Given line 4 of "net/jolt.build" is "    defines = cxx.defins" in the use block of rule.tidy.run
    And no rule the task "net" uses declares cxx.defins
    When the task "net" is evaluated
    Then evaluation fails with an error naming "cxx.defins" and "net/jolt.build" line 4


  @DSL-008-S50
  Scenario: A file block's value for an unset address builds on the receiving param's default
    Given rule r.lib declares param defs: list<string> = [], and rule tidy.run declares param defines: list<string> = ["Z"] per_file
    And the task "net" uses rule.r.lib and has use rule.tidy.run { defines = r.defs + ["T"] }, and never sets r.defs in task scope
    And the task "net" has the sources "a.cpp" and "b.cpp" and a file block "b.cpp" with r.defs += ["A"]
    When the task "net" is evaluated
    Then rule.tidy.run's job for "a.cpp" receives defines ["Z", "T"] and its job for "b.cpp" receives defines ["Z", "A", "T"]

  @DSL-008-S51
  Scenario Outline: Every builtin rule's outputs feed a later rule of the same task
    Given the task "pkg" has out = use rule.<producer> with valid params
    And then a later use line whose path param reads out.<field>
    When the user runs "jolt build pkg"
    Then the later rule's job waits for the <producer> job and reads out.<field> as its input

    Examples:
      | producer        | field   |
      | http.get        | dir     |
      | git             | dir     |
      | patch           | dir     |
      | cmake           | install |
      | meson           | install |
      | oci.pull        | archive |
      | cxx.library     | library |
      | googletest.run  | report  |
      | go.test         | report  |
      | rust.test       | report  |
      | go.executable   | cache   |
      | rust.executable | cache   |

  @DSL-008-S52
  Scenario: A tool param defaults to a host program
    Given "build/rules/idl.rules" contains:
      """
      rule idl.gen {
        param idlc: tool = host.idlc
        param idls: list<path>
        job {
          inputs  = idls
          outputs = ["gen/"]
          run     = ["${idlc}", "--out=${out}/gen"] + idls
        }
      }
      """
    And "build/rules/hosts.rules" contains "host idlc"
    And the task "api" has use rule.idl.gen { idls = ["api.idl"] } and doesn't set idl.idlc
    When the user runs "jolt build api"
    Then the idl.gen job runs the idlc found on the PATH of the machine that runs it
    And the job's fingerprint includes the identity of the host program idlc (DSL-015)

  @DSL-008-S53
  Scenario: A task sets a tool param in task scope to the program of a task
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And the task "idlc" uses rule.cxx.executable
    And the task "api" has use rule.idl.gen { idls = ["api.idl"] } and idl.idlc = task idlc@exec
    When the user runs "jolt build api"
    Then the idl.gen job starts after the jobs that produce the bin artifact of "idlc@exec"
    And it runs the staged program of "idlc", not a host program

  @DSL-008-S54
  Scenario: A tool param's task without @config is built in the using task's configuration
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And the task "idlc" uses rule.cxx.executable
    And the task "api" has use rule.idl.gen { idls = ["api.idl"]  idlc = task idlc }
    When the user runs "jolt build api@linux-amd64-gcc"
    Then the idl.gen job runs the program of "idlc@linux-amd64-gcc"

  @DSL-008-S55
  Scenario: A value of another type for a tool param is an error
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And line 3 of "api/jolt.build" is "  idl.idlc = \"idlc\""
    When the task "api" is evaluated
    Then evaluation fails with an error naming "api/jolt.build" line 3, the expected type tool and the actual type string

  @DSL-008-S56
  Scenario: A tool value where another type is expected is an error
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And line 3 of "api/jolt.build" is "  use rule.idl.gen { idls = host.idlc }"
    When the task "api" is evaluated
    Then evaluation fails with an error naming "api/jolt.build" line 3, the expected type list<path> and the actual type tool

  @DSL-008-S57
  Scenario: A tool param naming an undefined host program is an error
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And line 3 of "api/jolt.build" is "  idl.idlc = host.idlcc", and no host program idlcc is defined
    When the task "api" is evaluated
    Then evaluation fails with an error naming "idlcc" and "api/jolt.build" line 3

  @DSL-008-S58
  Scenario: A tool param's task without a bin artifact is an error
    Given rule idl.gen of "build/rules/idl.rules" as in DSL-008-S52
    And the task "idlc" uses rule.cxx.library
    And line 3 of "api/jolt.build" is "  idl.idlc = task idlc@exec"
    When the user runs "jolt build api"
    Then the build fails before any job of "api" runs
    And the error names the param "idlc", the task "idlc" and "api/jolt.build" line 3

  @DSL-008-S59
  Scenario: A task's export block reads the result of the use line that applies it
    Given "build/rules/tree.rules" contains:
      """
      rule gen.tree {
        job {
          outputs = ["tree/"]
          run     = ["gen", "${out}/tree"]
        }
        provide dir = outputs("tree/")[0]
        export headers { incpaths: list<path> = [] }
      }
      """
    And "t/jolt.build" contains:
      """
      task t {
        r = use rule.gen.tree
        export headers { incpaths = [r.dir / "include"] }
      }
      """
    When the task "t" is evaluated
    Then evaluation succeeds
    And the headers artifact of "t" has the incpath "tree/include" of the gen.tree job's output

  @DSL-008-S60
  Scenario: A field the rule provides after its export block can't be read there
    Given rule gen.tree of DSL-008-S59 also has provide docs = outputs("tree/")[0] after its export block
    And line 3 of "t/jolt.build" is "  export headers { incpaths = [r.docs] }"
    When the task "t" is evaluated
    Then evaluation fails with an error naming "docs", the field "dir" and "t/jolt.build" line 3

  @DSL-008-S61
  Scenario: A path a job produces is an error for a param that takes workspace paths only
    Given line 2 of "svc/jolt.build" is "  src = use rule.http.get" with a valid url and sha256
    And line 3 is "  use rule.go.executable { module = src.dir }"
    When the task "svc" is evaluated
    Then evaluation fails with an error naming rule.go.executable, the param module and "svc/jolt.build" line 3

  @DSL-008-S62
  Scenario: A workspace rule's param default reads deps
    Given "build/rules/bundle.rules" contains:
      """
      rule pack.bundle {
        param files: list<path> = deps.assets.files
        job {
          inputs  = files
          outputs = ["bundle.tar"]
          run     = ["tar", "cf", "${out}/bundle.tar"] + files
        }
      }
      rule pack.assets {
        param files: list<path>
        export assets { files: list<path> = files }
      }
      """
    And the task "icons" has use rule.pack.assets { files = ["logo.png"] }
    And the task "pkg" requires "icons" and has use rule.pack.bundle, with no value for files
    When the task "pkg" is evaluated
    Then the job of rule.pack.bundle in "pkg" gets "icons/logo.png" as its input and in its command

  @DSL-008-S63
  Scenario: A rule param's value outside its allowed values is an error at the task's assignment
    Given "build/rules/pack.rules" contains:
      """
      rule pack {
        param level: string in ["fast", "best"] = "fast"
        job {
          outputs = ["out.pack"]
          run     = ["pack", "--${level}"]
        }
      }
      """
    And line 3 of "app/jolt.build" is "  pack.level = \"max\""
    And the task "app" has use rule.pack
    When the task "app" is evaluated
    Then evaluation fails with an error naming "app", the param pack.level, the value "max", the allowed values "fast" and "best", and "app/jolt.build" line 3

  @DSL-008-S64
  Scenario: A builtin rule's param is checked against its allowed values in a use block
    Given line 4 of "lib/jolt.build" is "    std = \"c++99\"", in a use rule.cxx.library { ... } block
    When the task "lib" is evaluated
    Then evaluation fails with an error naming "lib", the param std, the value "c++99", the allowed values and "lib/jolt.build" line 4

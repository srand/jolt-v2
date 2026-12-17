@DSL-004
Feature: Define tasks with typed parameters and unique names
  As a recipe author
  I want tasks with parameters that can be bound
  So that one recipe serves several variants

  Background:
    Given "lib/jolt.build" contains:
      """
      task lib {
        param debug: bool = false
        param backend: string in ["epoll", "iocp"]
      }
      """

  @DSL-004-S01
  Scenario: Parameters are bound from the command line
    When the user runs "jolt build lib:backend=epoll,debug=true"
    Then the build has a task instance of "lib" with debug = true and backend = "epoll"

  @DSL-004-S02
  Scenario: An unbound parameter without a default is an error
    When the user runs "jolt build lib"
    Then the build fails
    And the error names the task "lib" and the parameter "backend"

  @DSL-004-S03
  Scenario: A value outside the allowed values is an error
    When the user runs "jolt build lib:backend=kqueue"
    Then the build fails
    And the error names the parameter "backend", the value "kqueue" and the allowed values "epoll" and "iocp"

  @DSL-004-S04
  Scenario: Duplicate task names are an error
    Given "other/jolt.build" also defines a task "lib" on line 2
    When the user runs "jolt build"
    Then the build fails
    And the error names "lib/jolt.build" line 1 and "other/jolt.build" line 2

  @DSL-004-S05
  Scenario: The same task instance reached twice is built once
    Given tasks "app" and "tool" both require "lib" with backend = "epoll"
    When the user runs "jolt build app tool"
    Then the build has exactly one task instance of "lib"

  @DSL-004-S06
  Scenario: A dotted task name is required and built by its full name
    Given "cli/jolt.build" defines task jolt.cli with requires = [jolt.lib]
    And "lib/jolt.build" defines task jolt.lib
    When the user runs "jolt build jolt.cli"
    Then the task instances "jolt.cli@linux-amd64-gcc" and "jolt.lib@linux-amd64-gcc" are built

  @DSL-004-S07
  Scenario: A task name may hold letters, digits and underscores
    Given "gen/jolt.build" defines task gopp.protoc_gen_gopp
    When the user runs "jolt build gopp.protoc_gen_gopp"
    Then the task "gopp.protoc_gen_gopp" is built

  @DSL-004-S08
  Scenario: A hyphen in a task name is an error
    Given line 1 of "net/jolt.build" is "task net-utils {"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "net-utils", the part "net-utils" and "net/jolt.build" line 1

  @DSL-004-S09
  Scenario: A part of a name that starts with a digit is an error
    Given line 1 of "gfx/jolt.build" is "task gfx.2d {"
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "gfx.2d", the part "2d" and "gfx/jolt.build" line 1

  @DSL-004-S10
  Scenario: A task name a class generates must follow the rule
    Given "classes/lib.classes" has class library with the task block "task ${name}.test { ... }" on line 4
    And line 1 of "net/jolt.build" is "component net-utils {", which uses class.library
    When the user runs "jolt build lib"
    Then evaluation fails with an error naming "net-utils.test", "net/jolt.build" line 1 and "classes/lib.classes" line 4

  @DSL-004-S11
  Scenario: A quoted value holds commas, colons and at signs
    Given the task "lib" also has param pattern: string = "*"
    When the user runs "jolt build \"lib:backend=epoll,pattern='A*:B*,C@D'\""
    Then the build has a task instance of "lib" with backend = "epoll" and pattern = "A*:B*,C@D"

  @DSL-004-S12
  Scenario: One colon per parameter is an error with a hint
    When the user runs "jolt build lib:backend=epoll:debug=true"
    Then the build fails with an error saying "params are separated by ',': lib:backend=epoll,debug=true"

  @DSL-004-S13
  Scenario: -d changes the default for every instance that doesn't bind the parameter
    Given "app/jolt.build" defines task app with requires = [lib { backend = "epoll" }]
    And "test/jolt.build" defines task test with requires = [lib { backend = "epoll", debug = false }]
    When the user runs "jolt build -d lib:debug=true app test"
    Then the build has a task instance of "lib" with debug = true and backend = "epoll", which "app" requires
    And a task instance of "lib" with debug = false and backend = "epoll", which "test" requires

  @DSL-004-S14
  Scenario: A binding in the request wins over -d
    When the user runs "jolt build -d lib:debug=true lib:backend=epoll,debug=false"
    Then the build has exactly one task instance of "lib", with debug = false and backend = "epoll"

  @DSL-004-S15
  Scenario: A value from -d gives the same task instance and fingerprints as a binding
    Given the task "lib" also has use rule.cxx.library and cxx.sources = ["a.cpp"]
    And "jolt build lib:backend=epoll,debug=true" has succeeded
    When the user runs "jolt build --default lib:debug=true lib:backend=epoll"
    Then every job of "lib" is a cache hit
    And no job executes a command

  @DSL-004-S16
  Scenario: -d gives a parameter without a default its value
    When the user runs "jolt build -d lib:backend=iocp lib"
    Then the build doesn't fail for the unbound parameter "backend"
    And the build has a task instance of "lib" with debug = false and backend = "iocp"

  @DSL-004-S17
  Scenario: A value from -d is shown where values other than the default are
    Given the default configuration is "linux-amd64-gcc"
    And the task "lib" also has use rule.cxx.library and cxx.sources = ["a.cpp"]
    When the user runs "jolt build -d lib:debug=true lib:backend=epoll"
    Then the archive of "lib" is placed at ".jolt/out/linux-amd64-gcc/lib+debug=true+backend=epoll/archive/"
    And every job line of "lib" names the task instance "lib:debug=true,backend=epoll@linux-amd64-gcc"

  @DSL-004-S18
  Scenario Outline: An invalid -d ends the command before any task instance is instantiated
    When the user runs "jolt build <options> lib:backend=epoll"
    Then the command exits with exit code 2
    And no task instance is instantiated
    And the error names the option "<option>" and <detail>

    Examples:
      | options                               | option                | detail                                                   |
      | -d lbi:debug=true                     | -d lbi:debug=true     | says that no task "lbi" exists                           |
      | -d lib:debgu=true                     | -d lib:debgu=true     | lists the parameters "debug" and "backend"               |
      | -d lib:debug=maybe                    | -d lib:debug=maybe    | names the type "bool"                                    |
      | -d lib:backend=kqueue                 | -d lib:backend=kqueue | names the allowed values "epoll" and "iocp"              |
      | -d lib:debug=true -d lib:debug=false  | -d lib:debug=true     | names the other option "-d lib:debug=false"              |

  @DSL-004-S19
  Scenario: A quoted -d value holds colons, commas and at signs
    Given the task "lib" also has param pattern: string = "*"
    When the user runs "jolt build -d \"lib:pattern='A*:B*,C@D'\" lib:backend=epoll"
    Then the build has a task instance of "lib" with backend = "epoll" and pattern = "A*:B*,C@D"

  @DSL-004-S20
  Scenario: jolt inspect shows a value from -d as coming from -d
    When the user runs "jolt inspect -d lib:debug=true lib:backend=epoll"
    Then the output shows the parameter debug with the value true, coming from the option "-d lib:debug=true", not marked as the default

  @DSL-004-S21
  Scenario: One -d binds several parameters of a task
    When the user runs "jolt build -d lib:debug=true,backend=iocp lib"
    Then the build has a task instance of "lib" with debug = true and backend = "iocp"

  @DSL-004-S22
  Scenario Outline: A -d argument that isn't a list of bindings is a usage error
    When the user runs "jolt build <option> lib:backend=epoll"
    Then the command exits with exit code 2
    And the error names the option "<option>" and says that -d takes <task>:<param>=<value>[,<param>=<value>...]

    Examples:
      | option                            |
      | -d lib:debug=true@linux-amd64-gcc |
      | -d lib:debug=true:src/a.o         |
      | -d lib                            |

  @DSL-004-S23
  Scenario: jolt inspect --json gives a value from -d the origin of the option
    When the user runs "jolt inspect --json -d lib:debug=true lib:backend=epoll"
    Then the parameter debug in the output has the value true, "is_default" false and the origin {"kind": "option", "name": "-d lib:debug=true", "others": false}
    And the parameter backend, which the request binds, has no origin

  @DSL-004-S24
  Scenario: The job that checks -d is named after the options
    When the user runs "jolt build -v -d lib:debug=true -d net:opt=2 app"
    Then the output has a line that starts with "succeeded check -d lib:debug=true,net:opt=2 ("

  @DSL-004-S25
  Scenario: A value outside the allowed values given in a requires entry is an error at that value
    Given line 4 of "app/jolt.build" is "  requires = [lib { backend = \"kqueue\" }]"
    When the user runs "jolt build app"
    Then the build fails
    And the error names "app/jolt.build" line 4 at the column of "\"kqueue\"", the parameter "backend", the value "kqueue" and the allowed values "epoll" and "iocp"
    And the language server shows that error at "app/jolt.build" line 4, not at the declaration of backend in "lib/jolt.build"

@DSL-038
Feature: Pass dependencies to a class's tasks through a param of type list<task>
  As a developer
  I want a component to give its class the tasks its generated tasks depend on
  So that one class serves components with different dependencies

  Background:
    Given "rules/cxx.classes" contains:
      """
      class cxx_component {
        param sources: list<path>
        param deps: list<task> = []

        task ${name} {
          use rule.cxx.library
          requires    = deps
          cxx.sources = sources
        }

        task ${name}.test {
          use rule.cxx.executable
          requires    = [${name}] + deps
          cxx.sources = glob("test/*.cpp")
        }
      }
      """
    And "jolt.build" defines the tasks "zlib", "openssl" and "codegen"

  @DSL-038-S01
  Scenario: A component's dependencies become requires entries of the generated tasks
    Given "net/jolt.build" contains component net { use class.cxx_component  sources = glob("src/*.cpp")  deps = [zlib, private openssl] }
    When the user runs "jolt inspect net.test"
    Then net requires zlib and private openssl, and net.test requires net, zlib and private openssl
    And a task that requires net sees zlib's headers but not openssl's

  @DSL-038-S02
  Scenario: An entry keeps its configuration and bindings
    Given component net sets deps = [codegen@exec, zlib { shared = true }]
    When the user runs "jolt build net@linux-amd64-gcc"
    Then codegen is built for linux-amd64-gcc's execution platform and zlib with shared = true, as if the entries were written in net's requires

  @DSL-038-S03
  Scenario: A use class block adds to the list
    Given component net sets deps = [zlib] and applies use class.cxx_component { deps += [openssl] }
    When the user runs "jolt inspect net"
    Then net requires zlib and openssl

  @DSL-038-S04
  Scenario: A class generates one task per dependency
    Given a class that holds for each d in deps { task ${name}.links.${d.name} { use rule.link_check  link_check.target = "${d.name}" } }
    And component net applies it with deps = [zlib, openssl]
    When the user runs "jolt list"
    Then the tasks net.links.zlib and net.links.openssl exist

  @DSL-038-S05
  Scenario: A comprehension reads the entries' members
    Given a class task sets notes.names = [for d in deps: d.config == none ? d.name : "${d.name}@${d.config}"]
    And component net sets deps = [zlib, codegen@exec]
    When the user runs "jolt inspect net"
    Then notes.names is ["zlib", "codegen@exec"]

  @DSL-038-S06
  Scenario: A reference to a task that doesn't exist names where it was written
    Given component net sets deps = [zlb]
    When the user runs "jolt build net"
    Then evaluation fails with an error naming the task zlb, the location of deps = [zlb] in "net/jolt.build" and the requires line in "rules/cxx.classes"

  @DSL-038-S07
  Scenario: list<task> is a type of class params only
    Given "rules/lib.rules" declares a rule with param deps: list<task> = []
    When the user runs "jolt build net"
    Then evaluation fails with an error naming the param deps and its location and saying that list<task> is a type of class params only

  @DSL-038-S08
  Scenario: A list<task> value where another type is expected is a type error
    Given a class task sets cxx.defines = deps
    When the user runs "jolt build net"
    Then evaluation fails with an error naming the expected type list<string>, the actual type list<task> and the location

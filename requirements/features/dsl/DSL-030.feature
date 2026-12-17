@DSL-030
Feature: Place an included workspace's tasks under a namespace and choose which of them the including workspace sees
  As a workspace owner
  I want third-party tasks under a namespace, and only those I use
  So that their names don't clash with mine and jolt list stays readable

  Background:
    Given the directory "third_party/protobuf" holds a jolt.workspace and recipes defining the tasks "protobuf", "protoc" and "utf8_range", where "protobuf" requires "utf8_range" and "protoc" requires "protobuf"

  @DSL-030-S01
  Scenario: A namespace prefixes the included tasks
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "third_party.protobuf" }]
    When the user runs "jolt list"
    Then the output holds "third_party.protobuf.protobuf", "third_party.protobuf.protoc" and "third_party.protobuf.utf8_range"
    And it holds no line "protoc"

  @DSL-030-S02
  Scenario: The included recipes keep their own names
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "third_party.protobuf" }]
    When the user runs "jolt build third_party.protobuf.protoc"
    Then the build succeeds
    And the jobs of "third_party.protobuf.protobuf" and "third_party.protobuf.utf8_range" are shown with those names

  @DSL-030-S03
  Scenario: The same task name in two namespaces is no clash
    Given the directory "third_party/grpc" defines the task "utf8_range" too
    And jolt.workspace includes "third_party/protobuf" with namespace "pb" and "third_party/grpc" with namespace "grpc"
    When the user runs "jolt list"
    Then the output holds "grpc.utf8_range" and "pb.utf8_range", and no error is reported

  @DSL-030-S04
  Scenario: A namespaced workspace requires a task its includer provides
    Given the workspace root defines the task "zlib", and "third_party/protobuf" defines none but its task "protobuf" requires "zlib"
    And jolt.workspace includes "third_party/protobuf" with namespace "pb"
    When the user runs "jolt build pb.protobuf"
    Then the root's "zlib" is built as a dependency of "pb.protobuf"

  @DSL-030-S05
  Scenario: A namespace that breaks the naming rule
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "third-party" }] on line 3
    When the user runs "jolt build"
    Then the command exits with exit code 2
    And the error names "third-party", the part "third-party" and jolt.workspace line 3

  @DSL-030-S06
  Scenario: tasks limits what the including workspace sees
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] }]
    When the user runs "jolt list"
    Then the output holds "pb.protoc" and not "pb.protobuf" or "pb.utf8_range"

  @DSL-030-S07
  Scenario: An unlisted task is still built as a dependency
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] }]
    When the user runs "jolt build pb.protoc"
    Then the build succeeds, with the jobs of "pb.protobuf" and "pb.utf8_range" executed

  @DSL-030-S08
  Scenario: Requiring an unlisted task is an error
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", namespace = "pb", tasks = ["protoc"] }] on line 3
    And the root task "app" requires "pb.protobuf"
    When the user runs "jolt build app"
    Then the command exits with exit code 1
    And the error names "pb.protobuf" and says that the include entry at jolt.workspace:3 doesn't list it

  @DSL-030-S09
  Scenario: tasks naming a task that doesn't exist
    Given jolt.workspace has include = [{ dir = "third_party/protobuf", tasks = ["protocc"] }] on line 3
    When the user runs "jolt list"
    Then the command exits with a non-zero exit code
    And the error names "protocc", "third_party/protobuf" and jolt.workspace line 3

  @DSL-030-S10
  Scenario: A namespace doesn't change fingerprints
    Given "jolt build protoc" has succeeded in "third_party/protobuf" on its own, with the same configuration
    And jolt.workspace includes "third_party/protobuf" with namespace "pb"
    When the user runs "jolt build pb.protoc"
    Then no job is executed: every job is found in the cache

  @DSL-030-S11
  Scenario: Nested namespaces compose
    Given "third_party/protobuf/jolt.workspace" has include = [{ dir = "absl", namespace = "absl" }], whose workspace defines the task "base"
    And jolt.workspace includes "third_party/protobuf" with namespace "third_party.protobuf"
    When the user runs "jolt list"
    Then the output holds "third_party.protobuf.absl.base"

  @DSL-030-S12
  Scenario: A hidden task with the name of another workspace's task is named with its directory
    Given the workspace root defines the task "utf8_range" too
    And jolt.workspace has include = [{ dir = "third_party/protobuf", tasks = ["protoc"] }]
    When the user runs "jolt build protoc"
    Then the build succeeds
    And the jobs of the hidden task are shown as "utf8_range in third_party/protobuf@linux-amd64-gcc"
    And no job of the root's "utf8_range" is executed

  @DSL-030-S13
  Scenario: A hidden task stops the lookup instead of falling back to the includer's task
    Given the workspace root defines the task "crc"
    And "third_party/protobuf/jolt.workspace" has include = [{ dir = "lib", tasks = ["core"] }] on line 2, where "lib" defines the tasks "core" and "crc"
    And the task "protobuf" of "third_party/protobuf" requires "crc", which "third_party/protobuf" itself doesn't define
    And jolt.workspace includes "third_party/protobuf" with namespace "pb"
    When the user runs "jolt build pb.protobuf"
    Then the command exits with exit code 1
    And the error names "crc" and says that the include entry at third_party/protobuf/jolt.workspace:2 doesn't list it

  @DSL-030-S14
  Scenario: The root doesn't replace a task a remote include hides
    Given jolt.workspace has a remote include of "https://example.com/proto.tar.gz", with its archive's sha256 and tasks = ["protobuf"], whose workspace defines "protobuf", which requires its own "zlib"
    And the workspace root defines the task "zlib" too
    When the user runs "jolt build protobuf zlib"
    Then the jobs of the remote include's zlib are shown as "zlib in https://example.com/proto.tar.gz@linux-amd64-gcc"
    And the jobs of the root's "zlib" are shown as "zlib@linux-amd64-gcc"

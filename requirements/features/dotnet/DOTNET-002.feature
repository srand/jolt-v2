@DOTNET-002
Feature: Resolve a dotnet toolchain's NuGet packages with jolt generate nuget.lock and write its lock file, as NuGet chooses versions
  As a developer adding or upgrading a NuGet package
  I want one command that resolves the dependency graph and writes a reviewable lock file
  So that builds never resolve anything and stay reproducible

  Background:
    Given "rules/dotnet.rules" defines toolchain net8 : dotnet { target_framework = "net8.0"  packages = ["Example.App/1.0.0"]  lock = "nuget.lock" }
    And the test feed serves "Example.App/1.0.0", whose .nuspec has a dependency group for net8.0 with "Example.Util" [1.2.0, ) and "Example.Json" [2.0.0, ), and a group for net462 with "Example.Legacy" [1.0.0, )
    And the .nuspec of "Example.Json/2.0.0" has a group for netstandard2.0 with "Example.Util" [1.5.0, )
    And the feed holds "Example.Util" in the versions 1.2.0, 1.5.0 and 1.9.0

  @DOTNET-002-S01
  Scenario: The closure is resolved for the target framework and the lock written with hashes and edges
    When the user runs "jolt generate nuget.lock net8"
    Then "rules/nuget.lock" holds the entries "Example.App/1.0.0", "Example.Json/2.0.0" and "Example.Util/1.5.0", each with the sha512 of its .nupkg and its deps
    And it holds no entry of "Example.Legacy" and no entry of Example.Util 1.2.0 or 1.9.0
    And the command prints the three added packages and exits with code 0

  @DOTNET-002-S02
  Scenario: A version written in the definition wins
    Given the definition's packages are ["Example.App/1.0.0", "Example.Util/1.9.0"]
    When the user runs "jolt generate nuget.lock net8"
    Then the lock's entry of "Example.Util" is version 1.9.0, and the deps of "Example.Json/2.0.0" name "Example.Util/1.9.0"

  @DOTNET-002-S03
  Scenario: A version written in the definition above a requested range is a warning
    Given the .nuspec of "Example.Json/2.0.0" requests "Example.Util" [1.5.0, 1.8.0) instead
    And the definition's packages are ["Example.App/1.0.0", "Example.Util/1.9.0"]
    When the user runs "jolt generate nuget.lock net8"
    Then the command prints a warning naming "Example.Util", the range "[1.5.0, 1.8.0)" and "Example.Json/2.0.0"
    And the lock's entry of "Example.Util" is version 1.9.0, and the command exits with code 0

  @DOTNET-002-S04
  Scenario: Ranges that no version satisfies together are an error
    Given the .nuspec of "Example.App/1.0.0" requests "Example.Util" [1.2.0, 1.3.0) instead
    When the user runs "jolt generate nuget.lock net8"
    Then the command exits with code 1 and an error naming "net8", "Example.Util", the ranges "[1.2.0, 1.3.0)" and "[1.5.0, )" and the packages that request them
    And no lock file is written

  @DOTNET-002-S05
  Scenario: Locking the same inputs again gives the same file
    Given "jolt generate nuget.lock net8" wrote "rules/nuget.lock"
    When the user runs "jolt generate nuget.lock net8" again
    Then "rules/nuget.lock" is byte-identical and the command prints that it is unchanged

  @DOTNET-002-S06
  Scenario: A missing package names the chain that requires it and leaves the lock unchanged
    Given "rules/nuget.lock" exists and the feed answers 404 for the .nuspec of "Example.Util/1.5.0"
    When the user runs "jolt generate nuget.lock net8"
    Then the command exits with code 1 and an error naming "net8", "Example.Util/1.5.0" and the chain "Example.App/1.0.0" > "Example.Json/2.0.0" > "Example.Util/1.5.0"
    And "rules/nuget.lock" is unchanged

  @DOTNET-002-S07
  Scenario: A package without assets for the target framework is an error
    Given the .nupkg of "Example.Json/2.0.0" holds lib/net462/Example.Json.dll only
    When the user runs "jolt generate nuget.lock net8"
    Then the command exits with code 1 and an error naming "Example.Json/2.0.0", "net8.0" and "net462"

  @DOTNET-002-S08
  Scenario: Package IDs are matched without regard to case
    Given the .nuspec of "Example.Json/2.0.0" names its dependency "example.util"
    When the user runs "jolt generate nuget.lock net8"
    Then the lock holds one entry of Example.Util, keyed "Example.Util/1.5.0" as its .nuspec spells the ID

  @DOTNET-002-S09
  Scenario: A toolchain that isn't a dotnet toolchain with packages is an error
    When the user runs "jolt generate nuget.lock gcc"
    Then the command fails with an error naming "gcc" and writes no lock file

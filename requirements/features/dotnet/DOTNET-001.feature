@DOTNET-001
Feature: Name a dotnet toolchain in configurations, with NuGet packages pinned in a lock file and fetched by Jolt against their hashes
  As a developer of C# code
  I want a .NET SDK toolchain and the NuGet packages my code uses pinned by a lock file and fetched by Jolt
  So that builds of it are reproducible and no build job needs the network

  Background:
    Given "rules/dotnet.rules" defines toolchain net8 : dotnet { version = "8"  target_framework = "net8.0"  packages = ["Serilog.Sinks.Console/6.0.0"]  lock = "nuget.lock" }
    And "rules/nuget.lock" was written by jolt generate nuget.lock for that definition, and pins Serilog.Sinks.Console 6.0.0 and its dependency Serilog 4.0.0 with their sha512 hashes
    And the configuration "linux-amd64" names the toolchain net8
    And the dotnet on PATH runs the SDK 8.0.404, whose root holds the targeting pack and the shared runtime of net8.0

  @DOTNET-001-S01
  Scenario: The locked packages are fetched by Jolt and checked against their hashes
    When the user runs "jolt build app" for a task that uses a rule of the family dotnet
    Then a dotnet.packages job named by "net8" and "linux-amd64" fetches "serilog.sinks.console/6.0.0/serilog.sinks.console.6.0.0.nupkg" and "serilog.4.0.0.nupkg" from the feed's package base address and checks their sha512
    And no job of the build has network access

  @DOTNET-001-S02
  Scenario: An unchanged lock file is found in the cache
    Given "jolt build app" succeeded
    When the user changes a C# source file of "app" and runs "jolt build app"
    Then the dotnet.packages job is a cache hit and fetches nothing

  @DOTNET-001-S03
  Scenario: A tampered package fails the fetch
    Given the feed serves "serilog.4.0.0.nupkg" with content whose sha512 differs from the lock's
    When the user runs "jolt build app"
    Then the dotnet.packages job fails with an error naming "Serilog", "4.0.0" and both hashes, and nothing is published

  @DOTNET-001-S04
  Scenario: A stale lock is an error that says to lock again
    Given the definition's packages are changed to ["Serilog.Sinks.Console/6.1.0"] and "rules/nuget.lock" is not written again
    When the user runs "jolt build app"
    Then the build fails before it starts with an evaluation error naming "net8", "rules/nuget.lock" and saying to run "jolt generate nuget.lock net8"

  @DOTNET-001-S05
  Scenario: client.conf replaces the definition's source without changing fingerprints
    Given "jolt build app" succeeded fetching from nuget.org
    And the user's client.conf holds nuget { source = "https://nuget.example.com/v3/index.json" }
    When the user runs "jolt clean app" and "jolt build app"
    Then the dotnet.packages job has the same fingerprint as before
    And when it runs it reads "https://nuget.example.com/v3/index.json" and fetches the packages from the package base address it names

  @DOTNET-001-S06
  Scenario: A source without https is refused
    Given the user's client.conf holds nuget { source = "http://nuget.example.com/v3/index.json" }
    When the user runs "jolt build app"
    Then the build fails before it starts with an error naming client.conf, its line and the value, and fetches nothing

  @DOTNET-001-S07
  Scenario: The SDK's identity changes the fingerprints of the jobs that use it
    Given "jolt build app" succeeded with the SDK 8.0.404
    When the dotnet on PATH is replaced by the SDK 8.0.405 and the user runs "jolt build app"
    Then the jobs of "app" that use the toolchain run again, and the dotnet.packages job is a cache hit

  @DOTNET-001-S08
  Scenario: A floating version is an evaluation error
    Given the definition's packages are ["Serilog/4.*"]
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming "net8", the entry "Serilog/4.*" and its location

  @DOTNET-001-S09
  Scenario: A machine without a matching SDK fails the build before it starts
    Given the dotnet on PATH runs the SDK 6.0.428
    When the user runs "jolt build app"
    Then the build fails before it starts with an error naming "net8", the version "8" and the version found "6.0.428"

  @DOTNET-001-S10
  Scenario: A package with a path that escapes its directory is refused
    Given the lock pins a package whose .nupkg holds the entry "../../evil.dll", with the sha512 of that file
    When the user runs "jolt build app"
    Then the dotnet.packages job fails with an error naming the package and the entry "../../evil.dll", and nothing is published

  @DOTNET-001-S11
  Scenario: A task provides the SDK
    Given the definition net8 sets task = sdk8 instead of version, and the task "sdk8" exports toolchain { kind = dotnet  root = "dotnet" } with a dotnet root holding the dotnet program, the SDK 8.0.404 and the targeting pack and shared runtime of net8.0
    When the user runs "jolt build app"
    Then the compile of "app" runs the dotnet of the task's root, and a program of "app" used as a tool by another task runs with it
    And after a change to the task's SDK tree, "app" is compiled again while the dotnet.packages job hits in the cache

  @DOTNET-001-S12
  Scenario: A task's root without the dotnet program or one SDK fails the jobs that use it
    Given the task "sdk8" exports a dotnet root that holds no dotnet program
    When the user runs "jolt build app"
    Then the compile of "app" fails with an error naming "sdk8", the toolchain "net8" and the missing dotnet program
    And a root holding two SDKs, or no SDK, or no targeting pack of net8.0, fails likewise, naming what is wrong

  @DOTNET-001-S13
  Scenario: A task that exports no dotnet toolchain is an error
    Given the definition net8 sets task = tools, and the task "tools" exports no toolchain of kind dotnet
    When the user runs "jolt build app"
    Then the build fails with an error naming "net8" and "tools"

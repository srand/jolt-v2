@DOTNET-003
Feature: Compile C# sources into an assembly with rule.dotnet.library and rule.dotnet.executable, and publish a framework-dependent program that runs with the configuration's .NET runtime
  As a developer of C# code
  I want Jolt to compile my libraries and programs with the configuration's .NET SDK against other tasks' assemblies and locked NuGet packages
  So that they are cached and distributed like the rest of the build, and other tasks can run my programs as tools

  Background:
    Given the configuration "linux-amd64" names the toolchain net8, whose lock pins "Humanizer.Core" 2.14.1
    And "text/jolt.build" has a task "text" that uses rule.dotnet.library with sources ["src/Words.cs"] and dotnet.nuget = ["Humanizer.Core"]
    And "greeter/jolt.build" has a task "greeter" that requires "text" and uses rule.dotnet.executable with sources ["src/Program.cs"]

  @DOTNET-003-S01
  Scenario: A library is compiled into an assembly against its NuGet packages
    When the user runs "jolt build text"
    Then a dotnet.compile job runs csc with the net8.0 reference assemblies and "Humanizer.dll" of Humanizer.Core's lib/netstandard2.0 as references, without network
    And the task's dotnet artifact holds "text.dll" and "text.pdb"

  @DOTNET-003-S02
  Scenario: An executable runs with its dependencies' assemblies
    When the user runs "jolt build greeter" and then ".jolt/out/linux-amd64/greeter/bin/greeter ada"
    Then the launcher runs "lib/greeter.dll" with the toolchain's dotnet, "text.dll" and "Humanizer.dll" are in lib/ beside it, and the program prints the greeting

  @DOTNET-003-S03
  Scenario: The same inputs give a byte-identical assembly
    Given "jolt build text" succeeded
    When the user runs "jolt build --force text"
    Then "text.dll" and "text.pdb" are byte-identical to those of the first build

  @DOTNET-003-S04
  Scenario: Changing a library's source compiles its dependents again
    Given "jolt build greeter" succeeded
    When the user changes "text/src/Words.cs" and runs "jolt build greeter"
    Then the dotnet.compile jobs of "text" and "greeter" run again, and the dotnet.packages job is a cache hit

  @DOTNET-003-S05
  Scenario: A compile error fails the job with csc's output
    Given "text/src/Words.cs" has a syntax error on line 7
    When the user runs "jolt build text"
    Then the dotnet.compile job fails, and its line is followed by csc's error naming "Words.cs" and line 7

  @DOTNET-003-S06
  Scenario: A NuGet package that isn't in the lock is an evaluation error
    Given the task "text" sets dotnet.nuget = ["Serilog"], which the lock doesn't hold
    When the user runs "jolt build text"
    Then the build fails with an evaluation error naming "text", "Serilog", "net8" and saying to add it to the toolchain's packages and run jolt generate nuget.lock

  @DOTNET-003-S07
  Scenario: The targeting pack's source generators run
    Given "text/src/Words.cs" declares a JsonSerializerContext with [JsonSerializable(typeof(Word))]
    When the user runs "jolt build text"
    Then the dotnet.compile job passes the targeting pack's System.Text.Json source generator with -analyzer, and the job succeeds

  @DOTNET-003-S08
  Scenario: Another task runs the program as a tool with the .NET runtime
    Given a task "banner" with a rule whose job runs ${greeter} with tool greeter = task greeter
    When the user runs "jolt build banner"
    Then the job runs the launcher with DOTNET_ROOT set to the net8 dotnet root, and its fingerprint covers net8's identity

  @DOTNET-003-S09
  Scenario: A configuration without a dotnet toolchain is an error
    Given the configuration "linux-amd64" names no dotnet toolchain
    When the user runs "jolt build text"
    Then the build fails with an evaluation error naming "text", rule.dotnet.library and "linux-amd64"

  @DOTNET-003-S10
  Scenario: Two task assemblies with one file name are an error
    Given a task "util/text" in another directory uses rule.dotnet.library with name = "text", and "greeter" also requires it
    When the user runs "jolt build greeter"
    Then the build fails with an evaluation error naming "greeter", "text" and "util/text"

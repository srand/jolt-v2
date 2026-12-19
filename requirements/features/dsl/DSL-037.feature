@DSL-037
Feature: Lay out a named artifact's files with the placement operator / and as
  As a rule or task author
  I want to decide where each file of an artifact appears
  So that artifacts land where users expect them, and can be copied as they are, without rule-specific placement in Jolt

  @DSL-037-S01
  Scenario: A directory's contents at the artifact's root
    Given task "site" has a job that writes html/index.html and html/css/a.css, and its export html block holds files = "." / outputs("html/", strip = 1)
    When the user runs "jolt build site@linux-amd64-gcc"
    Then ".jolt/out/linux-amd64-gcc/site/html/index.html" and ".jolt/out/linux-amd64-gcc/site/html/css/a.css" exist, and ".jolt/out/linux-amd64-gcc/site/html/html" doesn't

  @DSL-037-S02
  Scenario: Files placed into a directory keep their paths
    Given task "gen" has a job that writes include/a/b.h and include/c.h, and its export headers block holds files = "inc" / outputs("include/")
    When the user runs "jolt build gen"
    Then the headers artifact holds inc/include/a/b.h and inc/include/c.h

  @DSL-037-S03
  Scenario: strip = "all" flattens every file below a directory
    Given the task of S02 with files = "inc" / outputs("include/", strip = "all")
    When the user runs "jolt build gen"
    Then the headers artifact holds inc/b.h and inc/c.h

  @DSL-037-S04
  Scenario: A single file is placed under a new name
    Given task "app" whose link writes "app", and whose export bin block holds program = outputs("app")[0] as "bin/tool"
    When the user runs "jolt build app"
    Then the bin artifact holds bin/tool, and a dependent task's deps.bin.program names that bin/tool

  @DSL-037-S05
  Scenario: A dependent task's job sees the laid-out artifact
    Given task "user" requires "site" and runs a job that lists ${deps}/site/html
    When the user runs "jolt build user"
    Then the job lists index.html and css/a.css below /jolt/deps/linux-amd64-gcc/site/html

  @DSL-037-S06
  Scenario: Changing a placement reruns only the layout job
    Given "jolt build site" succeeded
    And the export html block was changed to files = "www" / outputs("html/", strip = 1)
    When the user runs "jolt build site"
    Then the job that writes html/ is found in the cache, the artifact.layout job of site's html artifact runs, and ".jolt/out/linux-amd64-gcc/site/html/www/index.html" exists

  @DSL-037-S07
  Scenario: Two files placed at one path are an evaluation error
    Given an export headers block holding files = outputs("a/x.h")[0] as "inc/x.h" + outputs("b/x.h")[0] as "inc/x.h"
    When the user runs "jolt build gen"
    Then evaluation fails with an error naming inc/x.h, both sources and the export block's location

  @DSL-037-S08
  Scenario: Renaming more than one file is an evaluation error
    Given an export bin block holding program = outputs(".o") as "bin/tool"
    When the user runs "jolt build app"
    Then evaluation fails with an error saying that as needs exactly one file, how many outputs(".o") has, and the location

  @DSL-037-S09
  Scenario: A collision that only the job's files show fails the layout job
    Given task "gen" whose job writes a/x.h and b/x.h, and whose export headers block holds files = "inc" / outputs("a/", strip = "all") + "inc" / outputs("b/", strip = "all")
    When the user runs "jolt build gen"
    Then the artifact.layout job of gen's headers artifact fails with an error naming inc/x.h, a/x.h and b/x.h

  @DSL-037-S10
  Scenario: strip outside a placement is an evaluation error
    Given task "gen" whose use block of rule.tree holds files = outputs("include/", strip = 1)
    When the user runs "jolt build gen"
    Then evaluation fails with an error saying that strip only applies to a value placed with / in an export block, naming the location

  @DSL-037-S11
  Scenario: as places a directory's contents under a new name
    Given task "site" has a job that writes html/index.html and html/css/a.css, and its export html block holds files = outputs("html/")[0] as "www"
    When the user runs "jolt build site"
    Then the html artifact holds www/index.html and www/css/a.css

  @DSL-037-S12
  Scenario: A pattern picks files inside an output directory
    Given task "greeter" has a job that writes the directory lib/ holding greeter.dll, Humanizer.dll and greeter.runtimeconfig.json, and its export lib block holds files = "lib/greeter" / outputs("lib/*.dll", strip = "all")
    When the user runs "jolt build greeter"
    Then the lib artifact holds lib/greeter/greeter.dll and lib/greeter/Humanizer.dll and no greeter.runtimeconfig.json

  @DSL-037-S13
  Scenario: A pattern that matches nothing places nothing
    Given the task of S12 whose job wrote no .pdb file, and whose export lib block also holds "lib/greeter" / outputs("lib/*.pdb", strip = "all")
    When the user runs "jolt build greeter"
    Then the build succeeds and the lib artifact holds no .pdb file

  @DSL-037-S14
  Scenario: rule.tree's tree artifact holds its files at its root
    Given task "stage" uses rule.tree with files = { "etc/app.conf" = "app.conf" }
    When the user runs "jolt build stage"
    Then ".jolt/out/linux-amd64-gcc/stage/tree/etc/app.conf" exists and ".jolt/out/linux-amd64-gcc/stage/tree/tree" doesn't

  @DSL-037-S15
  Scenario: A .NET program's launcher and assemblies are two artifacts that can be copied apart
    Given the task "greeter" of examples/dotnet uses rule.dotnet.executable and requires the library task "text"
    When the user runs "jolt build greeter", copies ".jolt/out/linux-amd64/greeter/bin/*" to "root/usr/bin/" and ".jolt/out/linux-amd64/greeter/lib/*" to "root/usr/lib/", and runs "root/usr/bin/greeter ada"
    Then "root/usr/lib/greeter/" holds greeter.dll, greeter.runtimeconfig.json, text.dll and Humanizer.dll, "root/usr/bin/" holds only greeter, and the program prints the greeting

  @DSL-037-S16
  Scenario: A C++ program's shared libraries are a lib artifact that can be copied apart
    Given a task "app" that uses rule.cxx.executable and requires a task "core" that uses rule.cxx.library with cxx.shared = true
    When the user runs "jolt build app@linux-amd64-gcc", copies ".jolt/out/linux-amd64-gcc/app/bin/*" to "root/usr/bin/" and ".jolt/out/linux-amd64-gcc/app/lib/*" to "root/usr/lib/", and runs "root/usr/bin/app"
    Then "root/usr/bin/" holds only app, "root/usr/lib/" holds libcore.so, and the program runs, finding libcore.so through its rpath $ORIGIN/../lib

  @DSL-037-S17
  Scenario: A program without shared libraries has an empty lib artifact
    Given a task "tool" that uses rule.cxx.executable and requires only static libraries, and a task "pkg" that requires "tool" and uses rule.tree with files = "lib" / tool.lib.files (DSL-039)
    When the user runs "jolt build pkg@linux-amd64-gcc" and "jolt build pkg@windows-amd64-gcc"
    Then both builds succeed, tool.lib.files is empty in both, and ".jolt/out/linux-amd64-gcc/tool/lib/" is an empty directory when "tool" is requested

  @DSL-037-S18
  Scenario: A Rust program's C++ shared library is in its lib artifact and found through its rpath
    Given a task "rs" that uses rule.rust.executable with cc = true and requires a task "core" that uses rule.cxx.library with cxx.shared = true
    When the user runs "jolt build rs@linux-amd64-gcc", copies ".jolt/out/linux-amd64-gcc/rs/bin/*" to "root/usr/bin/" and ".jolt/out/linux-amd64-gcc/rs/lib/*" to "root/usr/lib/", and runs "root/usr/bin/rs"
    Then "root/usr/lib/" holds libcore.so and the program runs, finding it through its rpath $ORIGIN/../lib

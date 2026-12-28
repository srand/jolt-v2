@ENGINE-006
Feature: Show build progress and the output of jobs, and keep their logs
  As a developer or CI pipeline
  I want to see what the build is doing and every warning and error as it happens
  So that I can follow a build live and read its full output afterwards

  Background:
    Given a workspace "ws" whose default configuration is "linux-amd64-gcc"
    And a task "lib" with compile jobs whose first outputs are "a.o" and "b.o"
    And the local cache and the shared cache are empty

  @ENGINE-006-S01
  Scenario: A finished job prints one line with its state, name and duration
    Given compiling "a.o" takes 1.2 seconds and prints nothing
    When the user runs "jolt build lib" in "ws"
    Then the output has the line "succeeded lib@linux-amd64-gcc cxx.compile a.o (1.2 s)"
    And no line follows it that belongs to that job

  @ENGINE-006-S02
  Scenario: A failed job's complete output follows its line
    Given compiling "b.o" fails and prints 300 lines to stderr
    When the user runs "jolt build lib" in "ws"
    Then the line for "lib@linux-amd64-gcc cxx.compile b.o" starts with "failed"
    And all 300 lines follow it

  @ENGINE-006-S03
  Scenario: A succeeded job's warnings are shown
    Given compiling "a.o" succeeds and prints "a.cpp:7: warning: unused variable 'x'" to stderr
    When the user runs "jolt build lib" in "ws"
    Then "a.cpp:7: warning: unused variable 'x'" follows the line for "lib@linux-amd64-gcc cxx.compile a.o"

  @ENGINE-006-S04
  Scenario: Output of jobs running at the same time is never interleaved
    Given compiling "a.o" and compiling "b.o" both print 100 lines while running at the same time
    When the user runs "jolt build lib" in "ws"
    Then the 100 lines of each job are printed together, directly after that job's line

  @ENGINE-006-S05
  Scenario: A terminal gets a status line
    Given the client's stdout is a terminal 80 columns wide
    When the user runs "jolt build lib" in "ws"
    Then the bottom line shows the numbers of succeeded, cached, running, waiting and failed jobs and the longest-running job
    And the bottom line is updated at least once per second and is at most 80 columns wide

  @ENGINE-006-S06
  Scenario: Output that isn't a terminal has no status line and no escape codes
    Given the client's stdout is a pipe
    When the user runs "jolt build lib" in "ws"
    Then the output contains no terminal escape codes
    And the output has one line for each compile job of "lib"

  @ENGINE-006-S07
  Scenario: A cache hit doesn't replay the job's output
    Given "jolt build lib" has succeeded in "ws" and compiling "a.o" printed a warning
    When the user runs "jolt build lib" in "ws" again
    Then the output doesn't contain the warning
    And the output has no line for "lib@linux-amd64-gcc cxx.compile a.o"

  @ENGINE-006-S08
  Scenario: A build's logs are kept under .jolt/log
    Given the build starts at 2026-11-26 20:33:09 UTC
    When the user runs "jolt build lib" in "ws"
    Then ".jolt/log/20261126T203309Z/jolt.log" holds everything the client printed, without the status line
    And ".jolt/log/20261126T203309Z/linux-amd64-gcc/lib/cxx.compile-a.o.log" holds the complete output of compiling "a.o"
    And ".jolt/log/latest" holds "20261126T203309Z"

  @ENGINE-006-S09
  Scenario: Two builds starting in the same second get separate log directories
    Given ".jolt/log/20261126T203309Z" already exists
    When a build starts at 2026-11-26 20:33:09 UTC
    Then its logs are written to ".jolt/log/20261126T203309Z-2"

  @ENGINE-006-S10
  Scenario: Only the 10 most recent builds' logs are kept
    Given ".jolt/log" holds the logs of 10 earlier builds
    When the user runs "jolt build lib" in "ws"
    Then ".jolt/log" holds exactly 10 log directories
    And the oldest earlier build's log directory is removed

  @ENGINE-006-S11
  Scenario: Workspace paths in job output point at the client's checkout
    Given the client's workspace is at "/home/alice/ws"
    And compiling "a.o" ran on a worker whose copy of the workspace is at "/var/jolt/work/17/ws"
    And it printed "/var/jolt/work/17/ws/lib/a.cpp:7: warning: unused variable 'x'" and "assert failed in /jolt/ws/lib/a.cpp"
    When the client prints the job's output
    Then it prints "/home/alice/ws/lib/a.cpp:7: warning: unused variable 'x'" and "assert failed in /home/alice/ws/lib/a.cpp"

  @ENGINE-006-S12
  Scenario: The verbose level shows the jobs that don't execute commands
    When the user runs "jolt build -v lib"
    Then the output has a line like "succeeded parse lib/jolt.build (0.0 s)" for each recipe
    And a line for the instantiation of "lib@linux-amd64-gcc"
    And a line for the lookup of each job of "lib", ending its name with ": hit" or ": miss"

  @ENGINE-006-S13
  Scenario: The default level doesn't show them
    When the user runs "jolt build lib"
    Then the output has no line for a parse, instantiate or lookup job

  @ENGINE-006-S14
  Scenario: The debug level shows fingerprints and lookup results
    When the user runs "jolt -vv build lib"
    Then the output shows, for the lookup of the compile job of "a.o", its fingerprint and whether it hit
    And for a compile that hit, the hash of the include record that matched and the number of headers it lists

  @ENGINE-006-S15
  Scenario: The debug level shows commands and their sandbox
    Given the compile job of "a.o" isn't in the cache
    When the user runs "jolt build -vv lib"
    Then before the compile's line, the output shows its complete command with the real paths of its source and of "a.o", its environment, its working directory, and the paths its sandbox lets it read and write

  @ENGINE-006-S16
  Scenario: jolt.log always has the debug level
    When the user runs "jolt build lib" without -v
    Then the terminal shows no fingerprint
    And the jolt.log of the build's directory in .jolt/log has the fingerprints, lookup results and commands of the debug level

  @ENGINE-006-S17
  Scenario: A build that executed a job ends with its total time
    Given compiling "a.o" and "b.o" isn't in the cache
    And the build takes 80.4 seconds from the start of "jolt build lib"
    When the user runs "jolt build lib" in "ws"
    Then the last line of the output is "build succeeded in 1 min 20 s"
    And it is also the last line of the build's jolt.log

  @ENGINE-006-S18
  Scenario: A build of cache hits prints no total time
    Given "jolt build lib" has succeeded in "ws"
    When the user runs "jolt build lib" in "ws" again
    Then the output has no line starting with "build succeeded in"

  @ENGINE-006-S19
  Scenario: A failed build's summary has the total time
    Given compiling "b.o" fails
    And the build takes 12.3 seconds from the start of "jolt build lib"
    When the user runs "jolt build lib" in "ws"
    Then the last line of the output starts with "build failed in 12 s: "
    And it goes on with the numbers of succeeded, failed and cancelled jobs

  @ENGINE-006-S20
  Scenario: A failed build in which no job executed has no total time
    Given "lib/jolt.build" reads a configuration attribute that "linux-amd64-gcc" doesn't define
    When the user runs "jolt build lib" in "ws"
    Then the last line of the output starts with "build failed: "

  @ENGINE-006-S21
  Scenario Outline: The total time is written in the largest units that fit
    Given the build takes <seconds> seconds and executes a job
    When the build succeeds
    Then the last line of the output is "build succeeded in <time>"

    Examples:
      | seconds | time       |
      | 4.25    | 4.2 s      |
      | 42.7    | 42 s       |
      | 80.4    | 1 min 20 s |
      | 3725.0  | 1 h 2 min  |

  @ENGINE-006-S22
  Scenario: Preparing the Nix environment is reported as a job
    Given "ws"'s jolt.workspace names the Nix shell "shell.nix", which was edited since the last build, so that preparing it runs nix-instantiate and nix-shell for 1.6 seconds
    When the user runs "jolt build lib" in "ws"
    Then the output has the line "succeeded nix.prepare shell.nix (1.6 s)" before the first line of a job of "lib"
    And it has no line ending with "..."

  @ENGINE-006-S23
  Scenario: Work that only checks what it kept prints no line at the default level
    Given "ws"'s Nix shell and toolchains are unchanged since the last build, so the client uses what it kept of them
    When the user runs "jolt build lib" in "ws"
    Then the output has no line of the kinds nix.prepare and toolchain.discover
    And with "jolt build -v lib" it has the line "succeeded nix.prepare shell.nix: kept (0.0 s)"

  @ENGINE-006-S24
  Scenario: Staging a job for longer than a second is reported as a job
    Given staging "lib@linux-amd64-gcc cxx.compile a.o" takes 3 seconds, for its dependency artifacts
    When the user runs "jolt build lib" in "ws"
    Then the output has the line "succeeded stage lib@linux-amd64-gcc cxx.compile a.o (3.0 s)" before the line of "lib@linux-amd64-gcc cxx.compile a.o"
    And it has no line ending with "..."

  @ENGINE-006-S25
  Scenario: At the verbose level a job's line has its staging time
    Given staging "lib@linux-amd64-gcc cxx.compile a.o" takes 3.2 seconds and its command 1.0 second
    When the user runs "jolt build -v lib" in "ws"
    Then the output has the line "succeeded lib@linux-amd64-gcc cxx.compile a.o (1.0 s, staged in 3.2 s)"
    And with "jolt build lib" the line is "succeeded lib@linux-amd64-gcc cxx.compile a.o (1.0 s)"

  @ENGINE-006-S26
  Scenario: jolt.log names a compile's matched include record without listing its headers
    Given "a.cpp" includes "a.h" and "b.h" but not "c.h", another header of "lib", and "jolt build lib" succeeded
    And "c.h" has changed since, so that no fingerprint is kept for the compile job of "a.o" (IDENT-004) and its lookup matches include records
    When the user runs "jolt build lib" again
    Then jolt.log shows, for the lookup of the compile job of "a.o", the hash of the include record that matched and that it lists 2 headers
    And jolt.log doesn't name "a.h" or "b.h" for that lookup
    And "jolt inspect -vv" of that compile job shows the include record's headers "a.h" and "b.h"

  @ENGINE-006-S27
  Scenario: A Nix shell that can't be prepared fails as a job
    Given "ws"'s Nix shell "shell.nix" has a syntax error
    When the user runs "jolt build lib" in "ws"
    Then the output has a line "failed nix.prepare shell.nix (<time>)" followed by nix-instantiate's error
    And the build fails before any job of "lib" runs

  @ENGINE-006-S28
  Scenario: The client's once-per-build steps count as jobs and staging doesn't
    Given a build of "lib" in "ws" that prepares the Nix environment, indexes the workspace and runs 3 compiles and an archive, each staged
    When the build succeeds
    Then the summary's count of succeeded jobs includes nix.prepare and index once each and the 4 jobs that ran commands
    And no stage line counts toward it

  @ENGINE-006-S29
  Scenario: A download shows a transfer line while it runs
    Given a task "boost.src" whose rule.http.get downloads "boost_1_86_0.tar.gz" of 141 MB at about 12 MB/s
    When the user runs "jolt build boost.src" in a terminal
    Then while it downloads, the line above the status line starts with "↓ boost.src http.get boost_1_86_0.tar.gz", has a bar, a percentage, the bytes done of "141 MB" and a rate in MB/s
    And when the download ends that line goes, and the job's line "succeeded boost.src http.get boost_1_86_0.tar.gz (<time>)" is printed above the status line

  @ENGINE-006-S30
  Scenario: At most 4 transfer lines are shown
    Given 6 tasks whose rule.http.get downloads run at the same time
    When the user runs "jolt build" in a terminal
    Then the 4 downloads that started first have transfer lines, followed by the line "and 2 more transfers", above the status line

  @ENGINE-006-S31
  Scenario: No transfer line is printed when stdout isn't a terminal
    Given a task "boost.src" whose rule.http.get downloads "boost_1_86_0.tar.gz"
    When the user runs "jolt build boost.src" with stdout redirected to a file
    Then the file has no line starting with "↓" or "↑"

  @ENGINE-006-S32
  Scenario: The first interrupt says what the build waits for
    Given a build of "all" in "ws" with 3 jobs running
    When the user interrupts the build once
    Then the output has the line "interrupted: waiting for 3 running jobs; interrupt again to cancel them"

  @ENGINE-006-S33
  Scenario: One more transfer is named in the singular
    Given 5 tasks whose rule.http.get downloads run at the same time
    When the user runs "jolt build" in a terminal
    Then the line after the 4 transfer lines is "and 1 more transfer"

  @ENGINE-006-S34
  Scenario: A command's stderr is printed in red on the client's stderr when that is a terminal
    Given the compile "lib@linux-amd64-gcc cxx.compile a.o" in "ws" fails, and gcc writes "a.c:3:1: error: expected ';'" to stderr
    When the user runs "jolt build lib" in "ws" in a terminal
    Then the client's stdout has the line "failed lib@linux-amd64-gcc cxx.compile a.o (<time>)"
    And right after it the client's stderr has "\x1b[31ma.c:3:1: error: expected ';'\x1b[0m" followed by a newline

  @ENGINE-006-S35
  Scenario: A command's stderr has no escape codes when the client's stderr isn't a terminal
    Given the compile "lib@linux-amd64-gcc cxx.compile a.o" in "ws" fails, and gcc writes "a.c:3:1: error: expected ';'" to stderr
    When the user runs "jolt build lib 2> err.txt" in "ws" in a terminal
    Then err.txt has the line "a.c:3:1: error: expected ';'" without escape codes
    And the client's stdout has the job's line and no output of gcc

  @ENGINE-006-S36
  Scenario: NO_COLOR turns the red off
    Given the compile "lib@linux-amd64-gcc cxx.compile a.o" in "ws" fails, and gcc writes "a.c:3:1: error: expected ';'" to stderr
    When the user runs "NO_COLOR=1 jolt build lib" in "ws" in a terminal
    Then the client's stderr has the line "a.c:3:1: error: expected ';'" without escape codes

  @ENGINE-006-S37
  Scenario: A job that ran on a worker has its stderr in red too
    Given a task "app" in "ws" whose job "app@linux-amd64-gcc job out" writes "warning: deprecated" to stderr and "done" to stdout, and runs on a worker of the cluster
    When the user runs "jolt build --remote app" in "ws" in a terminal
    Then the client's stdout has "done" after the job's line
    And its stderr has "\x1b[31mwarning: deprecated\x1b[0m"

  @ENGINE-006-S38
  Scenario: A job's stdout and stderr are shown in the order they arrived, without the red in the logs
    Given a job of "ws" whose command writes "one" to stdout, then after 100 ms "two" to stderr, then after 100 ms "three" to stdout
    When the user runs "jolt build" in "ws" in a terminal whose stdout and stderr are the same
    Then the terminal shows "one" in grey, "two" in red and "three" in grey, in that order, after the job's line
    And the job's log file holds "one", "two" and "three" in that order without escape codes

  @ENGINE-006-S39
  Scenario: A job's name shows only the parameters bound to values other than their default
    Given the task "lib" has param debug: bool = false and param opt: int = 2
    When the user runs "jolt build lib:debug=true,opt=2" in "ws"
    Then the output has a line that starts with "succeeded lib:debug=true@linux-amd64-gcc cxx.compile a.o ("
    And the jolt.log of the build names the job "lib:debug=true@linux-amd64-gcc cxx.compile a.o"
    And no line names "opt=2" but the request job's, which names the request as typed: "request lib:debug=true,opt=2"

  @ENGINE-006-S40
  Scenario: Two instances of a task keep their job logs apart
    Given the task "lib" has param debug: bool = false, the task "app" requires lib, and the task "tool" requires lib { debug = true }
    When the user runs "jolt build app tool" in "ws"
    Then the build's log directory holds "linux-amd64-gcc/lib/cxx.compile-a.o.log" and "linux-amd64-gcc/lib+debug=true/cxx.compile-a.o.log"

  @ENGINE-006-S41
  Scenario: A long job's output scrolls in the output window while it runs
    Given a task "boost" in "ws" whose job "boost@linux-amd64-gcc cmake.configure build" writes "-- Looking for pthread.h", then after 2 s "-- Looking for pthread.h - found" to stdout, then runs for 5 s more
    When the user runs "jolt build boost" in "ws" in a terminal
    Then 3 s after the job started, the two lines above the status line are "boost@linux-amd64-gcc cmake.configure build: -- Looking for pthread.h" and "boost@linux-amd64-gcc cmake.configure build: -- Looking for pthread.h - found"
    And no line naming the job has been printed above the window yet

  @ENGINE-006-S42
  Scenario: The output of a job that runs on a worker scrolls in the window too
    Given a task "app" in "ws" whose job "app@linux-amd64-gcc job out" writes "step 1 of 3" to stderr and then runs for 5 s, and runs on a worker of the cluster
    When the user runs "jolt build --remote app" in "ws" in a terminal
    Then while the job runs, the window's last line is "app@linux-amd64-gcc job out: step 1 of 3", without escape codes

  @ENGINE-006-S43
  Scenario: The window shows what a progress display redraws, without control characters, cut to one column less than the terminal's width
    Given a job "app@linux-amd64-gcc job out" of "ws" that writes "\x1b[1m10%\x1b[0m\r\x1b[1m55%\x1b[0m" to stdout without a newline and then runs for 5 s
    When the user runs "jolt build" in "ws" in a terminal 31 columns wide
    Then while the job runs, the window's last line is "app@linux-amd64-gcc job out: 5", the first 30 characters of "app@linux-amd64-gcc job out: 55%"

  @ENGINE-006-S50
  Scenario: A progress display that ends each update with a carriage return shows its latest update in the window
    Given a job "app@linux-amd64-gcc job out" of "ws" that writes "10%\r" and then "55%\r" to stdout and then runs for 5 s
    When the user runs "jolt build" in "ws" in a terminal
    Then while the job runs, the window's last line is "app@linux-amd64-gcc job out: 55%"

  @ENGINE-006-S44
  Scenario: The window holds the 10 most recent lines of all running jobs, in the order they arrived
    Given a job "a@linux-amd64-gcc job out" of "ws" that writes "a1" to "a8", one line every 100 ms, and a job "b@linux-amd64-gcc job out" that starts 50 ms later and writes "b1" to "b8", one line every 100 ms, both then running for 5 s
    When the user runs "jolt build -j 2" in "ws" in a terminal 40 lines high
    Then while they run, the window has 10 lines: the last 10 of "a1", "b1", "a2", "b2" and so on up to "b8", each starting with its job's name and ": "

  @ENGINE-006-S45
  Scenario: A finished job's output is printed above the window in one piece, and the window goes when the build ends
    Given a job "app@linux-amd64-gcc job out" of "ws" that writes "one" and "two" to stdout over 3 s and succeeds, and a job "lib@linux-amd64-gcc job out" that writes "x" and runs for 10 s
    When the user runs "jolt build -j 2" in "ws" in a terminal
    Then once app's job finishes, the line "succeeded app@linux-amd64-gcc job out (3.0 s)" followed by "one" and "two" is printed above the window, while the window still shows "lib@linux-amd64-gcc job out: x"
    And once the build ends, the terminal has no line that starts with "lib@linux-amd64-gcc job out: " or "app@linux-amd64-gcc job out: "
    And the build's jolt.log has no line that starts with "app@linux-amd64-gcc job out: "

  @ENGINE-006-S46
  Scenario: Without a terminal, a job that writes nothing for 60 s is reported, and its output stays in one piece
    Given a job "boost@linux-amd64-gcc cmake.configure build" of "ws" that writes nothing for 125 s, then writes "-- Configuring done" to stdout and succeeds, and client.conf doesn't set running_interval
    When the user runs "jolt build" in "ws" with stdout and stderr redirected to a file
    Then the file has the lines "running boost@linux-amd64-gcc cmake.configure build (1 min 0 s)" and "running boost@linux-amd64-gcc cmake.configure build (2 min 0 s)", in that order, and no other line that starts with "running "
    And the line that starts with "succeeded boost@linux-amd64-gcc cmake.configure build (" is directly followed by "-- Configuring done"
    And the build's jolt.log has no line that starts with "running "

  @ENGINE-006-S47
  Scenario: With --mute there is no output window and only a failed job's output is printed
    Given a job "lib@linux-amd64-gcc cxx.compile a.o" of "ws" that writes "a.c:1:1: warning: unused" to stderr, runs for 5 s and succeeds, and a job "lib@linux-amd64-gcc cxx.compile b.o" that writes "b.c:3:1: error: expected ';'" to stderr and fails
    When the user runs "jolt build --mute lib" in "ws" in a terminal
    Then while the jobs run, the terminal has no line that starts with "lib@linux-amd64-gcc cxx.compile a.o: "
    And the line that starts with "succeeded lib@linux-amd64-gcc cxx.compile a.o (" is not followed by "a.c:1:1: warning: unused"
    And the line that starts with "failed lib@linux-amd64-gcc cxx.compile b.o (" is followed by "b.c:3:1: error: expected ';'" on stderr
    And the job log file "linux-amd64-gcc/lib/cxx.compile-a.o.log" and the build's jolt.log hold "a.c:1:1: warning: unused"

  @ENGINE-006-S48
  Scenario: -m hides the window and the output of a succeeded job that ran on a worker
    Given a task "app" in "ws" whose job "app@linux-amd64-gcc job out" writes "step 1 of 3" to stdout, runs for 5 s and succeeds, and runs on a worker of the cluster
    When the user runs "jolt build -m --remote app" in "ws" in a terminal
    Then while the job runs, the terminal has no line that starts with "app@linux-amd64-gcc job out: "
    And the line that starts with "succeeded app@linux-amd64-gcc job out (" is not followed by "step 1 of 3"

  @ENGINE-006-S49
  Scenario: Only a job that itself writes nothing is reported, whatever other jobs print
    Given a job "lib@linux-amd64-gcc job a" of "ws" that writes a line to stdout every 10 s and succeeds after 100 s, a job "lib@linux-amd64-gcc job b" that writes nothing and succeeds after 70 s, and jobs that finish and print their lines every 5 s meanwhile, and client.conf doesn't set running_interval
    When the user runs "jolt build -j 4" in "ws" with stdout redirected to a file
    Then the file has the line "running lib@linux-amd64-gcc job b (1 min 0 s)"
    And no line that starts with "running lib@linux-amd64-gcc job a"

  @ENGINE-006-S51
  Scenario: A command's stdout is printed in grey on the client's stdout when that is a terminal
    Given a job "app@linux-amd64-gcc job out" of "ws" that writes "-- Configuring done" to stdout and succeeds
    When the user runs "jolt build" in "ws" in a terminal
    Then the client's stdout has the line "succeeded app@linux-amd64-gcc job out (<time>)" without escape codes
    And right after it "\x1b[90m-- Configuring done\x1b[0m" followed by a newline
    And with NO_COLOR=1, or with stdout redirected to a file, the line "-- Configuring done" has no escape codes

  @ENGINE-006-S52
  Scenario Outline: A job's line has its duration in the format of the total time
    Given compiling "a.o" takes <seconds> seconds and prints nothing
    When the user runs "jolt build lib" in "ws"
    Then the output has the line "succeeded lib@linux-amd64-gcc cxx.compile a.o (<time>)"

    Examples:
      | seconds | time       |
      | 1.25    | 1.2 s      |
      | 42.7    | 42 s       |
      | 69.4    | 1 min 9 s  |
      | 3725.0  | 1 h 2 min  |

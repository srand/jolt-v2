@DSL-025
Feature: Write a job's command as a Python script that gets the rule's values as globals
  As a rule author
  I want to write a job's command in Python with the rule's values at hand
  So that code generators don't need every value passed on a command line

  Background:
    Given "rules/gen.rules" has rule gen.version with param version: string and a job with outputs = ["gen/version.h"]
    And the task "app" uses rule.gen.version with version = "1.2"

  @DSL-025-S01
  Scenario: An inline Python block reads the rule's params and writes an output
    Given the job's run is python { (out / "gen/version.h").write_text(f'#define VERSION "{version}"\n') }
    When the user runs "jolt build app"
    Then gen/version.h of the job's output holds "#define VERSION \"1.2\""

  @DSL-025-S02
  Scenario: A script file gets its arguments and the same globals
    Given the job's run is python ["gen_version.py", "--upper"], and "rules/gen_version.py" writes version and sys.argv[1] to out / "gen/version.h"
    When the user runs "jolt build app"
    Then gen/version.h holds "1.2" and "--upper"

  @DSL-025-S03
  Scenario: Braces inside Python strings and dicts don't end the block
    Given the job's run is python { d = {"brace": "{"}; print(f"{d['brace']} and }}") } followed by more of the rule
    When the user runs "jolt build app"
    Then the job runs that code, which prints "{ and }", and the rest of the rule is read as the language

  @DSL-025-S04
  Scenario: Dependencies' artifacts are attributes of deps
    Given the task "app" requires a task "lib" whose headers artifact has incpaths ["include"]
    And the job's run is python { (out / "gen/version.h").write_text(str(deps.headers.incpaths[0].name)) }
    When the user runs "jolt build app"
    Then gen/version.h holds "include"

  @DSL-025-S05
  Scenario: Changing the inline code or a value runs the job again
    Given "app" has been built
    When version is changed to "1.3" and the user runs "jolt build app"
    Then the job runs again
    And when only a comment in the Python block changes, the job runs again too

  @DSL-025-S06
  Scenario: A Python exception fails the job with its traceback
    Given the job's run is python { raise RuntimeError("no template") }
    When the user runs "jolt build app"
    Then the job fails, and its log holds the traceback naming "no template"

  @DSL-025-S07
  Scenario: An unclosed Python block is an evaluation error
    Given line 7 of "rules/gen.rules" starts python { and the block is never closed
    When the user runs "jolt build app"
    Then evaluation fails with an error naming "rules/gen.rules" line 7

  @DSL-025-S08
  Scenario: A workspace's host python3 is used for python jobs
    Given "rules/hosts.rules" has host python3 { dirs = ["/opt/py/lib"] }
    When the user runs "jolt build app"
    Then the python job runs the workspace's python3, may read "/opt/py/lib", and gets no error for defining python3

  @DSL-025-S09
  Scenario: Without a workspace definition, the fallback python3 is used
    Given no rules file of the workspace defines host python3
    When the user runs "jolt build app"
    Then the python job runs the python3 found on the PATH of the machine that runs it, and may read the directories ../lib/python3* beside it

  @DSL-025-S10
  Scenario: task is the full instance name and counts in the fingerprint
    Given the task "app" has param level: int = 1 and its python job prints task
    When the user runs "jolt build app:level=2@linux-amd64-gcc" after "jolt build app:level=1@linux-amd64-gcc" succeeded
    Then the job runs again and prints "app:level=2@linux-amd64-gcc"

  @DSL-025-S11
  Scenario: A python job waits for all of its dependencies' producers
    Given the task "app" requires "lib" and "docs", and its python job reads only deps.headers.incpaths
    When the user runs "jolt build app"
    Then the python job starts only after every job that produces an artifact of "lib" and of "docs" has succeeded

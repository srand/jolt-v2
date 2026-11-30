@DOWNLOAD-002
Feature: Check out a git repository at a pinned commit with rule.git
  As a recipe author
  I want sources from git, with submodules, pinned by commit
  So that builds are reproducible and cached without network access in their own jobs

  Background:
    Given "https://git.example/rapidyaml.git" has the commit "3f7a9c2e4b1d8a6f0c5e9b2d7a4f1c8e6b3d0a95" with the submodule "ext/c4core" at the commit "8e1c0b5d2f9a4c7e3b6d1a0f5c8e2b9d4a7f3c61"
    And the task "ryml_src" has use rule.git { url = "https://git.example/rapidyaml.git"  rev = "3f7a9c2e4b1d8a6f0c5e9b2d7a4f1c8e6b3d0a95"  submodules = true }

  @DOWNLOAD-002-S01
  Scenario: A repository is checked out at the pinned commit, with its submodules
    When the user runs "jolt build ryml_src"
    Then git.dir of "ryml_src" holds the files of the commit and "ext/c4core" at its recorded commit
    And it holds no ".git" directory or file

  @DOWNLOAD-002-S02
  Scenario: A checkout in the cache isn't fetched again
    Given "jolt build ryml_src" has run once
    When the user runs "jolt build ryml_src" again on a machine without network access
    Then the build succeeds and git isn't run

  @DOWNLOAD-002-S03
  Scenario: A branch name as rev is an evaluation error
    Given line 3 of "ryml/jolt.build" sets rev = "main"
    When the user runs "jolt build ryml_src"
    Then evaluation fails with an error naming the task "ryml_src", rev and "ryml/jolt.build" line 3

  @DOWNLOAD-002-S04
  Scenario: A commit the repository doesn't have fails the job
    Given rev names a commit "0000000000000000000000000000000000000001" that the repository doesn't have
    When the user runs "jolt build ryml_src"
    Then the job fails with an error naming the job, the url, the rev and git's message

  @DOWNLOAD-002-S05
  Scenario: depth and reference don't change the fingerprint
    Given "jolt build ryml_src" has run once
    When depth is set to 0 and reference to "/srv/mirrors/rapidyaml.git", and the user runs "jolt build ryml_src"
    Then the job isn't run again

  @DOWNLOAD-002-S06
  Scenario: A missing reference repository is ignored
    Given reference names "/srv/mirrors/none.git", which doesn't exist
    When the user runs "jolt build ryml_src"
    Then the checkout succeeds by fetching from the url

  @DOWNLOAD-002-S07
  Scenario: A sparse checkout holds only the listed directories
    Given the task "ryml_src" also sets sparse = ["src", "ext"]
    When the user runs "jolt build ryml_src"
    Then git.dir holds only "src", "ext" and their contents

  @DOWNLOAD-002-S08
  Scenario: A submodule URL that isn't https fails the job
    Given ".gitmodules" gives "ext/c4core" the URL "git@git.example:c4core.git"
    When the user runs "jolt build ryml_src"
    Then the job fails with an error naming the job and the submodule "ext/c4core"

  @DOWNLOAD-002-S09
  Scenario: A later rule of the same task builds the checkout
    Given the task "ryml" has src = use rule.git with the url and rev above and submodules = true
    And then use rule.cmake { srcdir = src.dir }
    When the user runs "jolt build ryml"
    Then the git job runs first, and the cmake job configures the project from the checkout

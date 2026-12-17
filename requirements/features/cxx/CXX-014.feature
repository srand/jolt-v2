@CXX-014
Feature: Embed files in a C or C++ program as byte arrays with rule.cxx.embed
  As a C/C++ developer
  I want data files compiled into my library or program from one use line
  So that C and C++ code reads them through a generated header on every toolchain

  Background:
    Given the configuration "linux-amd64-gcc" names gcc 16
    And "app/jolt.build" contains:
      """
      task app {
        use rule.cxx.embed { files = ["assets/logo.png", "certs/ca.pem"]  prefix = "res_" }
        cxx.sources = ["main.cpp"]
        use rule.cxx.executable
      }
      """
    And "app/main.cpp" includes "embed.h" and prints res_assets_logo_png_size and the first byte of res_certs_ca_pem

  @CXX-014-S01
  Scenario: The embedded files are compiled into the executable
    When the user runs "jolt build app"
    Then one cxx.embed job writes "embed.h" and "embed.c", the executable compiles "main.cpp" and "embed.c", and running it prints the size of "assets/logo.png" and the first byte of "certs/ca.pem"

  @CXX-014-S02
  Scenario: gcc 16 reads the data with #embed
    When the user runs "jolt build app"
    Then "embed.c" defines res_assets_logo_png with #embed of "assets/logo.png"

  @CXX-014-S03
  Scenario: msvc gets a byte array
    Given the configuration "windows-amd64-msvc" names an msvc toolchain
    When the user runs "jolt build app@windows-amd64-msvc"
    Then "embed.c" defines res_assets_logo_png as a literal byte array, and the program prints the same values

  @CXX-014-S04
  Scenario: The header is usable from C
    Given the task "app" sets cxx.sources = ["main.c"], and "app/main.c" includes "embed.h" and reads res_certs_ca_pem_size
    When the user runs "jolt build app"
    Then the C compile of "main.c" succeeds and the program prints the size of "certs/ca.pem"

  @CXX-014-S05
  Scenario: Editing an embedded file rebuilds only what reads it
    Given "jolt build app" succeeded
    When the user edits "app/certs/ca.pem" and runs "jolt build app"
    Then the cxx.embed job, the compile of "embed.c" and the link run again, and the cxx.embed_header job and the compile of "main.cpp" are found in the cache

  @CXX-014-S06
  Scenario: Two files with the same identifier are an error
    Given the use block of rule.cxx.embed sets files = ["a-b.txt", "a_b.txt"]
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming "app", "a-b.txt", "a_b.txt" and the identifier res_a_b_txt

  @CXX-014-S07
  Scenario: A missing file is an error
    Given "app/certs/ca.pem" doesn't exist
    When the user runs "jolt build app"
    Then the build fails with an evaluation error naming "app" and "certs/ca.pem"

  @CXX-014-S08
  Scenario: A file a job of the task produces is embedded
    Given the task "app" runs t = use rule.tree before rule.cxx.embed, and the embed's files = [t.dir / "index.html"]
    When the user runs "jolt build app"
    Then the cxx.embed job waits for the tree job, and the program holds the bytes of "index.html" as res_index_html

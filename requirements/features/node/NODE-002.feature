@NODE-002
Feature: Run a package.json script as a job with rule.npm.run, and publish the files it writes
  As a developer of a Node.js package
  I want its build script run as a cached job
  So that its bundle is built once and other tasks can use it

  Background:
    Given the configuration "linux-amd64" names the toolchain node
    And "web/package.json" has the script "build", which writes "dist/app.js" from "src/main.js"
    And "web/jolt.build" has:
      """
      task web {
        use rule.npm.run {
          script  = "build"
          outputs = ["dist/"]
        }
      }
      """

  @NODE-002-S01
  Scenario: The script runs and its outputs are published
    When the user runs "jolt build web"
    Then an npm.run job runs npm run build without network
    And ".jolt/out/linux-amd64/web/files/dist/app.js" exists

  @NODE-002-S02
  Scenario: An unchanged package is found in the cache
    Given "jolt build web" succeeded
    When the user runs "jolt build web" again
    Then the npm.run job is a cache hit

  @NODE-002-S03
  Scenario: A changed source runs the script again
    Given "jolt build web" succeeded
    When the user changes "web/src/main.js" and runs "jolt build web"
    Then the npm.run job runs, and the npm.install job is a cache hit

  @NODE-002-S04
  Scenario: A failing script fails the job with its output
    Given the script "build" exits with status 2 after printing "syntax error in src/main.js"
    When the user runs "jolt build web"
    Then the build fails, and the npm.run job's line is followed by "syntax error in src/main.js"

  @NODE-002-S05
  Scenario: A missing output fails the job
    Given the script "build" writes nothing into "dist/"
    When the user runs "jolt build web"
    Then the npm.run job fails naming the missing output "dist/"

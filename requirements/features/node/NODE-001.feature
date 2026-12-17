@NODE-001
Feature: Name a node toolchain in configurations, and install a package's npm dependencies from its package-lock.json, fetched by Jolt and checked against their integrity hashes
  As a developer of a Node.js package
  I want its dependencies fetched by their lock file's hashes and installed in a cached job
  So that builds of it are reproducible and no build job needs the network

  Background:
    Given the configuration "linux-amd64" names the toolchain node
    And "web/package.json" depends on "left-pad" 1.3.0, and "web/package-lock.json" (lockfileVersion 3) pins it with its sha512 integrity
    And "web/jolt.build" has a task "web" that uses rule.npm.run with npm.script = "build"

  @NODE-001-S01
  Scenario: The dependencies are fetched by Jolt and installed without network
    When the user runs "jolt build web"
    Then an npm.packages job fetches "left-pad-1.3.0.tgz" from the registry and checks its integrity
    And an npm.install job runs npm ci --offline --ignore-scripts without network, and the build job finds "left-pad" in node_modules

  @NODE-001-S02
  Scenario: An unchanged lock file is found in the cache
    Given "jolt build web" succeeded
    When the user changes a source file of "web" and runs "jolt build web"
    Then the npm.packages and npm.install jobs are cache hits

  @NODE-001-S03
  Scenario: A tampered tarball fails the fetch
    Given the registry serves "left-pad-1.3.0.tgz" with content whose sha512 differs from the lock file's
    When the user runs "jolt build web"
    Then the npm.packages job fails with an error naming "left-pad", "1.3.0" and both hashes, and nothing is published

  @NODE-001-S04
  Scenario: The registry comes from npm_config_registry
    Given npm_config_registry is "https://npm.example.com/" in the client's environment
    When the user runs "jolt build web"
    Then "left-pad-1.3.0.tgz" is fetched from "https://npm.example.com/left-pad/-/left-pad-1.3.0.tgz"

  @NODE-001-S05
  Scenario: A registry without https is refused
    Given npm_config_registry is "http://npm.example.com/"
    When the user runs "jolt build web"
    Then the npm.packages job fails naming npm_config_registry and its value, and fetches nothing

  @NODE-001-S06
  Scenario: Only package-lock.json is supported
    Given "web" has a yarn.lock and no package-lock.json
    When the user runs "jolt build web"
    Then the npm.packages job fails saying that only package-lock.json is supported

  @NODE-001-S07
  Scenario: Install scripts run only when turned on
    Given a dependency of "web" has a postinstall script that writes "built.txt" into its package directory
    When the user runs "jolt build web" with npm.install_scripts = true in the task
    Then the npm.install job runs the script without network, and node_modules holds "built.txt"
    And without npm.install_scripts the script doesn't run

  @NODE-001-S08
  Scenario: A configuration without a node toolchain is an error
    Given the configuration "linux-amd64" names no node toolchain
    When the user runs "jolt build web"
    Then the build fails with an evaluation error naming "web", rule.npm.run and "linux-amd64"

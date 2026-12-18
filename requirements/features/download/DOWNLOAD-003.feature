@DOWNLOAD-003
Feature: Authenticate the downloads Jolt performs with credentials that each machine's configuration maps to hosts
  As a team with private registries and repositories
  I want each machine's configuration to hold the credentials for their hosts
  So that recipes stay unchanged and no secret reaches a fingerprint, an artifact or a log

  Background:
    Given client.conf holds:
      """
      credentials {
        "npm.example.com" {
          kind = "bearer"
          secret = "npm_token"
        }
        "git.example.com" {
          kind = "basic"
          secret = "git_token"
          username = "ci"
        }
      }
      """
    And JOLT_SECRET_NPM_TOKEN is "s3cr3t-npm" and JOLT_SECRET_GIT_TOKEN is "s3cr3t-git" in the client's environment

  @DOWNLOAD-003-S01
  Scenario: A private npm registry is reached with a bearer token
    Given npm_config_registry is "https://npm.example.com/" and "web/package-lock.json" pins a package served only to that token
    When the user runs "jolt build web"
    Then the npm.packages job sends "Authorization: Bearer s3cr3t-npm" to npm.example.com and succeeds

  @DOWNLOAD-003-S02
  Scenario: A private git repository is checked out over https
    Given a task uses rule.git with git.url = "https://git.example.com/team/lib.git"
    When the user runs "jolt build lib_src"
    Then git authenticates to git.example.com as "ci" with the token, and the checkout succeeds
    And the token appears on no command line of the machine and in no file other users can read

  @DOWNLOAD-003-S03
  Scenario: A git repository is checked out over ssh with a pinned host key
    Given client.conf has an entry "git.example.com" with kind = "ssh", secret = "deploy_key" and host_key = "ssh-ed25519 AAAAC3Nz..." in place of the basic entry
    And a task uses rule.git with git.url = "git@git.example.com:team/lib.git"
    When the user runs "jolt build lib_src"
    Then git uses only the deploy key and the pinned host key, and the checkout succeeds

  @DOWNLOAD-003-S04
  Scenario: A host presenting another key is refused
    Given the ssh entry of S03, and git.example.com presents a different host key
    When the user runs "jolt build lib_src"
    Then the git job fails naming git.example.com and both keys' SHA256 fingerprints

  @DOWNLOAD-003-S05
  Scenario: A redirect to another host doesn't carry the credential
    Given rule.http.get fetches "https://npm.example.com/files/a.tgz", which redirects to "https://cdn.example.net/a.tgz"
    When the user runs "jolt build files"
    Then the request to cdn.example.net carries no Authorization header

  @DOWNLOAD-003-S06
  Scenario: A refused request says how to fix it
    Given client.conf has no entry for "files.example.com", which answers 401
    When the user runs "jolt build files" for a download from files.example.com
    Then the job fails naming files.example.com and 401, and saying to add an entry for the host to the credentials block of client.conf or worker.conf

  @DOWNLOAD-003-S07
  Scenario: A missing secret names where it was looked for
    Given JOLT_SECRET_NPM_TOKEN is unset and the secrets directory has no file npm_token
    When the user runs "jolt build web"
    Then the npm.packages job fails naming npm.example.com, npm_token and where it was looked for

  @DOWNLOAD-003-S08
  Scenario: Credentials stay out of fingerprints, output and the cache's view
    When the user runs "jolt build web" and then "jolt inspect web -v"
    Then "s3cr3t-npm" appears nowhere in the output, .jolt/log or the inspect output
    And the same build with another token value is a cache hit

  @DOWNLOAD-003-S09
  Scenario: A worker without the credential isn't given the job
    Given a cluster with two workers, of which only "w2" has npm.example.com's credential
    When the user runs "jolt build --remote web"
    Then the npm.packages job runs on "w2"

  @DOWNLOAD-003-S10
  Scenario: Credentials in a recipe are refused
    Given line 4 of "lib/jolt.build" sets git.url = "https://ci:hunter2@git.example.com/team/lib.git"
    When the user runs "jolt build lib_src"
    Then the build fails with an evaluation error naming "lib_src", "lib/jolt.build" line 4 and git.example.com, and not "hunter2"

  @DOWNLOAD-003-S11
  Scenario: A malformed credentials block stops the build before it starts
    Given client.conf's entry for "npm.example.com" has kind = "password"
    When the user runs "jolt build web"
    Then jolt build exits with code 2 naming client.conf, the line and the entry

  @DOWNLOAD-003-S12
  Scenario: A crate from a private registry is fetched with its token
    Given client.conf has an entry "crates.example.com" with kind = "token" and secret = "cargo_token", and Cargo.lock has a crate from "sparse+https://crates.example.com/index/"
    When the user runs "jolt build app"
    Then the rust.crates job reads the registry's config.json, fetches the crate with "Authorization: <token>" and checks it against Cargo.lock's checksum

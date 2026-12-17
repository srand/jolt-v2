@PUBLISH-001
Feature: Upload a build's files with rule.http.put and publish a GitHub release with rule.github.release
  As a release engineer or CI pipeline
  I want what a build produced uploaded to a file server or a GitHub release by the same recipe
  So that publishing is never skipped by a cache hit and its secret never leaks

  Background:
    Given the task "app.pkg" exports the archives "app-1.0.tar.gz" and "app-1.0.zip" in its artifact dist
    And the client has the secret "files_token" with the value "s3cr3t-files" and the secret "github_token" with the value "ghp_example"
    And "release/jolt.build" contains:
      """
      task release.upload {
        requires = [app.pkg]
        use rule.http.put {
          files  = app.pkg.dist.files
          url    = "https://files.example/app/1.0/"
          secret = "files_token"
        }
      }
      task release.github {
        requires = [app.pkg]
        use rule.github.release {
          repo   = "acme/app"
          tag    = "v1.0"
          draft  = true
          assets = app.pkg.dist.files
        }
      }
      """

  @PUBLISH-001-S01
  Scenario: Each file is uploaded to the directory URL
    When the user runs "jolt build release.upload"
    Then two http.put jobs send PUT requests to "https://files.example/app/1.0/app-1.0.tar.gz" and "https://files.example/app/1.0/app-1.0.zip" with "Authorization: Bearer s3cr3t-files"
    And each job's line names its URL and the status 201

  @PUBLISH-001-S02
  Scenario: An upload runs in every build, never from the cache
    Given "jolt build release.upload" succeeded
    When the user runs "jolt build release.upload" again
    Then the jobs of "app.pkg" are found in the cache, and both http.put jobs send their requests again

  @PUBLISH-001-S03
  Scenario: The secret is never shown
    Given the server answers 403 with a body that repeats the Authorization header
    When the user runs "jolt build -vv release.upload"
    Then the error names the URL, the status 403 and the secret "files_token", the body is shown with "****" in place of the value
    And neither the output, the logs, jolt inspect nor the cache contain "s3cr3t-files"

  @PUBLISH-001-S04
  Scenario: An unexpected status fails the upload
    Given the server answers 409 to "https://files.example/app/1.0/app-1.0.zip"
    When the user runs "jolt build release.upload"
    Then the http.put job "app-1.0.zip" fails with an error naming "https://files.example/app/1.0/app-1.0.zip" and the status 409

  @PUBLISH-001-S05
  Scenario: Server errors are retried
    Given the server answers 503 to every request
    When the user runs "jolt build release.upload"
    Then each http.put job sends its request 4 times, waiting 1, 4 and 10 s, and fails with an error naming its URL, 4 attempts and the status 503

  @PUBLISH-001-S06
  Scenario: A machine without the secret doesn't start the build
    Given the client has no secret "files_token"
    When the user runs "jolt build release.upload"
    Then the build fails before any job runs, with an error naming the secret "files_token" and where it was looked for

  @PUBLISH-001-S07
  Scenario: A URL that isn't a directory for several files is an evaluation error
    Given the use block of "release.upload" sets url = "https://files.example/app/1.0/app.tar.gz"
    When the user runs "jolt build release.upload"
    Then the build fails with an evaluation error naming "release.upload", the param url and saying it must end with / for more than one file

  @PUBLISH-001-S08
  Scenario: A missing release is created and its assets uploaded
    Given the repository "acme/app" has no release with the tag "v1.0"
    When the user runs "jolt build release.github"
    Then one github.release job creates a draft release "v1.0" and uploads the assets "app-1.0.tar.gz" and "app-1.0.zip"
    And its line names the release's html_url, 2 assets uploaded, 0 replaced and 0 kept

  @PUBLISH-001-S09
  Scenario: Repeating a successful release keeps identical assets
    Given "jolt build release.github" succeeded
    When the user runs "jolt build release.github" again
    Then the github.release job finds the draft release "v1.0", uploads nothing, and its line names 0 assets uploaded and 2 kept

  @PUBLISH-001-S10
  Scenario: A different asset of the same name fails without replace
    Given the release "v1.0" has an asset "app-1.0.zip" whose digest differs from the built file's
    When the user runs "jolt build release.github"
    Then the github.release job fails with an error naming "app-1.0.zip", the release "v1.0" of "acme/app" and saying to set replace = true

  @PUBLISH-001-S11
  Scenario: replace = true replaces a different asset
    Given the release "v1.0" has an asset "app-1.0.zip" whose digest differs from the built file's
    And the use block of "release.github" sets replace = true
    When the user runs "jolt build release.github"
    Then the github.release job deletes the asset "app-1.0.zip", uploads the built one, and its line names 1 asset replaced and 1 uploaded

  @PUBLISH-001-S12
  Scenario: A repository the token can't read fails with a hint
    Given the API answers 404 for the repository "acme/app"
    When the user runs "jolt build release.github"
    Then the github.release job fails with an error naming "acme/app", "v1.0", the status 404 and saying the repository doesn't exist or the token may not read it

  @PUBLISH-001-S13
  Scenario: A repo that isn't owner/name is an evaluation error
    Given the use block of "release.github" sets repo = "app"
    When the user runs "jolt build release.github"
    Then the build fails with an evaluation error naming "release.github", the param repo, the value "app" and its location

@SANDBOX-007
Feature: Give a rule's jobs a named secret with use caps.secret.<name>
  As a release engineer
  I want jobs to get signing keys and tokens without them leaking
  So that signing and publishing run inside the build safely

  Background:
    Given "rules/sign.rules" has rule sign.binary with use caps.secret.signing_key, whose job signs a binary with the key in $JOLT_SECRET_SIGNING_KEY
    And the client's environment has JOLT_SECRET_SIGNING_KEY set to "s3cr3t-key"

  @SANDBOX-007-S01
  Scenario: A job gets its secret as an environment variable and a file
    Given the task "app.signed" uses rule.sign.binary
    When the user runs "jolt build app.signed"
    Then the job's environment has JOLT_SECRET_SIGNING_KEY and its temp directory has secrets/signing_key, both holding "s3cr3t-key"

  @SANDBOX-007-S02
  Scenario: The secret's value is redacted from output and logs
    Given the job prints its environment
    When the user runs "jolt build -vv app.signed"
    Then the output and the log show "****" where the value would be, and "s3cr3t-key" appears in neither, nor in any fingerprint or inspect output

  @SANDBOX-007-S03
  Scenario: A missing secret fails the build before it starts
    Given neither JOLT_SECRET_SIGNING_KEY nor a secrets file provides signing_key
    When the user runs "jolt build app.signed"
    Then the build fails before any job runs, with an error naming signing_key and where it was looked for

  @SANDBOX-007-S04
  Scenario: Changing the secret's value doesn't change the fingerprint
    Given "jolt build app.signed" succeeded
    When JOLT_SECRET_SIGNING_KEY is changed and the user runs "jolt build app.signed"
    Then the job is found in the cache

  @SANDBOX-007-S05
  Scenario: A remote build places the job on a worker that has the secret
    Given worker "w1" has signing_key in its secrets directory and worker "w2" doesn't
    When the user runs "jolt build --remote app.signed"
    Then the job of rule.sign.binary is assigned to "w1", and the secret's value never reaches the scheduler or the client

  @SANDBOX-007-S06
  Scenario: On Windows, a secret file that the Users group can read is refused
    Given a client on Windows whose machine file sets secrets_dir to "C:\jolt\secrets", and the file "C:\jolt\secrets\deploy_key" whose ACL grants BUILTIN\Users read access
    And a task "pub" whose rule uses caps.secret.deploy_key
    When the user runs "jolt build pub"
    Then the build fails before it starts, with an error naming "C:\jolt\secrets\deploy_key" and "BUILTIN\Users" and saying to remove that entry with icacls

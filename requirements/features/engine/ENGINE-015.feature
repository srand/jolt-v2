@ENGINE-015
Feature: Email a report of each build when jolt build ends, configured in client.conf
  As a team whose CI machine runs jolt build
  I want an email with the result of each build, its failed jobs and tests and its coverage
  So that we learn what broke without opening the CI system's log

  Background:
    Given the CI agent, whose host name is "ci-agent-1", has a client.conf that contains:
      """
      email {
        server = "smtps://mail.example.com"
        from   = "ci@example.com"
        to     = ["team@example.com"]
      }
      """
    And the workspace defines the tasks "app", "unittests" (rule.googletest.run) and "coverage" (rule.coverage.report)

  @ENGINE-015-S01
  Scenario: A failed build is reported with the failed job and its output
    Given the compile of "app/parser.cpp" fails with 250 lines of compiler output
    When the CI agent runs "jolt build app"
    Then jolt build exits with code 1
    And "team@example.com" receives one message from "ci@example.com" over TLS to port 465, with the Subject "Jolt build failed: app on ci-agent-1"
    And its body names the failed cxx.compile job of "app", the build's error for it, the last 100 lines of its output, and says 150 lines were left out
    And it gives the job counts, the mode local and the duration, as plain text and as HTML

  @ENGINE-015-S02
  Scenario: A successful build is reported by default
    When the CI agent runs "jolt build app" and it succeeds
    Then "team@example.com" receives a message with the Subject "Jolt build succeeded: app on ci-agent-1"

  @ENGINE-015-S03
  Scenario: With when = "failure", a successful build sends nothing
    Given the email block also has when = "failure"
    When the CI agent runs "jolt build app" and it succeeds
    Then no message is sent

  @ENGINE-015-S04
  Scenario: An interrupted build is reported as interrupted
    Given the email block also has when = "failure"
    When the CI agent interrupts "jolt build app" while a job runs
    Then jolt build exits with code 130
    And "team@example.com" receives a message with the Subject "Jolt build interrupted: app on ci-agent-1"

  @ENGINE-015-S05
  Scenario: jolt build has no option that sets recipients
    When the CI agent runs "jolt build --email-to dev@example.com app"
    Then jolt build exits with code 2 before the build starts, with the usage error for an unknown option naming --email-to
  @ENGINE-015-S06
  Scenario: --no-email sends no report
    When the CI agent runs "jolt build --no-email app"
    Then no message is sent

  @ENGINE-015-S07
  Scenario: A mail server and no recipient stops the build before it starts
    Given client.conf's email block has server and from but no to, cc or bcc
    And jolt.workspace has no email block
    When the CI agent runs "jolt build app"
    Then jolt build exits with code 2 with an error naming client.conf's email block and jolt.workspace and saying neither gives a recipient, and no build starts
  @ENGINE-015-S08
  Scenario: Failed tests are listed from the JUnit reports
    Given the tests "Parser.Nested" and "Lexer.Numbers" of "unittests" fail
    When the CI agent runs "jolt build unittests"
    Then the report names "unittests" with the failed tests "Parser.Nested" and "Lexer.Numbers"

  @ENGINE-015-S09
  Scenario: Coverage totals are reported
    Given "coverage" measures 812 of 1000 lines, 90 of 100 functions and 300 of 500 branches
    When the CI agent runs "jolt build coverage@linux-amd64-gcc-cov"
    Then the report gives, for "coverage", lines 812/1000 (81.2 %), functions 90/100 (90.0 %) and branches 300/500 (60.0 %)

  @ENGINE-015-S10
  Scenario: A report that can't be sent is a warning, and the exit code is the build's
    Given "mail.example.com" can't be reached
    When the CI agent runs "jolt build app" and it succeeds
    Then jolt build prints a warning naming "smtps://mail.example.com" and the error
    And it exits with code 0

  @ENGINE-015-S11
  Scenario: Plain SMTP to a remote host must upgrade with STARTTLS
    Given server is "smtp://mail.example.com" and that server offers no STARTTLS
    When the CI agent runs "jolt build app"
    Then no message is sent, and jolt build prints a warning naming "smtp://mail.example.com" and STARTTLS

  @ENGINE-015-S12
  Scenario: A local relay may be reached without TLS
    Given server is "smtp://127.0.0.1:25" and the relay there offers no STARTTLS
    When the CI agent runs "jolt build app"
    Then the relay receives the report over plain SMTP

  @ENGINE-015-S13
  Scenario: Authentication takes the password from JOLT_SMTP_PASSWORD only
    Given the email block also has username = "ci"
    And JOLT_SMTP_PASSWORD is not set
    When the CI agent runs "jolt build app"
    Then no message is sent, and jolt build prints a warning naming JOLT_SMTP_PASSWORD
    And with JOLT_SMTP_PASSWORD set, the next build authenticates with AUTH PLAIN over TLS, and the password appears in no output, log or report

  @ENGINE-015-S14
  Scenario: An invalid email setting stops the build before it starts
    Given line 5 of client.conf is 'when = "sometimes"' in the email block
    When the CI agent runs "jolt build app"
    Then jolt build exits with code 2 with an error naming client.conf, line 5 and "sometimes", no build starts and no message is sent

  @ENGINE-015-S15
  Scenario: A command that isn't a build sends nothing
    When the CI agent runs "jolt generate compdb app"
    Then no message is sent

  @ENGINE-015-S16
  Scenario: Secrets stay masked in the report
    Given a job of "app" that uses the secret "deploy_key" prints its value and fails
    When the CI agent runs "jolt build app"
    Then the report gives that job's output with the value shown as "****"

  @ENGINE-015-S17
  Scenario: Bcc recipients get the report without appearing in it
    Given the email block also has bcc = ["audit@example.com"]
    When the CI agent runs "jolt build app"
    Then "team@example.com" and "audit@example.com" receive the report
    And its To header is "team@example.com", and "audit@example.com" appears in no header of the message

  @ENGINE-015-S18
  Scenario: Bcc alone is enough
    Given client.conf's email block has bcc = ["audit@example.com"] and no to or cc
    And jolt.workspace has no email block
    When the CI agent runs "jolt build app"
    Then "audit@example.com" receives the report, whose To header is "undisclosed-recipients:;"
  @ENGINE-015-S19
  Scenario: Cc recipients get the report and are named in its Cc header
    Given the email block also has cc = ["lead@example.com"]
    When the CI agent runs "jolt build app"
    Then "team@example.com" and "lead@example.com" receive the report
    And its To header is "team@example.com" and its Cc header "lead@example.com"
  @ENGINE-015-S20
  Scenario: jolt.workspace gives the recipients, client.conf the server
    Given the workspace block of jolt.workspace has email { to = ["dev-team@example.com"] cc = ["lead@example.com"] }
    And client.conf's email block has server and from but no to, cc or bcc
    When the CI agent runs "jolt build app"
    Then "dev-team@example.com" and "lead@example.com" receive the report

  @ENGINE-015-S21
  Scenario: A developer's machine without a mail server sends nothing
    Given the workspace block of jolt.workspace has email { to = ["dev-team@example.com"] }
    And the developer's client.conf has no email block
    When the developer runs "jolt build app"
    Then no message is sent and no warning is printed

  @ENGINE-015-S22
  Scenario: client.conf replaces a list of jolt.workspace, list by list
    Given the workspace block of jolt.workspace has email { to = ["dev-team@example.com"] cc = ["lead@example.com"] }
    And client.conf's email block has to = ["ci-team@example.com"]
    When the CI agent runs "jolt build -v app"
    Then "ci-team@example.com" and "lead@example.com" receive the report, and "dev-team@example.com" doesn't
    And jolt build -v names client.conf for to and jolt.workspace for cc

  @ENGINE-015-S23
  Scenario: A server in jolt.workspace is an error, and an included workspace's recipients are ignored
    Given line 4 of jolt.workspace sets server = "smtps://mail.example.com" in the email block
    When the CI agent runs "jolt build app"
    Then jolt build exits with code 2 with an error naming jolt.workspace, line 4 and server, and no build starts
    And without that line, the recipients in the email block of the included workspace "third_party/go++" receive nothing

  @ENGINE-015-S24
  Scenario: --email-when replaces when for one build
    Given the email block also has when = "always"
    When the CI agent runs "jolt build --email-when=failure app" and it succeeds
    Then no message is sent
    And when the CI agent runs "jolt build -v --email-when=failure app" and it fails, the report is sent and jolt build -v names --email-when for when

  @ENGINE-015-S25
  Scenario: --email-when needs a mail server and a valid value
    Given client.conf has no email block
    When the user runs "jolt build --email-when=failure app"
    Then jolt build exits with code 2 before the build starts, with an error naming --email-when and saying it needs the email block of client.conf
    And "jolt build --email-when=sometimes app" with the email block exits with code 2 naming --email-when and "sometimes" and listing always, failure and never

  @ENGINE-015-S26
  Scenario: when = "never" in jolt.workspace turns reports off
    Given the workspace block of jolt.workspace has email { to = ["dev-team@example.com"] when = "never" }
    And client.conf's email block has server and from but no when
    When the CI agent runs "jolt build app" and it fails
    Then no message is sent and no warning is printed

  @ENGINE-015-S27
  Scenario: client.conf's when replaces jolt.workspace's never
    Given the workspace block of jolt.workspace has email { to = ["dev-team@example.com"] when = "never" }
    And client.conf's email block also has when = "failure"
    When the CI agent runs "jolt build app" and it fails
    Then "dev-team@example.com" receives the report

@DIST-008
Feature: Set up a cluster with jolt cluster init and add machines to it with jolt cluster join
  As a team lead who wants a build cluster
  I want one command that starts the scheduler and shared cache, and one join string per role
  So that I add developer machines, CI runners and workers without handling certificates and tokens by hand

  Background:
    Given a Linux machine "build1" whose one non-loopback address is 10.0.0.5

  @DIST-008-S01
  Scenario: init creates the cluster, prints four join strings and serves
    When the operator runs "jolt cluster init --dir /srv/jolt" on "build1"
    Then /srv/jolt has mode 0700 and holds a CA certificate, a server certificate for 10.0.0.5 and "build1", scheduler.conf and cache.conf
    And the output has one join string starting with "jolt_join_" for each of the roles developer, ci, worker and inspect
    And the output says a machine joins with "jolt cluster join", which reads the join string from standard input
    And a line says the cluster is ready at 10.0.0.5 with ports 9091 and 9090

  @DIST-008-S02
  Scenario: init refuses a directory that already holds a cluster
    Given "jolt cluster init --dir /srv/jolt" ran on "build1" before
    When the operator runs "jolt cluster init --dir /srv/jolt" on "build1"
    Then it exits with a non-zero code and an error naming /srv/jolt and "jolt cluster serve"
    And no file in /srv/jolt has changed

  @DIST-008-S03
  Scenario: init on a machine with two addresses needs --advertise-addr
    Given "build1" also has the address 192.168.1.20
    When the operator runs "jolt cluster init --dir /srv/jolt" on "build1"
    Then it exits with code 2 and an error listing 10.0.0.5 and 192.168.1.20 and naming "--advertise-addr"
    And /srv/jolt doesn't exist

  @DIST-008-S04
  Scenario: init runs only on Linux
    When the operator runs "jolt cluster init" on a macOS machine
    Then it exits with code 2 and an error saying the cluster's servers run only on Linux

  @DIST-008-S05
  Scenario: A developer machine joins and builds on the cluster
    Given the cluster of "build1" is served from /srv/jolt
    And the developer machine "laptop" has no token file and no client.conf
    When the developer pipes the developer join string into "jolt cluster join" on "laptop"
    Then "laptop" has a token file readable only by the developer, ca.pem and a client.conf naming the scheduler https://10.0.0.5:9091 and the shared cache https://10.0.0.5:9090
    And the output names those files and contains neither the token nor the join string
    And "jolt build -r app" on "laptop" runs its jobs on the cluster

  @DIST-008-S06
  Scenario: A worker joins and registers
    Given the cluster of "build1" is served from /srv/jolt
    And the Linux machine "w1" can set up the sandbox and has no worker.conf
    When the operator pipes the worker join string into "jolt cluster join" on "w1"
    Then /etc/jolt/worker.conf on "w1" names the scheduler https://10.0.0.5:9091, the shared cache https://10.0.0.5:9090, ca.pem and the token file token
    And the scheduler logs that the worker "w1" registered

  @DIST-008-S07
  Scenario: A join string given as an argument is refused and not repeated
    When the developer runs "jolt cluster join jolt_join_AbC123" on "laptop"
    Then it exits with code 2 and a usage error saying the join string is read from standard input
    And the error doesn't contain "jolt_join_AbC123"
    And no file is written

  @DIST-008-S08
  Scenario: A malformed join string is refused before anything is contacted
    When the developer pipes "jolt_join_not-base64!" into "jolt cluster join" on "laptop"
    Then it exits with code 2 and an error saying the join string isn't well-formed
    And no connection is made and no file is written

  @DIST-008-S09
  Scenario: A server whose CA doesn't match the join string is refused
    Given a server at 10.0.0.5:9091 presents a certificate from another CA
    When the developer pipes the developer join string into "jolt cluster join" on "laptop"
    Then it exits with a non-zero code and an error naming https://10.0.0.5:9091 and saying its CA doesn't match the join string
    And the join secret isn't sent and no file is written

  @DIST-008-S10
  Scenario: A rotated join string is refused
    Given the operator ran "jolt cluster join-string worker --rotate --dir /srv/jolt" after the old worker join string was printed
    When the operator pipes the old worker join string into "jolt cluster join" on "w2"
    Then it exits with a non-zero code and an error saying the join string is no longer valid
    And no file is written on "w2"

  @DIST-008-S11
  Scenario: Rotation leaves machines that already joined working
    Given "w1" joined with the worker join string
    When the operator runs "jolt cluster join-string worker --rotate --dir /srv/jolt"
    Then a new worker join string is printed
    And the worker on "w1" stays registered and keeps running jobs

  @DIST-008-S12
  Scenario: Joining doesn't replace an existing configuration without --force
    Given "laptop" has a token file
    When the developer pipes the developer join string into "jolt cluster join" on "laptop"
    Then it exits with a non-zero code before connecting, with an error naming the token file and "--force"
    And the token file is unchanged

  @DIST-008-S13
  Scenario: A machine that can't run the sandbox isn't enrolled as a worker
    Given the Linux machine "w3" can't create user namespaces
    When the operator pipes the worker join string into "jolt cluster join" on "w3"
    Then it exits with a non-zero code and an error naming the missing facility and how to enable it
    And "jolt cluster tokens --dir /srv/jolt" lists no token for "w3"

  @DIST-008-S14
  Scenario: Revoking one machine's token cuts off only that machine
    Given "laptop" and "desktop" joined with the developer join string
    And "jolt cluster tokens --dir /srv/jolt" lists the token t-4 for "laptop"
    When the operator runs "jolt cluster revoke t-4 --dir /srv/jolt"
    Then "jolt build -r app" on "laptop" is refused by the scheduler as unauthenticated
    And "laptop" treats the shared cache as unreachable, saying its token was refused
    And "jolt build -r app" on "desktop" runs its jobs on the cluster

  @DIST-008-S15
  Scenario: A scheduler not set up with jolt cluster init offers no enrollment
    Given the scheduler at 10.0.0.5:9091 was started with "jolt scheduler" using a certificate from the join string's CA
    When the developer pipes a developer join string into "jolt cluster join" on "laptop"
    Then it exits with a non-zero code and an error saying the scheduler wasn't set up with "jolt cluster init"

  @DIST-008-S16
  Scenario: A restarted cluster keeps its tokens and join strings
    Given "laptop" joined the cluster served from /srv/jolt
    And the operator stopped "jolt cluster serve" with SIGTERM, and it exited with code 0
    When the operator runs "jolt cluster serve --dir /srv/jolt"
    Then "jolt build -r app" on "laptop" runs its jobs on the cluster
    And "jolt cluster join-string developer --dir /srv/jolt" prints the same join string as before

  @DIST-008-S17
  Scenario: The server certificate is renewed before it expires
    Given the server certificate in /srv/jolt has 29 days of validity left
    When "jolt cluster serve --dir /srv/jolt" runs
    Then the scheduler and shared cache serve new connections with a certificate valid for 1 year from the same CA
    And the log has a certificate reload line for each server
    And "laptop" keeps building on the cluster without joining again

  @DIST-008-S18
  Scenario: Join strings never appear in the servers' logs
    Given "w1" joined with the worker join string and "w2" tried the old one after a rotation
    When the operator reads the log of "jolt cluster serve"
    Then no line contains a join string, a join secret or a token

  @DIST-008-S19
  Scenario: serve refuses a directory without a cluster
    When the operator runs "jolt cluster serve --dir /srv/empty"
    Then it exits with a non-zero code and an error naming /srv/empty and "jolt cluster init"

  @DIST-008-S20
  Scenario: jolt cluster ls lists the scheduler, the shared cache, the workers and the clients
    Given the cluster is served from /srv/jolt
    And the operator's machine "ops" joined with the inspect join string
    And the worker "w1" is registered and running 2 jobs
    And "laptop" has one build open on the scheduler
    When the operator runs "jolt cluster ls" on "ops"
    Then one line names the scheduler at 10.0.0.5:9091 as ready
    And one line names the shared cache at 10.0.0.5:9090 as ready, with its used size and size limit
    And one line names the worker "w1" with its token's id, OS, architecture, CPUs, 2 running jobs and connected
    And one line names the client "laptop" with its token's id, the role developer and 1 open build
    And the output contains no token and no join string

  @DIST-008-S21
  Scenario: init with a new advertise address re-issues the server certificate and keeps the cluster
    Given the cluster in /srv/jolt was set up with the advertise address 10.0.0.5 and "laptop" joined it
    And "build1" now has the one non-loopback address 10.0.0.9
    When the operator runs "jolt cluster init --dir /srv/jolt --advertise-addr 10.0.0.9" on "build1"
    Then the server certificate is valid for 10.0.0.9 and "build1" and is signed by the same CA
    And the join strings printed name https://10.0.0.9:9091 and https://10.0.0.9:9090
    And "jolt cluster tokens --dir /srv/jolt" still lists the token of "laptop"
    And after "laptop" joins again with "--force", "jolt build -r app" on "laptop" runs its jobs on the cluster

  @DIST-008-S22
  Scenario: Enrollments and refused enrollments are logged without secrets
    Given the cluster is served from /srv/jolt
    When "w1" joins with the worker join string from 10.0.0.21 and "w2" tries an old worker join string from 10.0.0.22
    Then the log has a line naming a new token's id, the role worker, the machine "w1" and the peer 10.0.0.21
    And the log has a line naming a refused enrollment from 10.0.0.22 and saying its join secret isn't held
    And no log line contains a join string, a join secret or a token

  @DIST-008-S23
  Scenario: init with a new port changes the cluster's port and keeps the cluster
    Given the cluster in /srv/jolt was set up with the default ports and "laptop" joined it
    When the operator runs "jolt cluster init --dir /srv/jolt --cache-port 9190" on "build1"
    Then the shared cache listens on port 9190 and the scheduler still on 9091
    And the join strings printed name https://10.0.0.5:9091 and https://10.0.0.5:9190, with the same join secrets as before
    And the server certificate and "jolt cluster tokens --dir /srv/jolt" are unchanged

  @DIST-008-S24
  Scenario: An inspect token lists the cluster and does nothing else
    Given the cluster is served from /srv/jolt
    And "ops" joined with the inspect join string and "laptop" with the developer join string
    When the operator runs "jolt build -r app" on "ops"
    Then the scheduler refuses it as permission denied, naming the role inspect
    And "ops" can't read from or write to the shared cache
    When the developer runs "jolt cluster ls" on "laptop"
    Then it exits with a non-zero code and an error saying the role developer may not list the cluster

  @DIST-008-S25
  Scenario: A link-local address doesn't count as the advertise address
    Given "build1" also has the link-local address fe80::1
    When the operator runs "jolt cluster init --dir /srv/jolt" on "build1"
    Then the server certificate and the join strings name 10.0.0.5

  @DIST-008-S26
  Scenario: A regular user sets up a cluster without root
    Given the user "ada" isn't root, can't write /var/lib and has no XDG_STATE_HOME
    When "ada" runs "jolt cluster init" on "build1"
    Then ~/.local/state/jolt/cluster of "ada" has mode 0700 and holds the cluster, and the output names it
    And "jolt cluster serve" and "jolt cluster tokens" run by "ada" use that directory without "--dir"

  @DIST-008-S27
  Scenario: Root and a service account use the system's directory
    Given the user "jolt" isn't root and owns /var/lib/jolt
    When "jolt cluster init" runs on "build1" as root or as "jolt"
    Then the cluster is in /var/lib/jolt/cluster

  @DIST-008-S28
  Scenario: A regular user's worker joins without replacing their developer configuration
    Given the user "ada" isn't root, can't write /etc and joined "w1" with the developer join string
    When "ada" pipes the worker join string into "jolt cluster join" on "w1"
    Then ~/.config/jolt/worker of "ada" holds worker.conf, ca.pem and token
    And ~/.config/jolt/token, ca.pem and client.conf are unchanged
    And the worker registers with the scheduler

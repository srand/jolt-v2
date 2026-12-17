@DIST-009
Feature: Ship one container image of Jolt that runs the scheduler, the shared cache or a worker by its command
  As a cluster operator
  I want one Jolt image for the scheduler, the shared cache and workers
  So that a release has one image to pin, scan and mirror

  Background:
    Given Jolt's image built by its task in jolt.build, for linux/amd64

  @DIST-009-S01
  Scenario: The image holds only jolt and the trusted root certificates
    When the image's layers and configuration are read
    Then its files are /usr/bin/jolt with mode 0755, /etc/ssl/certs/ca-certificates.crt, and the directories /etc/jolt and /var/lib/jolt owned by 65532:65532
    And its entrypoint is ["/usr/bin/jolt"] with no command
    And its user is 65532:65532 and its exposed ports are 9090/tcp and 9091/tcp
    And it declares no volume and no health check
    And its label org.opencontainers.image.version is Jolt's version

  @DIST-009-S02
  Scenario: Building the image again from the same commit gives the same digest
    Given the image's digest from a first build
    When the image is built again from the same commit, with an empty local cache
    Then the image's digest is the same

  @DIST-009-S03
  Scenario: The container's arguments are jolt's arguments
    When a container of the image is started with the arguments "--help"
    Then it prints jolt's usage, which lists the commands scheduler, cache, worker and token
    And it exits with code 0, having run as user 65532

  @DIST-009-S04
  Scenario: A release pushes the image under its version only
    Given the release of Jolt 1.2.0 and credentials for the release's registry
    When the release task of jolt.build runs
    Then ghcr.io/srand/jolt:1.2.0 names the image index with the digest that jolt.build built for that commit
    And no other tag of ghcr.io/srand/jolt was written or moved

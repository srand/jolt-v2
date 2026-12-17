@PERL-001
Feature: A perl toolchain with pure-Perl modules pinned by their hashes
  As a recipe author whose builds run Perl, autoreconf and automake included
  I want each configuration to name one perl and one set of pinned modules
  So that every machine and worker runs the same Perl with the same modules, fetched without network in jobs

  Background:
    Given "rules/cpan.lock" contains:
      """
      E/ET/ETHER/Try-Tiny-0.31.tar.gz --hash=sha256:3300d31d8a4075b26d8f46ce864a1d913e0e8467ceeba6655d5d2b2e206c11be
      """
    And that hash is the sha256 of the archive the mirror serves at authors/id/E/ET/ETHER/Try-Tiny-0.31.tar.gz
    And "rules/toolchains.rules" defines toolchain perl538 : perl { version = "5.38"  modules = "cpan.lock" }
    And the configuration "linux-amd64" has os = "linux", arch = "amd64" and toolchain = ["gcc", "perl538"]
    And the perl on PATH is perl 5.38.2 for linux amd64
    And the test program serves a CPAN mirror over HTTPS that holds Try-Tiny 0.31, and CPAN_MIRROR names it
    And "gen/jolt.build" has the task "gen", whose rule's job runs ["${toolchain.perl}", "gen.pl"], and gen.pl uses Try::Tiny

  @PERL-001-S01
  Scenario: A job runs the configuration's perl with its modules
    When the user runs "jolt build gen@linux-amd64"
    Then one perl.fetch job fetches Try-Tiny-0.31.tar.gz, and no other file
    And one perl.lib job installs its modules into a library directory
    And the job of "gen" runs perl 5.38.2 with that directory on @INC and loads Try::Tiny

  @PERL-001-S02
  Scenario: The library is found in the cache while the interpreter and the modules file are unchanged
    Given "jolt build gen@linux-amd64" succeeded
    When the user edits gen.pl and runs "jolt build gen@linux-amd64"
    Then the perl.fetch and perl.lib jobs are found in the cache and nothing is fetched

  @PERL-001-S03
  Scenario: Two configurations with different modules build side by side
    Given "rules/cpan-old.lock" pins E/ET/ETHER/Try-Tiny-0.30.tar.gz with its hash
    And toolchain perl538old : perl { version = "5.38"  modules = "cpan-old.lock" } is named by the configuration "linux-amd64-old"
    When the user runs "jolt build gen@linux-amd64 gen@linux-amd64-old"
    Then two perl.lib jobs run, one per configuration
    And the job of "gen@linux-amd64" loads Try::Tiny 0.31 and that of "gen@linux-amd64-old" Try::Tiny 0.30, with different fingerprints

  @PERL-001-S04
  Scenario: The machine's vendor and site modules are not visible
    Given the machine's perl has the module YAML::Tiny installed in its vendorlib
    And gen.pl uses YAML::Tiny, which "rules/cpan.lock" doesn't list
    When the user runs "jolt build gen@linux-amd64"
    Then the job of "gen" fails with perl's error that it can't locate YAML/Tiny.pm in @INC
    And PERL5LIB set in the user's environment doesn't change that

  @PERL-001-S05
  Scenario: A change of the machine's perl changes the toolchain's identity
    Given "jolt build gen@linux-amd64" succeeded
    When the machine's perl is updated to 5.38.3 and the user runs "jolt build gen@linux-amd64"
    Then the perl.lib job and the job of "gen" run again, and the perl.fetch job is found in the cache

  @PERL-001-S06
  Scenario: An entry without a hash is an evaluation error
    Given "rules/cpan.lock" has the line "E/ET/ETHER/Try-Tiny-0.31.tar.gz" without a hash on line 2
    When the user runs "jolt build gen@linux-amd64"
    Then the command fails before any job runs, with an error naming "rules/cpan.lock", line 2 and the entry

  @PERL-001-S07
  Scenario: An archive whose hash differs fails the perl.fetch job
    Given the mirror serves other bytes at authors/id/E/ET/ETHER/Try-Tiny-0.31.tar.gz
    When the user runs "jolt build gen@linux-amd64"
    Then the perl.fetch job fails with an error naming Try-Tiny-0.31.tar.gz, the expected hash and the actual one
    And nothing is published for it

  @PERL-001-S08
  Scenario: A distribution with XS code fails the perl.lib job
    Given "rules/cpan.lock" also pins J/JS/JSTOWE/TermReadKey-2.38.tar.gz, which holds ReadKey.xs
    When the user runs "jolt build gen@linux-amd64"
    Then the perl.lib job fails with an error naming TermReadKey-2.38.tar.gz and saying that only pure-Perl distributions are installed

  @PERL-001-S09
  Scenario: A missing runtime prerequisite fails the perl.lib job
    Given "rules/cpan.lock" pins only H/HA/HAARG/Moo-2.005005.tar.gz, which requires Role::Tiny at runtime
    When the user runs "jolt build gen@linux-amd64"
    Then the perl.lib job fails with an error naming Moo, Role::Tiny and "rules/cpan.lock"

  @PERL-001-S10
  Scenario: A mirror that isn't https fails the perl.fetch job
    Given CPAN_MIRROR is "http://cpan.example.com"
    When the user runs "jolt build gen@linux-amd64"
    Then the perl.fetch job fails without fetching anything, with an error naming CPAN_MIRROR and "http://cpan.example.com"

  @PERL-001-S11
  Scenario: A configuration that names no perl uses the builtin perl
    Given the configuration "linux-amd64-plain" has toolchain = "gcc" only
    When the user runs "jolt build gen@linux-amd64-plain"
    Then the job of "gen" runs the perl on PATH, without the modules of "rules/cpan.lock"
    And its fingerprint covers the identity of that perl

  @PERL-001-S12
  Scenario: A perl job goes only to workers with the chosen perl toolchain
    Given worker "w1" reports perl 5.38.2 and worker "w2" reports no perl toolchain
    When the user runs "jolt build --remote gen@linux-amd64"
    Then the scheduler chooses the perl identity that "w1" reports, and the perl.lib job and the job of "gen" are assigned to "w1" only

  @PERL-001-S13
  Scenario: A Nix perl with packages is identified by its store paths
    Given jolt.workspace names a Nix shell whose perl is built with perl.withPackages (p: [ p.TryTiny ])
    And the configuration "linux-amd64-nix" names the toolchain perl without modules
    When the user runs "jolt build gen@linux-amd64-nix"
    Then the job of "gen" loads Try::Tiny from the Nix store
    And the perl toolchain's identity is its kind, its version and the sorted names of its store paths

  @PERL-001-S14
  Scenario: A task provides the perl
    Given toolchain perlbuilt : perl { task = "perl.build" } and the task "perl.build" exports export toolchain { kind = perl  perl = "bin/perl" }
    And the configuration "linux-amd64-built" names perlbuilt
    When the user runs "jolt build gen@linux-amd64-built"
    Then the job of "gen" waits for "perl.build" and runs its bin/perl
    And the toolchain's identity is its kind and the fingerprints of the jobs of "perl.build"

  @PERL-001-S15
  Scenario: A task's perl whose library lies outside its artifact fails the jobs that use it
    Given toolchain perlbuilt : perl { task = "perl.build" } and the task "perl.build" exports export toolchain { kind = perl  perl = "bin/perl" }
    And the bin/perl of "perl.build" has the privlib "/usr/share/perl/5.40", outside its artifact
    And the configuration "linux-amd64-built" names perlbuilt
    When the user runs "jolt build gen@linux-amd64-built"
    Then the job of "gen" fails before its commands run, with an error naming "perl.build" and "/usr/share/perl/5.40"

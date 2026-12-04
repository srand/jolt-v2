@RUST-001
Feature: Build a Rust binary with rule.rust.executable
  As a developer who writes Rust
  I want Jolt to build my Rust binaries with the configuration's rust toolchain
  So that they are cached and built on workers like C/C++ and Go programs

  Background:
    Given the configuration "linux-amd64" has toolchain = ["gcc", "rust"]
    And "tool/Cargo.toml" declares the package "tool" with the binary "tool"
    And "tool/jolt.build" contains:
      """
      task tool {
        use rule.rust.executable
      }
      """

  @RUST-001-S01
  Scenario: A Rust binary is built and published as the task's program
    When the user runs "jolt build tool"
    Then one rust.build job runs cargo build --release --offline --locked --target x86_64-unknown-linux-gnu --bin tool
    And the bin artifact of "tool" holds the program "tool" as its program (DSL-008)

  @RUST-001-S02
  Scenario: Editing a Rust source builds the binary again
    Given "jolt build tool" succeeded
    When the user edits "tool/src/main.rs" and runs "jolt build tool"
    Then the rust.build job runs again, and the rust.crates job is found in the cache

  @RUST-001-S03
  Scenario: A toolchain definition sets the target
    Given "rules/toolchains.rules" defines toolchain rust-musl : rust { target = "x86_64-unknown-linux-musl" } (DSL-023)
    And the configuration "linux-amd64" has toolchain = ["gcc", "rust-musl"]
    When the user runs "jolt build tool"
    Then cargo build runs with --target x86_64-unknown-linux-musl

  @RUST-001-S04
  Scenario: A build script compiles C against a dependency
    Given the task "crc" builds a static C library with rule.cxx.library and exports its headers
    And "tool" requires "crc", sets rust.cc = true, and "tool/build.rs" compiles "shim.c" including "crc.h" with the cc crate
    When the user runs "jolt build tool"
    Then the rust.build job runs with CC from the gcc toolchain, -I the headers of "crc", and links the archive of "crc"
    And the binary runs and calls the C function

  @RUST-001-S05
  Scenario: A build script has no network
    Given "tool/build.rs" tries to connect to example.com
    When the user runs "jolt build tool"
    Then the rust.build job fails and its output shows the build script couldn't reach the network

  @RUST-001-S06
  Scenario: A configuration without a rust toolchain can't build Rust
    Given the configuration "linux-amd64" has toolchain = "gcc"
    When the user runs "jolt build tool"
    Then the build fails with an evaluation error naming "tool", rule.rust.executable and the configuration "linux-amd64", saying it names no rust toolchain

  @RUST-001-S07
  Scenario: Without cc, the C/C++ toolchain still links the program
    Given "tool" requires "crc" and doesn't set rust.cc
    When the user runs "jolt build tool"
    Then the rust.build job links the program with gcc's C driver as cargo's linker, without CC, CXX or AR and without the archive of "crc"
    And its fingerprint covers the gcc toolchain's identity

  @RUST-001-S08
  Scenario: Build scripts are linked with the host configuration's toolchain when cross-compiling
    Given the configuration "linux-arm64" has toolchain = ["gcc-aarch64", "rust"] and the builtin configuration host has the toolchain gcc
    And "tool/build.rs" is a build script
    When the user runs "jolt build tool@linux-arm64" on a linux amd64 machine
    Then the build script is linked with the C driver of gcc, the toolchain of the configuration host, and the program with that of gcc-aarch64
    And the job's fingerprint covers the identities of both C/C++ toolchains

  @RUST-001-S09
  Scenario: A distribution's rustc is identified without all of /usr
    Given rustc and cargo are /usr/bin/rustc and /usr/bin/cargo, and rustc --print sysroot prints /usr
    When the user runs "jolt build tool" twice, and a file of /usr/share that rustc doesn't load changes in between
    Then the second build finds the rust.build job in the cache

  @RUST-001-S10
  Scenario: Inside an image, build scripts are linked with the image's cc when cross-compiling
    Given the configuration "img-arm64" has toolchain = ["gcc", "rust"], the execution platform linux amd64 and root = task py.env, whose image has gcc, cc, rustc and cargo
    And "tool/build.rs" is a build script
    When the user runs "jolt build tool@img-arm64"
    Then the build script is linked with cc on the image's PATH, cargo's default linker, and the program with the image's gcc
    And the job's fingerprint covers the image's digest and not the identity of the host configuration's C/C++ toolchain

  @RUST-001-S11
  Scenario: A distribution's rustc is identified with the libraries it needs
    Given rustc and cargo are /usr/bin/rustc and /usr/bin/cargo, rustc --print sysroot prints /usr, and librustc_driver names libLLVM.so.19.1 as needed, packaged separately in /usr/lib/x86_64-linux-gnu
    When the user runs "jolt build tool" twice, and libLLVM.so.19.1 changes in between
    Then the second build runs the rust.build job again

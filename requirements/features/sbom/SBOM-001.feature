@SBOM-001
Feature: Write a software bill of materials of a task and its dependencies with rule.sbom
  As a release engineer or compliance team
  I want a CycloneDX or SPDX bill of materials of a program from the build itself
  So that every component, its origin, hash and declared license is listed, with the license files beside it

  Background:
    Given the configuration "linux-amd64-gcc" names the toolchain gcc, version 16.1.0
    And "third_party/jolt.build" contains:
      """
      task zlib_src {
        src = use rule.http.get {
          url    = "https://zlib.net/zlib-1.3.1.tar.gz"
          sha256 = "9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"
          strip  = 1
        }
        use rule.sbom.license {
          license = "Zlib"
          files   = { "LICENSE" = src.dir / "LICENSE" }
        }
      }
      """
    And the task "zlib" requires "zlib_src" and builds a library from its download with rule.cxx.library
    And "app/jolt.build" contains:
      """
      task app {
        requires = [zlib]
        use rule.cxx.executable { sources = ["main.cpp"] }
      }

      task app.sbom {
        requires = [app]
        use rule.sbom
      }
      """

  @SBOM-001-S01
  Scenario: A CycloneDX document lists the closure's tasks, downloads and toolchain
    When the user runs "jolt build app.sbom@linux-amd64-gcc"
    Then ".jolt/out/linux-amd64-gcc/app.sbom/sbom/app.sbom.cdx.json" is a CycloneDX 1.6 JSON document whose metadata.component has the bom-ref "task:app.sbom@linux-amd64-gcc"
    And its components include "task:app@linux-amd64-gcc", "task:zlib@linux-amd64-gcc" and "task:zlib_src@linux-amd64-gcc", each with a 64-character hexadecimal version and no machine path
    And a component "zlib-1.3.1.tar.gz" with the purl "pkg:generic/zlib-1.3.1.tar.gz?checksum=sha256:9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23&download_url=https://zlib.net/zlib-1.3.1.tar.gz", which "task:zlib_src@linux-amd64-gcc" depends on
    And a component "gcc" with version "16.1.0" and scope excluded

  @SBOM-001-S02
  Scenario: Writing the bill of materials compiles nothing
    Given the local cache is empty
    When the user runs "jolt build app.sbom"
    Then the http job of "zlib_src", its sbom.license job and the sbom job of "app.sbom" run
    And no cxx.compile or cxx.link job runs

  @SBOM-001-S03
  Scenario: format = "spdx" writes an SPDX 2.3 document
    Given the use block of "app.sbom" sets format = "spdx"
    When the user runs "jolt build app.sbom@linux-amd64-gcc"
    Then the sbom artifact holds "app.sbom.spdx.json", an SPDX 2.3 JSON document with creators ["Tool: jolt"] and created "1970-01-01T00:00:00Z"
    And its relationships include SPDXRef-DOCUMENT DESCRIBES the package of "app.sbom", "app" DEPENDS_ON "zlib" and "gcc" BUILD_TOOL_OF "app"

  @SBOM-001-S04
  Scenario: The document is the same on every machine
    Given "jolt build app.sbom" succeeded on one machine and its document was kept
    When the user runs "jolt build --force app.sbom" on another machine with an empty local cache
    Then the new document is byte for byte the same as the kept one
    And it has no metadata.timestamp, and its serialNumber is "urn:uuid:" followed by a version 8 UUID

  @SBOM-001-S05
  Scenario: The document is cached until a task of the closure changes
    Given "jolt build app.sbom" succeeded
    And "app/main.cpp" was edited
    When the user runs "jolt build app.sbom"
    Then the sbom job runs again
    And the version of "task:app@linux-amd64-gcc" differs from the previous document's, while the version of "task:zlib@linux-amd64-gcc" is the same

  @SBOM-001-S06
  Scenario: A tool built for the execution platform is a build-time component
    Given "app" also uses rule.protobuf.cxx with protoc = task protoc@exec
    When the user runs "jolt build app.sbom"
    Then the component "task:protoc@linux-amd64-gcc" has scope excluded, and the dependencies list it among those of "task:app@linux-amd64-gcc"
    And the components of the tasks that "protoc" requires, and no other task requires, have scope excluded

  @SBOM-001-S07
  Scenario: A declared license and its file are recorded, with a copy of the file
    Given the LICENSE of zlib-1.3.1.tar.gz has the SHA-256 "c4b6a3b9b1d6e2d5a8f1c0e7d3b2a1f0e9d8c7b6a5f4e3d2c1b0a9f8e7d6c5b4"
    When the user runs "jolt build app.sbom"
    Then the components "task:zlib_src@linux-amd64-gcc" and "zlib-1.3.1.tar.gz" have the license expression "Zlib"
    And "task:zlib_src@linux-amd64-gcc" has a nested component of type file named "LICENSE" with that SHA-256
    And the sbom artifact holds the file "licenses/sha256/c4b6a3b9b1d6e2d5a8f1c0e7d3b2a1f0e9d8c7b6a5f4e3d2c1b0a9f8e7d6c5b4" with the content of that LICENSE

  @SBOM-001-S08
  Scenario: A license file that differs from its pin fails the license job
    Given the use block of rule.sbom.license in "zlib_src" sets sha256 = { "LICENSE" = "sha256:0000000000000000000000000000000000000000000000000000000000000000" }
    When the user runs "jolt build app.sbom"
    Then the sbom.license job of "zlib_src" fails with an error naming "zlib_src", "LICENSE", the expected hash "sha256:0000000000000000000000000000000000000000000000000000000000000000" and the actual hash of the file
    And the sbom job doesn't run and no sbom artifact is published

  @SBOM-001-S09
  Scenario: A component without a license gets NOASSERTION
    Given the use block of "app.sbom" sets format = "spdx"
    When the user runs "jolt build app.sbom"
    Then the package of "app" has licenseDeclared NOASSERTION and licenseConcluded NOASSERTION

  @SBOM-001-S10
  Scenario: Go modules are listed by their purl, with their license files and NOASSERTION
    Given the task "server" uses rule.go.executable and its go.sum lists golang.org/x/text v0.21.0
    And "app.sbom" requires "server"
    When the user runs "jolt build app.sbom"
    Then the document has a component with the purl "pkg:golang/golang.org/x/text@v0.21.0" and the property jolt:go.sum holding its h1: hash from go.sum
    And it has a nested component of type file named "LICENSE", and the license name NOASSERTION

  @SBOM-001-S11
  Scenario: A crate's license comes from its Cargo.toml
    Given the task "parser" uses rule.rust.executable and its Cargo.lock locks serde 1.0.215, whose Cargo.toml has license = "MIT OR Apache-2.0"
    And "app.sbom" requires "parser"
    When the user runs "jolt build app.sbom"
    Then the document has a component with the purl "pkg:cargo/serde@1.0.215", the SHA-256 hash of its Cargo.lock checksum and the license expression "MIT OR Apache-2.0"

  @SBOM-001-S12
  Scenario: An npm package marked dev is a build-time component
    Given the task "web" uses rule.npm.run and its package-lock.json locks @types/node 22.10.1, marked dev, whose package.json has license "MIT"
    And "app.sbom" requires "web"
    When the user runs "jolt build app.sbom"
    Then the document has a component with the purl "pkg:npm/%40types/node@22.10.1", the SHA-512 hash of its integrity, the license expression "MIT" and scope excluded

  @SBOM-001-S13
  Scenario: A python toolchain's packages are build-time components of the toolchain
    Given the configuration's toolchain list also names a python toolchain whose packages file pins pytest 8.3.4
    And "app" also uses rule.pytest
    When the user runs "jolt build app.sbom"
    Then the document has a component whose purl starts with "pkg:pypi/pytest@8.3.4?file_name=pytest-8.3.4-" with scope excluded
    And the python toolchain's component depends on it

  @SBOM-001-S14
  Scenario: A pulled image is listed by its digest
    Given the task "base" pulls "docker.io/library/busybox" with digest "sha256:7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c" and platform "linux/amd64" with rule.oci.pull
    And "app.sbom" requires "base"
    When the user runs "jolt build app.sbom"
    Then the document has a component with the purl "pkg:oci/busybox@sha256%3A7b3ccabffc97de872a30dfd234fd972a66d247c8cfc69b0550f276481852627c?arch=amd64&repository_url=docker.io%2Flibrary%2Fbusybox"

  @SBOM-001-S15
  Scenario: A git checkout is listed by its URL and commit
    Given the task "fmt_src" uses rule.git with url = "https://github.com/fmtlib/fmt.git" and rev = "0c9fce2ffefecfdce794e1859584e25877b7b592"
    And "app.sbom" requires "fmt_src"
    When the user runs "jolt build app.sbom"
    Then the document has a component "fmt" with version "0c9fce2ffefecfdce794e1859584e25877b7b592" and a purl whose vcs_url is "git+https://github.com/fmtlib/fmt.git@0c9fce2ffefecfdce794e1859584e25877b7b592"

  @SBOM-001-S16
  Scenario: A system library is listed by its pkg-config module and version
    Given the workspace defines syslib z { pkgconfig = "zlib" } and the module zlib has version 1.3.1 on the machine
    And "app" requires syslib.z instead of zlib
    When the user runs "jolt build app.sbom"
    Then the document has a component "zlib" with version "1.3.1", bom-ref "syslib:z" and scope required, which "task:app@linux-amd64-gcc" depends on

  @SBOM-001-S17
  Scenario: A Nix toolchain lists its store paths
    Given jolt.workspace names a Nix shell whose gcc is the toolchain of "linux-amd64-gcc"
    When the user runs "jolt build app.sbom"
    Then the gcc component depends on a component for each store path of the toolchain, with the bom-ref "nix:<base name>", the hash part of the base name as version and the property jolt:nix.store_path
    And those components have scope excluded

  @SBOM-001-S18
  Scenario: A license that isn't an SPDX license expression is an evaluation error
    Given the use block of rule.sbom.license in "zlib_src" sets license = "Zlib AND OR MIT"
    When the user runs "jolt build app.sbom"
    Then the build fails with an evaluation error naming "zlib_src", sbom.license, the value "Zlib AND OR MIT" and the position where it fails

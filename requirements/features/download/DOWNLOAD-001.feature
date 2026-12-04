@DOWNLOAD-001
Feature: Download a file pinned by its SHA-256 with rule.http.get or rule.http.post, and unpack it for other tasks
  As a recipe author
  I want to name a release archive by its URL and SHA-256 in a recipe
  So that the build fetches and unpacks it, reproducibly, without a fetch script

  Background:
    Given an HTTPS server "files.example" that serves "/protobuf-cpp-3.21.12.tar.gz", a gzip-compressed tar whose entries are below "protobuf-3.21.12/", including "protobuf-3.21.12/CMakeLists.txt"
    And the SHA-256 of that file is "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
    And "third_party/protobuf/jolt.build" contains:
      """
      task protobuf_src {
        use rule.http.get
        http.url    = "https://files.example/protobuf-cpp-3.21.12.tar.gz"
        http.sha256 = "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"
        http.strip  = 1
      }
      """

  @DOWNLOAD-001-S01
  Scenario: An archive is downloaded, checked and unpacked into the task's artifact
    When the user runs "jolt build protobuf_src"
    Then one http job of "protobuf_src" sends a GET request for "https://files.example/protobuf-cpp-3.21.12.tar.gz"
    And the download artifact of "protobuf_src" has dir "tree/" and holds "tree/CMakeLists.txt"
    And no file of the artifact is named "protobuf-cpp-3.21.12.tar.gz"

  @DOWNLOAD-001-S02
  Scenario: A cached download sends no request
    Given "protobuf_src" has been built and its artifact is in the local cache
    When the user runs "jolt build protobuf_src" again
    Then "files.example" receives no request
    And no job of "protobuf_src" runs

  @DOWNLOAD-001-S03
  Scenario: A file whose hash doesn't match fails the job
    Given "files.example" now serves different bytes for "/protobuf-cpp-3.21.12.tar.gz"
    When the user runs "jolt build protobuf_src"
    Then the build fails
    And the error names the http job of "protobuf_src", the url, the expected hash "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460" and the actual hash
    And no artifact of "protobuf_src" is published

  @DOWNLOAD-001-S04
  Scenario: A response that isn't 2xx fails the job
    Given "files.example" answers "/protobuf-cpp-3.21.12.tar.gz" with status 404
    When the user runs "jolt build protobuf_src"
    Then the build fails
    And the error names the http job of "protobuf_src", the url and the status 404

  @DOWNLOAD-001-S05
  Scenario: A transient failure is retried
    Given "files.example" answers the first request with status 503 and the second with the file
    When the user runs "jolt build protobuf_src"
    Then the build succeeds after the http job waited 1 second and sent the request a second time

  @DOWNLOAD-001-S06
  Scenario: A redirect is followed
    Given "files.example" answers "/protobuf-cpp-3.21.12.tar.gz" with status 302 and Location "https://mirror.example/p.tar.gz", which serves the file
    When the user runs "jolt build protobuf_src"
    Then the build succeeds and the download artifact of "protobuf_src" holds "tree/CMakeLists.txt"

  @DOWNLOAD-001-S07
  Scenario: With http.redirect = "error" a redirect fails the job
    Given "protobuf_src" sets http.redirect = "error"
    And "files.example" answers "/protobuf-cpp-3.21.12.tar.gz" with status 302 and Location "https://mirror.example/p.tar.gz"
    When the user runs "jolt build protobuf_src"
    Then the build fails
    And the error names the http job of "protobuf_src", the url, the status 302 and "https://mirror.example/p.tar.gz"

  @DOWNLOAD-001-S08
  Scenario: A plain http url is fetched and its hash checked
    Given "files.example" also serves the file over plain HTTP
    And "protobuf_src" sets http.url = "http://files.example/protobuf-cpp-3.21.12.tar.gz"
    When the user runs "jolt build protobuf_src"
    Then the http job of "protobuf_src" sends a GET request for "http://files.example/protobuf-cpp-3.21.12.tar.gz"
    And the build succeeds because the response body's SHA-256 is "4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460"

  @DOWNLOAD-001-S09
  Scenario: A missing sha256 is an evaluation error
    Given "protobuf_src" doesn't set sha256
    When the user runs "jolt build protobuf_src"
    Then the build fails before any job runs
    And the error names the task "protobuf_src" and the param "sha256"

  @DOWNLOAD-001-S10
  Scenario: A file kept as it is, without unpacking
    Given "files.example" serves "/LICENSE" with SHA-256 "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"
    And a task "license" with use rule.http.get, http.url = "https://files.example/LICENSE", sha256 set to that hash and http.extract = false
    When the user runs "jolt build license"
    Then the download artifact of "license" has dir "file/" and file "file/LICENSE" with the served bytes

  @DOWNLOAD-001-S11
  Scenario: Unpacking a file that isn't a known archive is an evaluation error
    Given a task "license" with use rule.http.get and http.url = "https://files.example/LICENSE", without http.extract = false
    When the user runs "jolt build license"
    Then the build fails before any job runs
    And the error names the task "license", the filename "LICENSE", the extensions ".tar", ".tar.gz", ".tgz", ".tar.xz", ".txz", ".tar.bz2", ".tbz2", ".tbz", ".tar.zst", ".tzst", ".tar.lz4", ".zip", ".gz", ".xz", ".bz2", ".zst" and ".lz4", and says to set http.extract = false

  @DOWNLOAD-001-S12
  Scenario: An archive entry that leaves the tree fails the job
    Given the served archive also holds an entry "protobuf-3.21.12/../../etc/passwd" and the sha256 matches it
    When the user runs "jolt build protobuf_src"
    Then the build fails
    And the error names the http job of "protobuf_src", the url and the entry "protobuf-3.21.12/../../etc/passwd"
    And no artifact of "protobuf_src" is published

  @DOWNLOAD-001-S13
  Scenario: rule.http.post sends its headers and body, which are fingerprinted
    Given a task "report" with use rule.http.post, http.url = "https://files.example/report.zip", http.headers = { "Accept" = "application/zip" }, http.body = "{\"week\": 47}" and the sha256 of the response
    When the user runs "jolt build report"
    Then "files.example" receives a POST request for "/report.zip" with the header "Accept: application/zip" and the body "{\"week\": 47}"
    And the fingerprint of the http job of "report" differs from its fingerprint with http.body = "{\"week\": 48}"

  @DOWNLOAD-001-S14
  Scenario: A credential header is an evaluation error
    Given "protobuf_src" sets http.headers = { "authorization" = "Bearer abc" }
    When the user runs "jolt build protobuf_src"
    Then the build fails before any job runs
    And the error names the task "protobuf_src" and the header "authorization"
    And the error doesn't contain "Bearer abc"

  @DOWNLOAD-001-S15
  Scenario: A new url gives a new fingerprint
    Given "protobuf_src" has been built
    And its url is changed to "https://mirror.example/protobuf-cpp-3.21.12.tar.gz", which serves the same bytes
    When the user runs "jolt build protobuf_src"
    Then the http job of "protobuf_src" runs again, with a new fingerprint

  @DOWNLOAD-001-S16
  Scenario: Executable bits survive unpacking
    Given the served archive holds "protobuf-3.21.12/autogen.sh" with mode 0755 and "protobuf-3.21.12/README.md" with mode 0644
    When the user runs "jolt build protobuf_src"
    Then "tree/autogen.sh" in the download artifact of "protobuf_src" is executable
    And "tree/README.md" isn't

  @DOWNLOAD-001-S17
  Scenario: One download serves every configuration
    Given "protobuf_src@linux-amd64-gcc" has been built and its artifact is in the local cache
    When the user runs "jolt build protobuf_src@linux-arm64-gcc"
    Then the http job has the same fingerprint as in "linux-amd64-gcc"
    And "files.example" receives no request

  @DOWNLOAD-001-S18
  Scenario: An http job with a method other than GET or POST is an evaluation error
    Given a rule "upload" whose job http sets method = "PUT"
    And a task "up" with use rule.upload
    When the user runs "jolt build up"
    Then the build fails before any job runs
    And the error names the value "PUT", the allowed values "GET" and "POST", and the location of the method field

  @DOWNLOAD-001-S19
  Scenario Outline: A compressed tar archive is unpacked
    Given a task "src" with use rule.http.get, http.url = "https://files.example/<file>", its sha256, and http.extract = true
    And "<file>" holds the tar entries "lib/a.c" and "lib/b.c"
    When the user runs "jolt build src"
    Then tree/ of "src" holds "lib/a.c" and "lib/b.c"

    Examples:
      | file         |
      | lib.tar.xz   |
      | lib.txz      |
      | lib.tar.bz2  |
      | lib.tbz2     |
      | lib.tar.zst  |
      | lib.tar.lz4  |

  @DOWNLOAD-001-S20
  Scenario: A single compressed file is decompressed
    Given a task "data" with use rule.http.get, http.url = "https://files.example/words.txt.xz", its sha256, and http.extract = true
    When the user runs "jolt build data"
    Then tree/ of "data" holds the decompressed file "words.txt"

  @DOWNLOAD-001-S21
  Scenario: A file that isn't in the format of its extension fails the job
    Given a task "src" with use rule.http.get, http.url = "https://files.example/lib.tar.xz", its sha256, and http.extract = true
    And "lib.tar.xz" is a gzip-compressed tar archive
    When the user runs "jolt build src"
    Then the job fails with an error naming the job, the url and the format xz

  @DOWNLOAD-001-S22
  Scenario: A later rule of the same task reads the download as a result
    Given the task "zlib" has src = use rule.http.get with an archive url, its sha256, extract = true and strip = 1
    And then use rule.cmake { srcdir = src.dir }
    When the user runs "jolt build zlib"
    Then the http job runs first, and the cmake job configures the project from the unpacked tree

  @DOWNLOAD-001-S23
  Scenario: strip doesn't apply to a single compressed file
    Given a task "data" with use rule.http.get, http.url = "https://files.example/words.txt.xz", its sha256, http.extract = true and http.strip = 1
    When the user runs "jolt build data"
    Then tree/ of "data" holds the decompressed file "words.txt", not executable

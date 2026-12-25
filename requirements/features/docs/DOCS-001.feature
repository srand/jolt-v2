@DOCS-001
Feature: Build a MkDocs site with rule.mkdocs as an html artifact
  As a team that writes its documentation in Markdown
  I want the site built by MkDocs from pinned packages as a cached, strict job
  So that broken links fail the build and the same sources give the same site everywhere

  Background:
    Given the configuration "linux-amd64" names the python toolchain "py312", whose packages file pins mkdocs 1.6.1 and the packages it requires (PYTHON-001)
    And "site/mkdocs.yml" names the site "Acme" and the nav pages "index.md" and "guide.md", and "site/docs/" holds "index.md" and "guide.md"
    And "site/jolt.build" contains:
      """
      task site {
        use rule.mkdocs
      }
      """

  @DOCS-001-S01
  Scenario: The site is built into the html artifact
    When the user runs "jolt build site@linux-amd64"
    Then one mkdocs.build job runs "python -m mkdocs build --strict" with the environment of "py312"
    And ".jolt/out/linux-amd64/site/html/" holds "index.html" and "guide/index.html"

  @DOCS-001-S02
  Scenario: A broken link fails the build
    Given "site/docs/guide.md" links to "missing.md"
    When the user runs "jolt build site@linux-amd64"
    Then the mkdocs.build job fails, its line is followed by MkDocs's warning naming "guide.md" and "missing.md", and the build's error names "site"

  @DOCS-001-S03
  Scenario: An unchanged site is found in the cache, and an edited page builds it again
    Given "jolt build site@linux-amd64" succeeded
    And "site/docs/guide.md" was edited
    When the user runs "jolt build site@linux-amd64"
    Then the mkdocs.build job runs MkDocs again

  @DOCS-001-S04
  Scenario: The site is the same on every run
    Given "jolt build site@linux-amd64" succeeded and its html artifact was saved
    When the user runs "jolt build --force site@linux-amd64"
    Then the html artifact is byte-identical to the saved one, and "sitemap.xml" dates every page 1970-01-01

  @DOCS-001-S05
  Scenario: A python toolchain without mkdocs is an evaluation error
    Given the packages file of "py312" has no entry for mkdocs
    When the user runs "jolt build site@linux-amd64"
    Then the build fails with an evaluation error naming "site", the toolchain "py312" and saying that its packages don't include mkdocs

  @DOCS-001-S06
  Scenario: An undeclared file fails the build
    Given "site/mkdocs.yml" sets the theme's custom_dir "overrides", which the task doesn't declare in data
    When the user runs "jolt build --audit site@linux-amd64"
    Then the mkdocs.build job fails with the sandbox's error naming "site/overrides"

  @DOCS-001-S07
  Scenario: A documentation directory that a job assembles is built
    Given "site/jolt.build" contains:
      """
      task site.full {
        requires = [api.ref]
        d = use rule.tree { files = { "index.md" = "docs/index.md"  "guide.md" = "docs/guide.md"  "api.md" = api.ref.md.file } }
        use rule.mkdocs { docs = d.dir }
      }
      """
    When the user runs "jolt build site.full@linux-amd64"
    Then the mkdocs.build job waits for the tree job, builds with docs_dir set to its output, and the html artifact holds "api/index.html"

  @DOCS-001-S08
  Scenario: The site is packed by a later use line
    Given "site/jolt.build" contains:
      """
      task site.pack {
        s = use rule.mkdocs
        use rule.archive { dir = s.html  format = "tar.gz" }
      }
      """
    When the user runs "jolt build site.pack@linux-amd64"
    Then the archive job waits for the mkdocs.build job and packs the site

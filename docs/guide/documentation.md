# Documentation: MkDocs and doxygen

Two builtin rules build documentation as cached jobs of the build:
`rule.mkdocs` builds a [MkDocs](https://www.mkdocs.org/) site from
Markdown pages, and `rule.doxygen` generates API documentation from C and
C++ headers with doxygen. Both declare every file they read, so a page or
header the task doesn't declare fails the build, and both turn timestamps
off, so the same sources give the same pages on every machine.

## A MkDocs site

`rule.mkdocs` runs MkDocs with the interpreter and environment of the
configuration's python toolchain, whose packages file pins MkDocs, the
plugins and themes the site uses and what they require, as for
[pytest](python.md#testing-with-pytest):

```jolt
# rules/toolchains.rules
toolchain py312 : python {
  version  = "3.12"
  packages = "requirements.lock"
}
```

```text
# rules/requirements.lock
mkdocs==1.6.1 --hash=sha256:db91759624d1647f3f34aa0c3f327dd2601beae39a366d6e064c03468d35c20e
click==8.1.8 --hash=sha256:63c132bbbed01578a06712a2d1f497bb62d9c1c0d329b7903a866228027263b2
...
```

```jolt
# site/jolt.build, beside site/mkdocs.yml and site/docs/
task site {
  use rule.mkdocs
}
```

| Param | Type | Default | |
| --- | --- | --- | --- |
| `config` | `path` | `"mkdocs.yml"` | MkDocs's configuration file |
| `docs` | `path` | the directory `docs` beside `config` | the documentation directory, which replaces the `docs_dir` that `config` names |
| `data` | `list<path>` | `[]` | other files the build reads: a theme's `custom_dir`, files that `!include` or a snippets plugin reads, files `config` inherits from with `INHERIT` |

`jolt build site` runs one `mkdocs.build` job, which runs
`python -m mkdocs build --strict` in `config`'s directory, and leaves the
site in `.jolt/out/<config>/site/html/`, with `index.html` there as its
entry page: the artifact's directory holds the site's files directly,
not the job's `html/` directory.

The job reads `config`, every file below `docs` and the files of `data`,
and nothing else of the workspace: a theme or plugin that reads another
file fails the job with the sandbox's error naming it. It has no network,
so MkDocs, its plugins and themes come only from the toolchain's packages.
A plugin that runs a program needs it granted, such as `use host.git` in
the use block for a plugin that reads the history.

The build is strict: every warning of MkDocs, such as a link to a page
that doesn't exist, a page that the nav names but `docs` doesn't hold, or
an unknown configuration key, fails the job, and the build's error names
the task and MkDocs's warnings:

```text
failed site@linux-amd64 mkdocs.build (1.1 s)
WARNING -  Doc file 'guide.md' contains a link 'missing.md', but the target is not found among documentation files.
Aborted with 1 warnings in strict mode!
```

The job runs with `SOURCE_DATE_EPOCH=0` and `PYTHONHASHSEED=0`, so the
sitemap dates every page 1970-01-01 and two builds of the same sources
give byte-identical sites, given plugins that add no time or machine name
of their own.

`docs` may be a directory a job of the task assembles, such as one
`rule.tree` lays out from the workspace's pages and a page another task
generates; and a later use line can pack the site, which `rule.mkdocs`
provides as `html`:

```jolt
task site.full {
  requires = [api.ref]
  d = use rule.tree { files = { "index.md" = "docs/index.md"  "api.md" = api.ref.md.file } }
  use rule.mkdocs { docs = d.dir }
}

task site.pack {
  s = use rule.mkdocs
  use rule.archive { dir = s.html  format = "tar.gz" }
}
```

A configuration that names no python toolchain, or one whose packages
don't include mkdocs, can't build the site: the build fails before it
starts, naming the task and the toolchain.

## API documentation with doxygen

`rule.doxygen` runs the host program `doxygen` on the task's Doxyfile and
the files it documents:

```jolt
# lib/jolt.build, beside lib/Doxyfile
task lib.docs {
  use rule.doxygen {
    inputs = glob("include/**/*.hpp")
  }
}
```

| Param | Type | Default | |
| --- | --- | --- | --- |
| `doxyfile` | `path` | `"Doxyfile"` | the Doxyfile |
| `inputs` | `list<path>` | required | the files doxygen documents |
| `data` | `list<path>` | `[]` | other files doxygen reads: those of `IMAGE_PATH`, `EXAMPLE_PATH`, `LAYOUT_FILE`, `HTML_HEADER`, `HTML_FOOTER`, `HTML_EXTRA_STYLESHEET` and `@INCLUDE` |
| `overrides` | `map<string, string>` | `{}` | Doxyfile tags by name, with their values as written, such as `{ PROJECT_NUMBER = "1.2" }` |
| `warnings_as_errors` | `bool` | `false` | fail the job on doxygen's warnings |
| `xml` | `bool` | `false` | also generate XML |

The job runs doxygen in the Doxyfile's directory on a configuration that
is the Doxyfile, then `overrides`, then the tags Jolt sets, which take
precedence:

| Tag | Value |
| --- | --- |
| `INPUT` | the files of `inputs` |
| `RECURSIVE` | `NO`: the Doxyfile's `INPUT`, `FILE_PATTERNS` and `RECURSIVE` don't decide what is documented |
| `OUTPUT_DIRECTORY` | the job's output directory |
| `GENERATE_HTML`, `HTML_OUTPUT` | `YES`, `html` |
| `GENERATE_XML`, `XML_OUTPUT` | `YES` with `xml = true`, else `NO`; `xml` |
| `GENERATE_LATEX`, `GENERATE_RTF`, `GENERATE_MAN`, `GENERATE_DOCBOOK` | `NO` |
| `WARN_LOGFILE` | empty: warnings go to the job's output |
| `WARN_AS_ERROR` | `FAIL_ON_WARNINGS` with `warnings_as_errors = true`, else `NO` |
| `FULL_PATH_NAMES`, `STRIP_FROM_PATH` | `YES`, the workspace's root: pages name files by their workspace paths |
| `NUM_PROC_THREADS` | `1` |
| `TIMESTAMP` (doxygen 1.9.8 and later), `HTML_TIMESTAMP` (before) | `NO` |
| `DOT_PATH` | the granted host program `dot` (below) |
| `HAVE_DOT` | `NO`, unless `dot` is granted |

`overrides` can't set these tags, nor a key that isn't an upper-case tag
name: either is an evaluation error naming the task and the key.

doxygen's warnings follow the job's line and don't fail the build, unless
`warnings_as_errors = true`: then doxygen reports every warning, the job
fails, and the build's error names the task and the number of warnings.
The job reads only the Doxyfile and the files of `inputs` and `data`: a
file the Doxyfile names that the task doesn't declare fails the job with
the sandbox's error naming it. It runs with `SOURCE_DATE_EPOCH=0` and
without timestamps, so the pages hold no date, time, user or machine
name. Pages name files by their path in the workspace, and the
`xml/Doxyfile.xml` that doxygen writes with `xml = true` names the
workspace by its fixed path `/jolt/ws`, so a workspace elsewhere, on
this machine or another, gives the same bytes.

Requesting the task leaves the pages in `.jolt/out/<config>/lib.docs/html/`,
with `index.html` there, and with `xml = true` doxygen's XML in
`.jolt/out/<config>/lib.docs/xml/`, with `index.xml`. The rule provides `html` and, with `xml = true`,
`xml` to the later use lines of the task.

Graphs need graphviz's `dot`, which the task grants in the use block;
the Doxyfile's `HAVE_DOT` then applies:

```jolt
task lib.docs {
  use rule.doxygen {
    inputs = glob("include/**/*.hpp")
    use host.dot
  }
}
```

`doxygen` and `dot` are builtin host programs: doxygen without dirs, dot
with `../lib`, the directory of its plugins beside its `bin`. A workspace
may define its own, such as `host dot { dirs = [...] }` for a dot whose
plugins are elsewhere, which is then used instead.

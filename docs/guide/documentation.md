# Documentation: MkDocs and doxygen

This page shows how to build a project's documentation as part of the
build, with two builtin rules:

- `rule.mkdocs` builds a [MkDocs](https://www.mkdocs.org/) site from
  Markdown pages;
- `rule.doxygen` generates API documentation from C and C++ headers with
  doxygen.

Use them when the documentation should be built, checked and cached like
the code: by `jolt build`, on a developer's machine and in CI, with the
same result. The page builds on [tasks](../language/tasks.md) and on
[use blocks](../language/data-flow.md), the `{ ... }` after a `use` line
that set a rule's params for that rule only.

Both rules have two properties that a plain `mkdocs build` or `doxygen`
run doesn't:

- **Every file they read is declared.** Their jobs run in the
  [sandbox](../rules/sandbox.md), which lets a job read only the files
  its task declares. A page or header the task doesn't declare isn't
  there for the tool, which fails or leaves it out;
  [`jolt build --audit`](../rules/sandbox.md#audits) names the file. In return, Jolt knows exactly what the documentation depends on,
  and builds it again only when one of those files changes.
- **Timestamps are off.** The same sources give the same pages on every
  machine, so the result can be cached and shared.

## A MkDocs site

MkDocs is a Python program, so `rule.mkdocs` needs a Python interpreter
with MkDocs installed. It gets both from the python toolchain of the
task's [configuration](configurations.md): one interpreter, and a
packages file that pins MkDocs, the plugins and themes the site uses and
what they require, each by its hash. Jolt fetches those packages itself
and installs them into an environment for the jobs.
[Python packages and pytest](python.md) explains the toolchain and the
packages file; the setup is the same as for
[pytest](python.md#testing-with-pytest).

Three files are involved. The toolchain is defined in a `*.rules` file of
the workspace's rules directory, and the configuration in
`jolt.workspace` names it in its toolchain list:

```jolt
# rules/toolchains.rules
toolchain py312 : python {
  version  = "3.12"
  packages = "requirements.lock"
}
```

The packages file lists each package with its version and hash:

```text
# rules/requirements.lock
mkdocs==1.6.1 --hash=sha256:db91759624d1647f3f34aa0c3f327dd2601beae39a366d6e064c03468d35c20e
click==8.1.8 --hash=sha256:63c132bbbed01578a06712a2d1f497bb62d9c1c0d329b7903a866228027263b2
...
```

And the task that builds the site is in a recipe beside the site's
`mkdocs.yml`:

```jolt
# site/jolt.build, beside site/mkdocs.yml and site/docs/
task site {
  use rule.mkdocs
}
```

The task sets no param: the defaults fit MkDocs's usual layout, a
`mkdocs.yml` with a `docs` directory beside it. The params, which a task
sets in the rule's use block (`use rule.mkdocs { config = "site.yml" }`):

| Param | Type | Default | |
| --- | --- | --- | --- |
| `config` | `path` | `"mkdocs.yml"` | MkDocs's configuration file |
| `docs` | `path` | the directory `docs` beside `config` | the documentation directory, which replaces the `docs_dir` that `config` names |
| `data` | `list<path>` | `[]` | other files the build reads: a theme's `custom_dir`, files that `!include` or a snippets plugin reads, files `config` inherits from with `INHERIT` |

### What the build does

`jolt build site` runs one job, of the kind `mkdocs.build`. It runs
`python -m mkdocs build --strict` in `config`'s directory and leaves the
site in `.jolt/out/<config>/site/html/`, where `<config>` is the
configuration's name. `index.html` there is the site's entry page: the
artifact's directory holds the site's files directly, not the job's
`html/` directory.

**What the job reads.** The job reads `config`, every file below `docs`
and the files of `data`, and nothing else of the workspace. A theme or
plugin that reads another file doesn't find it, and MkDocs fails or
leaves it out; [`jolt build --audit`](../rules/sandbox.md#audits) fails
the job with the sandbox's error naming that file. Add the file to `data`. The job has no network, so
MkDocs, its plugins and themes come only from the toolchain's packages.

A plugin that runs a program needs the task to grant it that program,
because a job can run only the programs it declares. The task grants a
[host program](../rules/tools-and-hosts.md#host-programs), a program
installed on the machine, with `use host.<name>` in the use block: for a
plugin that reads the git history, `use rule.mkdocs { use host.git }`.

**Warnings are errors.** The build is strict: every warning of MkDocs
fails the job. Examples are a link to a page that doesn't exist, a page
that the nav names but `docs` doesn't hold, and an unknown configuration
key. The build's error names the task and MkDocs's warnings:

```text
failed site@linux-amd64 mkdocs.build (1.1 s)
WARNING -  Doc file 'guide.md' contains a link 'missing.md', but the target is not found among documentation files.
Aborted with 1 warnings in strict mode!
```

**The same bytes everywhere.** The job runs with `SOURCE_DATE_EPOCH=0`
and `PYTHONHASHSEED=0`. The sitemap therefore dates every page
1970-01-01, and two builds of the same sources give byte-identical sites,
given plugins that add no time or machine name of their own.

**The toolchain must have MkDocs.** A configuration that names no python
toolchain, or one whose packages don't include mkdocs, can't build the
site: the build fails before it starts, naming the task and the
toolchain.

### Generated pages, and packing the site

`rule.mkdocs` combines with other rules of the same task through
[results](../language/data-flow.md): a
use line assigned to a name, as `d = use rule.tree { ... }`, whose fields
the task's later use lines read.

- `docs` may be a directory that a job of the task assembles. In
  `site.full` below, [`rule.tree`](packaging.md) lays out a directory
  from a workspace page and a page that another task, `api.ref`,
  generates, and `rule.mkdocs` builds the site from it (`docs = d.dir`).
- A later use line can read the site, which `rule.mkdocs` provides as
  `html`. In `site.pack` below, [`rule.archive`](packaging.md#packing-a-release)
  packs it into a `tar.gz`.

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

In `site.full`, `requires = [api.ref]` makes `api.ref` a dependency of
the task, and `api.ref.md.file` reads the field `file` of its
[artifact](../language/artifacts.md) `md`. The site's job waits for the
tree's, which waits for `api.ref`.

## API documentation with doxygen

`rule.doxygen` runs doxygen on the task's Doxyfile and the files it
documents. doxygen is a
[host program](../rules/tools-and-hosts.md#host-programs): it is
installed on the machine that runs the job and found on its `PATH`, not
built or downloaded by Jolt.

```jolt
# lib/jolt.build, beside lib/Doxyfile
task lib.docs {
  use rule.doxygen {
    inputs = glob("include/**/*.hpp")
  }
}
```

The task names the files to document in `inputs`, here every `.hpp` file
below `lib/include`. The Doxyfile is `Doxyfile` beside the recipe unless
`doxyfile` names another. The params:

| Param | Type | Default | |
| --- | --- | --- | --- |
| `doxyfile` | `path` | `"Doxyfile"` | the Doxyfile |
| `inputs` | `list<path>` | required | the files doxygen documents |
| `data` | `list<path>` | `[]` | other files doxygen reads: those of `IMAGE_PATH`, `EXAMPLE_PATH`, `LAYOUT_FILE`, `HTML_HEADER`, `HTML_FOOTER`, `HTML_EXTRA_STYLESHEET` and `@INCLUDE` |
| `overrides` | `map<string, string>` | `{}` | Doxyfile tags by name, with their values as written, such as `{ PROJECT_NUMBER = "1.2" }` |
| `warnings_as_errors` | `bool` | `false` | fail the job on doxygen's warnings |
| `xml` | `bool` | `false` | also generate XML |

### The configuration doxygen runs with

A Doxyfile usually says which files to read and where to write. In a
Jolt build the task decides both, so that the job's inputs and outputs
are known before it runs. The job therefore runs doxygen, in the
Doxyfile's directory, on a configuration put together from three parts,
where a later part wins over an earlier one:

1. the Doxyfile;
2. the tags of `overrides`;
3. the tags Jolt sets, in the table below.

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
name: either is an error when the recipe is evaluated, before any job
runs, naming the task and the key.

### Warnings, inputs and output

**Warnings.** doxygen's warnings follow the job's line in the build's
output and don't fail the build. With `warnings_as_errors = true` they
do: doxygen reports every warning, the job fails, and the build's error
names the task and the number of warnings.

**What the job reads.** The job reads only the Doxyfile and the files of
`inputs` and `data`. A file the Doxyfile names that the task doesn't
declare isn't there for Doxygen, which warns and goes on without it;
[`jolt build --audit`](../rules/sandbox.md#audits) fails the job
with the sandbox's error naming the file. Add the file to `data`.

**The same bytes everywhere.** The job runs with `SOURCE_DATE_EPOCH=0`
and without timestamps, so the pages hold no date, time, user or machine
name. Pages name files by their path in the workspace, and the
`xml/Doxyfile.xml` that doxygen writes with `xml = true` names the
workspace by its fixed path `/jolt/ws`. A workspace elsewhere, on this
machine or another, therefore gives the same bytes.

**Where the pages are.** Requesting the task, with `jolt build lib.docs`,
leaves the pages in `.jolt/out/<config>/lib.docs/html/`, with
`index.html` there. With `xml = true` it also leaves doxygen's XML in
`.jolt/out/<config>/lib.docs/xml/`, with `index.xml`. The rule provides
`html` and, with `xml = true`, `xml` to the later use lines of the task,
as `rule.mkdocs` provides `html` above.

### Graphs

doxygen draws its graphs with graphviz's `dot`, a second host program.
The job may run it only when the task grants it in the use block; the
Doxyfile's `HAVE_DOT` then applies:

```jolt
task lib.docs {
  use rule.doxygen {
    inputs = glob("include/**/*.hpp")
    use host.dot
  }
}
```

Without the grant, Jolt sets `HAVE_DOT = NO` and doxygen draws no graphs
with dot.

`doxygen` and `dot` are builtin host programs: a workspace uses them
without defining them. A host program's definition can list directories,
`dirs`, that its jobs may read besides the executable. doxygen's has
none; dot's has `../lib`, the directory of its plugins beside its `bin`.
A workspace may define its own, such as `host dot { dirs = [...] }` for a
dot whose plugins are elsewhere, which is then used instead.

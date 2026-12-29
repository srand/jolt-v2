# Node.js packages and npm scripts

Jolt runs the scripts of an npm package as cached jobs. The builtin rule
`rule.npm.run` runs one script of a package's `package.json`, such as a
bundler's `build`, and publishes the files it writes. `rule.npm.test` runs
the package's tests and publishes their JUnit report. Read this page when
your workspace holds a JavaScript or TypeScript package, a directory with
`package.json` and `package-lock.json`, that you want built and tested as
part of the Jolt build.

Jolt doesn't replace npm or your bundler: the scripts stay in
`package.json`, and `npm` runs them. What changes is where the
dependencies come from:

- A configuration names a **node toolchain**: one `node` and its `npm`.
- The package's dependencies come from its `package-lock.json`. Jolt
  fetches each tarball itself and checks it against the lock's sha512
  integrity. `npm ci --offline` then installs them from that cache.
- No job gets network access.

The page uses these terms, which the tutorial introduces:

- A **task** is a named unit of work in a `jolt.build` file (a recipe). It
  applies a **rule**, reusable build logic such as `rule.npm.run`, with a
  `use` line. See
  [Tasks, parameters and dependencies](../language/tasks.md) and
  [How values reach rules](../language/data-flow.md).
- A rule gives the task **jobs**: the units that Jolt schedules, runs and
  caches. Each job runs in a **sandbox**, where it can read only its
  declared inputs, its dependencies' results and its toolchain, and has
  no network ([The sandbox](../rules/sandbox.md)).
- A job's **fingerprint** is a hash of everything that influences its
  result. A job whose fingerprint is already in the cache isn't run: its
  cached result, its **artifact**, is used instead
  ([Caching and fingerprints](../caching.md)).
- A **configuration** is a named set of attributes in `jolt.workspace`
  that says what to build for: the OS, the architecture and the
  **toolchains** its jobs run
  ([Configurations and toolchains](configurations.md)).
- An **evaluation error** is an error Jolt finds when it evaluates the
  recipes, before any job runs.

"Workspace" has two meanings on this page. The Jolt workspace is the
directory tree with `jolt.workspace` at its root. An npm workspace is a
package that a `package.json` lists in its `workspaces`. The text says
"npm workspace" for the second.

## A node toolchain in the configuration

The npm rules need a node toolchain, so the configuration must name one.
The builtin toolchain `node` is the Node.js installed on the machine:

- It is the `node` and `npm` on `PATH`, with their symbolic links
  followed. In a workspace with a [Nix shell](configurations.md), they are
  those on the shell's `PATH`.
- Its version is what `node --version` prints, without the `v`.

Name `node` in the configuration's `toolchain` list. Or, to require a
version, define a toolchain based on it in a `*.rules` file of the
workspace's rules directory, the directory that `jolt.workspace` names
with `rules`, and name that one:

```jolt
# rules/toolchains.rules
toolchain node22 : node {
  version = "22"
}
```

```jolt
# jolt.workspace
config linux-amd64 {
  os        = "linux"
  arch      = "amd64"
  toolchain = ["gcc", "node22"]
}
```

`version = "22"` matches 22.11.0. A machine without a node of that
version fails the build before it starts.

The toolchain has an **identity**, which the fingerprints of the jobs
that use it cover, so that they run again when Node.js changes. The
identity is its version and the content of:

- `node`;
- npm's package directory;
- node's headers (`include/node`);
- for a node outside the Nix store, the shared libraries it loads.

For a node of the Nix store, the identity is the names of its store paths
in place of the files' content.

A task that uses an npm rule in a configuration that names no node
toolchain is an evaluation error.

### A node from a task

The toolchain doesn't have to be installed on the machine: a task of your
workspace can provide it, for example one that downloads and unpacks a
Node.js release
([A toolchain from a task](configurations.md#a-toolchain-from-a-task)).
The definition then sets `task = <task>`, and the task exports
`export toolchain { kind = "node"  node = "<path>"  npm = "<path>" }`:

- `node` is the program.
- `npm` is npm's package directory, the one with npm's `package.json` and
  `bin/npm-cli.js`.

Both paths are relative to the outputs of the task's jobs. The identity
of such a toolchain is the fingerprints of the jobs that produce them.

## The registry and the lock file

Before a script can run, the package's dependencies must be installed.
Two jobs do that, for each package directory that a task names. The
package directory is the param `dir` (`npm.dir`), by default the recipe's
directory.

### Fetching: npm.packages

The `npm.packages` job reads `package-lock.json` and fetches the tarball
of each package it lists, over HTTPS. Jolt performs this job itself.

- The lock must be of lockfileVersion 2 or 3, which npm 7 and later
  write.
- Optional packages whose `os` or `cpu` exclude the configuration's
  platform aren't fetched, as `npm ci` doesn't install them there either.
  The platform is compared in npm's terms: `linux`, `darwin` or `win32`,
  and `x64` or `arm64`.
- The registry is the client's: the `npm_config_registry` of the
  environment of the `jolt` process you run, or
  `https://registry.npmjs.org/` if that is unset.
- A lock usually holds URLs of `registry.npmjs.org`. Such a URL is
  fetched from the job's registry instead, under the same path. A mirror
  therefore works without changing the lock.
- Credentials for the registry come from `client.conf`, your own settings
  file for Jolt ([Downloads](downloads.md)).

The job fails, naming the package and its version, for:

- a tarball whose sha512 differs from the lock's;
- an entry without a sha512 integrity;
- a resolved URL outside the registry;
- a dependency from git, a tarball file, or a `file:` or `link:`
  directory outside the package directory.

Only `package-lock.json` is supported. A directory with `yarn.lock` or
`pnpm-lock.yaml` and no `package-lock.json` fails the job.

### Installing: npm.install

Then an `npm.install` job runs `npm ci --offline --no-audit --no-fund
--ignore-scripts`, which installs `node_modules` from the tarballs that
`npm.packages` fetched. The toolchain's `node` is first on its `PATH`.

Its inputs are `package.json`, `package-lock.json` and the `package.json`
of each npm workspace. Your sources aren't among them, so editing a source
file doesn't install again.

Both jobs are found in the cache while the lock and the toolchain are
unchanged. The dependencies are therefore fetched and installed once, not
in every build.

### Install scripts and native addons

By default the dependencies' install scripts don't run
(`--ignore-scripts`). Some packages need theirs, usually to compile a
native addon with node-gyp. `npm.install_scripts = true` runs the
packages' install scripts, still without network, with:

- `CC`, `CXX` and `AR` from the configuration's C/C++ toolchain;
- `npm_config_nodedir` set to node's prefix, so that node-gyp builds
  native addons against the toolchain's headers and downloads none.

## Running a script: rule.npm.run

```jolt
task web {
  use rule.npm.run {
    script  = "build"
    outputs = ["dist/"]
  }
}
```

This task runs the script `build` of the `package.json` beside the
recipe, and says that the script writes the directory `dist/`.
`jolt build web` runs it, after the two jobs above have installed the
dependencies.

The `npm.run` job:

- runs `npm run build` in a copy of the package directory that holds the
  package's sources and the installed `node_modules`. The script
  therefore never writes into your workspace;
- publishes `outputs` in the task's artifact `files`. The rule also
  provides `files` to the use lines after it in the same task, so that
  another rule of the task, one that packs an archive for example, can
  take what the script wrote
  ([How values reach rules](../language/data-flow.md));
- fails when the script didn't write a declared output, or wrote nothing
  into a declared directory.

The sandbox has no `/usr/bin/env`. Many executables of
`node_modules/.bin` start with `#!/usr/bin/env node`; Jolt runs those
with the toolchain's `node`, so a script that calls a package's command,
such as `vitest`, works.

On Windows npm runs scripts with `cmd.exe`, and the packages' commands are
the `.cmd` files that npm writes into `node_modules/.bin`. A job can't make
symbolic links there, so it gets a copy of `node_modules`, where on other
systems it gets links to the installed one. With many packages that takes
noticeable time in each job.

The params. "Name" is the task-scope address: you set a param in the
rule's use block by the short name of the first column, or in the task
body by the name of the second.

| Param | Name | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `dir` | `npm.dir` | `path` | `"."` | The directory with `package.json` and `package-lock.json`. |
| `install_scripts` | `npm.install_scripts` | `bool` | `false` | Run the dependencies' install scripts. |
| `script` | `npm.script` | `string` | required | The script of `package.json` to run. |
| `args` | `npm.args` | `list<string>` | `[]` | Appended after `--`. |
| `env` | `npm.env` | `map<string, string>` | `{}` | Variables of the script's environment. |
| `workspace` | `npm.workspace` | `string` | `""` | An npm workspace of `dir` to run the script in (`npm run --workspace`). |
| `outputs` | `npm.outputs` | `list<string>` | required | What the script writes, relative to `dir` (or the workspace's directory); a directory ends with `/`. |
| `sources` | `npm.sources` | `list<path>` | every file below `dir` but `node_modules` and `outputs` | The job's inputs. |

By default every file below `dir` is an input, so an edit to any of them
runs the script again. Set `sources` to narrow that down.

A script that isn't in `package.json` fails the job, with an error naming
the scripts it has. A declared output the script didn't write fails it
too.

## Running tests: rule.npm.test

```jolt
task web.tests {
  use rule.npm.test {
    use preset.npm.vitest
  }
}
```

This task runs the package's `test` script. The line
`use preset.npm.vitest` applies a builtin **preset**, a named group of
values ([Presets](../language/presets.md)): it sets the arguments that
make Vitest write a JUnit report where Jolt expects it. Jolt needs that
report to know which tests ran and which failed.

How the tests run:

- One `npm.test` job runs `npm run test -- <test_args>`. With
  `npm.workspaces`, there is one job per npm workspace instead, each
  running `npm run test --workspace <ws> -- <test_args>`.
- Each job sets the environment variable `JOLT_JUNIT` to the path where
  the test framework must write its JUnit report. It also replaces
  `\${junit}` in `test_args` and in the values of `test_env` with that
  path. The backslash is part of what you write in a recipe.
- The `npm.report` job merges the reports into `<task>.xml`. That file is
  in the task's artifact `report`, and in its artifact `junit`. `junit`
  is a **session artifact**: one that Jolt places in `.jolt/out` from the
  jobs that ran in this build, whether they succeeded or failed, and
  never caches. It is where you find the report after a failed test.

Failures:

- A failed test is named in the build's error, with its npm workspace.
- A script that exits with 0 without writing the report fails the job,
  with an error saying that the framework must be told to write it there.

| Param | Name | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `dir` | `npm.dir` | `path` | `"."` | As for `rule.npm.run`. |
| `install_scripts` | `npm.install_scripts` | `bool` | `false` | As for `rule.npm.run`. |
| `script` | `npm.script` | `string` | `"test"` | The script that runs the tests. |
| `test_args` | `npm.test_args` | `list<string>` | `[]` | Appended after `--`. |
| `test_env` | `npm.test_env` | `map<string, string>` | `{}` | Variables of the tests' environment. |
| `workspaces` | `npm.workspaces` | `list<string>` | `[]` | npm workspaces to test, one job each. |
| `sources` | `npm.sources` | `list<path>` | every file below `dir` but `node_modules` | The jobs' inputs. |

### Presets for the test frameworks

You seldom write `test_args` yourself. The presets `preset.npm.vitest`,
`preset.npm.node_test`, `preset.npm.jest` and `preset.npm.mocha` set
`test_args` and `test_env` for their framework's JUnit reporter; the
[builtin presets](../reference/builtin-presets.md#npm) reference lists
what each sets. Jest and Mocha need `jest-junit` or
`mocha-junit-reporter` among the package's dependencies.

A test script of your own, for a framework without a preset, can write
its report to the path in `JOLT_JUNIT`.

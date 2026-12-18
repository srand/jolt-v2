# Node.js packages and npm scripts

A configuration can name a node toolchain: one `node` and its `npm`.
`rule.npm.run` runs a script of a package's `package.json` as a cached
job, and `rule.npm.test` runs its tests and publishes their JUnit report.
The package's dependencies come from its `package-lock.json`: Jolt fetches
each tarball itself and checks it against the lock's sha512 integrity, and
`npm ci --offline` installs them from that cache. No job gets network
access.

## A node toolchain in the configuration

The builtin toolchain `node` is the `node` and `npm` on `PATH` (in a
workspace with a [Nix shell](configurations.md), the shell's `PATH`), with
their symbolic links followed. Its version is `node --version` without the
`v`. Name it in the configuration's toolchain list, or define one with a
version in a `*.rules` file of the rules directory:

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

`version = "22"` matches 22.11.0; a machine without a node of that version
fails the build before it starts. The toolchain's identity is its version
and the content of `node`, of npm's package directory and of node's
headers (`include/node`), and, for a node outside the Nix store, of the
shared libraries it loads; for a node of the Nix store, the names of its
store paths.

A toolchain can come from a task instead, with `task = <task>`: the task
exports `export toolchain { kind = "node"  node = "<path>"  npm = "<path>" }`,
where `node` is the program and `npm` npm's package directory (the one with
npm's `package.json` and `bin/npm-cli.js`), relative to the outputs of the
task's jobs. Its identity is the fingerprints of the jobs that produce
them.

A task that uses an npm rule in a configuration that names no node
toolchain is an evaluation error.

## The registry and the lock file

For each package directory (`npm.dir`, the recipe's directory by default)
Jolt runs one `npm.packages` job: it reads `package-lock.json`
(lockfileVersion 2 or 3, which npm 7 and later write) and fetches the
tarball of each package it lists over HTTPS, except the optional packages
whose `os` or `cpu` exclude the configuration's platform (npm's `linux`,
`darwin` or `win32`, and `x64` or `arm64`), which `npm ci` doesn't install
there either. The registry is the client's
`npm_config_registry`, `https://registry.npmjs.org/` if unset; a resolved
URL of `registry.npmjs.org` is fetched from that registry under the same
path, so a mirror works without changing the lock. Credentials for the
registry come from `client.conf` ([Downloads](downloads.md)).

The job fails, naming the package and its version, for a tarball whose
sha512 differs from the lock's, an entry without a sha512 integrity, a
resolved URL outside the registry, a dependency from git, a tarball file,
or a `file:` or `link:` directory outside the package directory. A
directory with `yarn.lock` or `pnpm-lock.yaml` and no `package-lock.json`
fails it: only `package-lock.json` is supported.

Then an `npm.install` job runs `npm ci --offline --no-audit --no-fund
--ignore-scripts` from that cache, with the toolchain's `node` first on
`PATH`. Its inputs are `package.json`, `package-lock.json` and the
`package.json` of each npm workspace. Both jobs are found in the cache
while the lock and the toolchain are unchanged.

`npm.install_scripts = true` runs packages' install scripts, still without
network, with `CC`, `CXX` and `AR` from the configuration's C/C++
toolchain and `npm_config_nodedir` set to node's prefix, so that node-gyp
builds native addons against the toolchain's headers.

## Running a script: rule.npm.run

```jolt
task web {
  use rule.npm.run {
    script  = "build"
    outputs = ["dist/"]
  }
}
```

The `npm.run` job runs `npm run build` in a copy of the package directory
that holds its sources and the installed `node_modules`, and publishes
`outputs` in the artifact `files`; an output the script didn't write, or a
directory it wrote nothing into, fails the job. The sandbox has no
`/usr/bin/env`, so the executables of `node_modules/.bin` that start with
`#!/usr/bin/env node` run with the toolchain's `node`. The rule also provides `files` to the
task's later use lines.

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

A script that isn't in `package.json` fails the job, naming the scripts it
has; a declared output the script didn't write fails it too.

## Running tests: rule.npm.test

```jolt
task web.tests {
  use rule.npm.test {
    use preset.npm.vitest
  }
}
```

One `npm.test` job runs `npm run test -- <test_args>`, or with
`npm.workspaces` one per workspace (`npm run test --workspace <ws> --
<test_args>`). Each job sets `JOLT_JUNIT` to the path where the test
framework must write its JUnit report, and replaces `\${junit}` in
`test_args` and in the values of `test_env` with it. The `npm.report` job
merges the reports into `<task>.xml`, in the artifact `report` and the
session artifact `junit`. A failed test is named in the build's error,
with its workspace; a script that exits with 0 without writing the report
fails the job, saying the framework must be told to write it there.

| Param | Name | Type | Default | Meaning |
| --- | --- | --- | --- | --- |
| `dir` | `npm.dir` | `path` | `"."` | As for `rule.npm.run`. |
| `install_scripts` | `npm.install_scripts` | `bool` | `false` | As for `rule.npm.run`. |
| `script` | `npm.script` | `string` | `"test"` | The script that runs the tests. |
| `test_args` | `npm.test_args` | `list<string>` | `[]` | Appended after `--`. |
| `test_env` | `npm.test_env` | `map<string, string>` | `{}` | Variables of the tests' environment. |
| `workspaces` | `npm.workspaces` | `list<string>` | `[]` | npm workspaces to test, one job each. |
| `sources` | `npm.sources` | `list<path>` | every file below `dir` but `node_modules` | The jobs' inputs. |

The presets `preset.npm.vitest`, `preset.npm.node_test`, `preset.npm.jest`
and `preset.npm.mocha` set `test_args` and `test_env` for their framework's
JUnit reporter ([builtin presets](../reference/builtin-presets.md#npm));
Jest and Mocha need `jest-junit` or `mocha-junit-reporter` among the
package's dependencies. A custom test script can write its report to the
path in `JOLT_JUNIT`.

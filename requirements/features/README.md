# Capabilities

One directory per capability, named with the lower-case capability slug
(`auth/`, `billing/`). Each requirement is a pair of files named by its ID:

```
features/auth/
  AUTH-001.json
  AUTH-001.feature
```

Start from `../templates/requirement.json` and `../templates/scenario.feature`.
Replace every placeholder. Never leave a copied template here unedited: an
agent may read it as a real requirement.

## Capabilities

| Code | Directory | Covers |
| --- | --- | --- |
| CLI | `cli/` | The `jolt` command line: commands, options, exit codes and output |
| DSL | `dsl/` | The recipe language of `jolt.build` files: syntax, types, evaluation and errors |
| ENGINE | `engine/` | Jobs, jobs that create jobs, the job graph and ordering |
| IDENT | `ident/` | Fingerprints: what influences a job's identity and hash |
| EXEC | `exec/` | Running a job's commands locally, including arbitrary commands |
| SANDBOX | `sandbox/` | Enforcing each job's input, output and network rules |
| DIST | `dist/` | Scheduler and workers: distributing jobs and choosing workers |
| CACHE | `cache/` | The local cache and the shared cache server: upload and download |
| CXX | `cxx/` | Builtin C/C++ rules for gcc, clang and msvc |
| SEC | `sec/` | TLS on every connection, and token authentication |
| DOWNLOAD | `download/` | Downloading files pinned by their hash with rule.http.get and rule.http.post |

See `../README.md` for ID rules, the status lifecycle, and verification kinds.

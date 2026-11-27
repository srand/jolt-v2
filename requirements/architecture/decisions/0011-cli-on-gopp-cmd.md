# ADR-0011: Build the jolt command line with go++'s cmd (cobra) and pflag

- **Status:** accepted
- **Date:** 2026-11-27
- **Requirements:** ENGINE-002, ENGINE-003, ENGINE-005, DIST-001, DIST-002, SEC-001, DSL-017

## Context

`jolt` has subcommands (`build`, `fmt`, and later `worker`, `login`,
`token`), each with flags (`--keep-going`, `--check`, `--remote`,
`--priority`, `--config`, ...) and positional arguments (build requests
such as `lib:debug=true@linux-amd64-gcc`, and paths). Until now `main()`
and each command parsed their own arguments by hand, with no help output,
no shell completion and inconsistent error messages.

go++ ships a port of spf13/cobra v1.10.2 as `gopp::cmd`, over a port of
spf13/pflag as `gopp::pflag`. It's what kubectl, gh and hugo use: a tree of
commands with GNU-style flags, `--help` and a `help` command, `--version`,
argument validators, "did you mean" suggestions, and shell completion for
bash, zsh, fish and PowerShell. It is part of the go++ library Jolt already
links (ADR-0001), so it adds no dependency ("go++ first", principles.md).

ENGINE-003 fixes the exit codes: 0 succeeded, 1 failed, 2 for an error
before the build starts (such as an invalid command line), and 130 when
interrupted. cobra's `Execute` returns a single error for both a mistake on
the command line and a command that failed.

## Decision

The `jolt` command line is a `gopp::cmd` command tree, with its flags in
`gopp::pflag`, built by one function `cli::Main` that both `main()` and the
tests call.

- **Commands:** `jolt build [flags] [<request>...]` and
  `jolt fmt [--check] [<file>...]` now, and every later command (`worker`,
  `login`, `token`) in the same tree.
- **Exit codes:** a command records its own exit code (ENGINE-003) and
  returns no error to cobra, so a failed build is not reported as a usage
  mistake. An error cobra returns means the command line itself was
  invalid: an unknown flag or command, or wrong arguments. `jolt` then exits
  with 2, after cobra's error message and the command's usage.
- **Output:** cobra's help and usage go to the command's output streams,
  which tests replace.
- **Completion:** `jolt completion bash|zsh|fish|powershell` comes with
  cobra. Completing build requests from the workspace's task names is
  possible later through `ValidArgsFunction`; it isn't required now.

## Alternatives considered

- **Hand-written parsing (as before):** not chosen. Every command would
  re-implement help, error messages and flag syntax, and there would be no
  completion.
- **go++'s `flag` (Go's standard flag package):** not chosen. It has no
  subcommands, no GNU-style `--flag`/`-f` and no help per command.
- **A C++ library such as CLI11 or cxxopts:** not chosen. A new third-party
  dependency, which "go++ first" rules out when go++ has the same.

## Consequences

- Flags follow GNU conventions: `--keep-going`, `-k` if a short form is
  given, flags anywhere among the arguments, and `--` to end flags. A build
  request can't start with `-`; task names never do (DSL-004).
- `jolt --help`, `jolt build --help` and a `help` command exist without
  further work, and so does `jolt completion`.
- cobra's help and error texts are its own, in English, byte for byte as
  cobra prints them.
- How we'd know it's wrong: cobra's behavior clashes with a requirement, for
  example in how it prints errors or treats arguments. Its options
  (`SilenceErrors`, `SilenceUsage`, `Args` validators, templates) cover most
  such cases; otherwise a command can parse its arguments itself.

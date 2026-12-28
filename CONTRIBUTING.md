# Contributing to Jolt

Jolt is an AI-first project. People decide what Jolt does, in written
requirements, and a coding agent writes the implementation from them. So a
contribution to Jolt is a contribution to its
[requirements](requirements/README.md), not to its code.

| You want to | Do this |
| --- | --- |
| Report a bug or ask a question | Open an [issue](https://github.com/srand/jolt-v2/issues) |
| Suggest a feature, without specifying it | Open an issue |
| Specify a feature, or change how one behaves | Open a pull request that changes `requirements/` |
| Contribute code | Please don't: see below |

## Pull requests with code are not accepted

A pull request may only change files under `requirements/`. One that changes
code, tests, build files or documentation is closed, however good the change
is, and that includes bug fixes. If you have already written a fix or a
prototype, describe what you learned from it in an issue: what goes wrong, how
to reproduce it, and what should happen instead.

The repository owner picks the agent that implements an accepted requirement,
and decides when it does. That agent also writes the tests and the
documentation. An accepted requirement is therefore not a promise of a date.

## Proposing a requirement

For anything large, open an issue first, so that you don't specify something
that is out of scope. The [vision](requirements/product/vision.md) says what
is.

1. **Look for an existing requirement** in
   [`requirements/features/`](requirements/features/README.md). Change it if it
   covers the behavior already, rather than adding a second one.
2. **Write the requirement.** Each one is two files in its capability's
   directory: a record, such as `DSL-001.json`, with the rules, and
   `DSL-001.feature`, with scenarios that show the rules in use. Start from
   [`requirements/templates/`](requirements/templates), and read
   [`requirements/README.md`](requirements/README.md) for the format and the
   IDs.
3. **Set the right status.** A new requirement is a `draft`; only the
   repository owner approves it. When you change an existing requirement, leave
   its status as it is: merging the pull request approves the change.
4. **Run `aint check`** and fix what it reports.
5. **Open the pull request**, with one proposal in it. Say what problem it
   solves and for whom, and list what you are unsure about.

Describe behavior that a user can observe, including what happens when
something fails, and make each rule specific enough to test. Leave out how to
implement it. Don't edit `requirements/verification/traceability.yaml`: it
records what is implemented, and the implementing agent maintains it.

You are welcome to write the requirement with a coding agent of your own. The
repository has a skill for it, `add-requirement`, which Claude Code, Codex and
GitHub Copilot find by themselves. Read the result before you submit it: you
answer for what it says.

## `aint check` must pass

[aint](https://github.com/srand/aint) checks that the requirements are well
formed and consistent with each other. A pull request is not considered until
it passes. The [Requirements](.github/workflows/requirements.yml) action runs
it on every pull request; to run it yourself, download aint from its
[releases](https://github.com/srand/aint/releases), or install it with Go:

```sh
go install github.com/srand/aint@v0.1.1
git submodule update --init    # the requirements refer to files in third_party/go++
aint check
```

Passing the check is necessary, not sufficient. The repository owner decides
whether a proposal fits Jolt, and may ask for changes or decline it.

## Licensing

Jolt is licensed under the [GNU General Public License](LICENSE), as the
[README](README.md#license) states. By submitting a contribution you agree that
it is distributed under that same license, and you confirm that you have the
right to submit it: you wrote it, or its license allows you to contribute it here, and your
employer, if they have a claim to your work, permits it. You keep your
copyright, and there is no contributor license agreement to sign.

This holds for text as much as for code:

- **Don't paste from sources whose license doesn't allow it**, such as another
  tool's documentation, a published standard or proprietary material. Describe
  the behavior in your own words and link to the source.
- **Say where material comes from** if you include something you didn't write,
  and name its license. It must be compatible with the GPLv3, and its copyright
  notices must be kept.
- **The same applies to what an AI tool wrote for you.** You are responsible
  for it as if you had written it yourself.
- **Leave out confidential information**: the repository is public.

A requirement that can only be met with a new third-party library or tool
should say so in the pull request. Whatever Jolt includes or links with must be
GPLv3-compatible: MIT, BSD, Apache-2.0, LGPL and CC0 are, for example, while
GPLv2-only and proprietary code is not
([ADR-0013](requirements/architecture/decisions/0013-license-gplv3.md)). A new
library also needs an architecture decision, which the repository owner makes.

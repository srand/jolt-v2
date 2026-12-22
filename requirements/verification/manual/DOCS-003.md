# DOCS-003: manual check of the tutorial

What the automated check (`scripts/check_tutorial.py`) can't decide was
checked by reading the pages.

- **Who:** Claude (the coding agent that implemented DOCS-003), in the
  session that wrote the pages. Not yet read by a person.
- **When:** 2026-12-22.
- **What was read:** `docs/getting-started.md` and the thirteen pages of
  the section "Language tutorial" in `mkdocs.yml`, as of the commit that
  adds this file, each next to `examples/tutorial/<page>/`.

| Rule | Check | Result |
| --- | --- | --- |
| 1, 2 | Every page works on the one example (the greet library and the hello program); no page starts another example. | Holds. |
| 3 | Each page has a box "The example" at its start that says what the page adds and which files change. | Holds for all 14 pages. |
| 4 | Each feature a page introduces is used by a recipe or `jolt.workspace` of the example where it is first explained, with a command and its output. | Holds for the features the example has a use for. The forms listed under "not introduced in the example" below are explained beside it, marked as rule 8 says. |
| 5 | Each page names its directory and the directory it starts from. | Holds, as code-formatted paths "in the Jolt repository". They aren't hyperlinks: the site has no URL to link the repository's files by. |
| 8 | Recipe text that isn't a file of the example is introduced by a sentence saying that it isn't part of the tutorial workspace; changes made only to show an error are followed by an instruction to undo them. | Holds. |
| 9 | Every heading of the fourteen pages before the change (commit ad6482aa) is still a heading of the same page, except "Reading dependencies in rules: deps" (now "How rules read dependencies: deps"); the text below each was kept or rewritten around the example. | Holds. |

Among the forms not introduced in the example and explained beside it
(rule 8): `use final
preset`, presets of a configuration, builtin presets, abstract tasks,
amending an inherited use block, overriding with `requires`, use blocks and
presets, several classes sharing values, `for each` in a class, tasks that
exist only in some configurations, `export env`, switches in export blocks,
`@exec` and tools, and the functions of the expression page that the
example doesn't call.

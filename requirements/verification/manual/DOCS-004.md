# DOCS-004: manual check of the page on joltpkgs

- **Who:** Claude (the coding agent that wrote the page). Not yet read by a
  person.
- **When:** 2027-01-01, and all of it again the same day, when the page moved
  from joltpkgs 6288348 to 961ade5, whose libdrm and readline have downloads
  that work.
- **With:** the released Jolt 2027.1.0 (linux-amd64), joltpkgs
  961ade5b0c0982c25a93a5d79c1b3c04276cb69a, gcc 15.2.0 and CMake 4.2.3 of
  Ubuntu, outside a Nix shell except where noted.

Repeat the check when the page names another revision of joltpkgs or another
release of Jolt.

| Scenario | Check | Result |
| --- | --- | --- |
| S01 | The three files were extracted from `docs/joltpkgs.md` into an empty directory and built with an empty cache. | Builds; prints `1 + 2 = 3`. |
| S02 | System libraries, C and C++ and the introduction link to the page; "When to use a package" compares the two. | Holds. |
| S03 | `git ls-remote` and `curl ... \| sha256sum` as on the page; the example moved from the archive of joltpkgs 6288348 to that of 961ade5. | Builds and runs. fmt is the same in both revisions, so it came from the cache. |
| S04 | Empty cache, a `PATH` without cmake. | Fails with the page's error; the page has the placeholder `buildhost` for the machine's name. |
| S05 | A library `fmt` of the workspace's own, joltpkgs with `namespace = "pkgs"`. | `app` builds with `pkgs.fmt`; `jolt inspect fmt` shows the workspace's task. |
| S06 | `fmt { shared = true }`. | Builds and runs; `ldd` shows `app/lib/libfmt.so`. |
| S07 | The page links to the README's sections "Ported", "Known to fail" and "What your machine needs", which exist. | Holds; the page has no such lists. |

Also run: joltpkgs as a directory, alone and with its `shell.nix` (rules 5
and 7); the name clash in both forms (rule 9), whose messages the page
quotes; an archive with a wrong SHA-256, an error before the build starts
(rule 5). Rules 1 to 3, 6, 8 and 10 to 12 were checked by reading. The
statement about a cluster's workers (rule 7) was not tried on a cluster.
`mkdocs build --strict` passes.

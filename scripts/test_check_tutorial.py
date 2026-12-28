"""
Tests of scripts/check_tutorial.py, the check of DOCS-003:

    python3 -m unittest discover -s scripts -p 'test_*.py'

Each test writes a small repository: a mkdocs.yml, tutorial pages under
docs/ and their directories under examples/tutorial/. The tests that follow
the tutorial do so with a stand-in for jolt, a shell script.
"""

import contextlib
import io
import os
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check_tutorial as check  # noqa: E402

MKDOCS = """site_name: T
nav:
  - Introduction: index.md
  - Getting started: getting-started.md
  - Language tutorial:
      - Types and values: language/types.md
      - Presets: language/presets.md
  - Reference: reference.md
"""

FENCE = "```"

WORKSPACE = "workspace {\n}\n"
GREET_1 = "task greet {\n  use rule.cxx.library\n}\n"
GREET_2 = "task greet {\n  use rule.cxx.library\n  cxx.std = \"c++20\"\n}\n"
GREET_3 = "task greet {\n  use rule.cxx.library\n  use preset.hello.cxx\n}\n"
PRESET = "preset hello.cxx {\n  cxx.std = \"c++20\"\n}\n"

# A stand-in for jolt: "jolt build" fails with a message when the workspace
# has a file named BROKEN, and prints job lines otherwise.
JOLT = """#!/bin/sh
if [ -e BROKEN ]; then
  echo "greet/jolt.build:2:3: there is no rule named \\"rule.cxx.libary\\""
  echo "build failed: 1 succeeded, 1 failed, 0 cancelled"
  exit 1
fi
echo "succeeded greet@linux cxx.compile b.cpp.o (0.4 s)"
echo "succeeded greet@linux cxx.compile a.cpp.o (0.2 s)"
echo "build succeeded in 0.7 s"
"""


def block(path, text, mark="", lang="jolt"):
    return "**`%s`**%s\n\n%s%s\n%s%s\n" % (path, mark, FENCE, lang, text, FENCE)


def page(title, this, start, body):
    text = "# %s\n\n" % title
    if start:
        text += "This page starts from `examples/tutorial/%s/` " % start
    text += "and leaves the workspace as `examples/tutorial/%s/`.\n\n" % this
    return text + body


class Repo:
    """A repository with the tutorial of three pages, which passes the check."""

    def __init__(self, root):
        self.root = root
        self.write("mkdocs.yml", MKDOCS)
        self.write("docs/getting-started.md", page(
            "Getting started", "getting-started", None,
            block("jolt.workspace", WORKSPACE) + "\n" + block("greet/jolt.build", GREET_1)))
        self.write("docs/language/types.md", page(
            "Types and values", "types", "getting-started",
            "Add a line:\n\n" + block("greet/jolt.build", "  cxx.std = \"c++20\"\n", " (part)")))
        self.write("docs/language/presets.md", page(
            "Presets", "presets", "types",
            block("jolt.build", PRESET) + "\n" + block("greet/jolt.build", GREET_3)))
        self.tree("getting-started", {"jolt.workspace": WORKSPACE, "greet/jolt.build": GREET_1})
        self.tree("types", {"jolt.workspace": WORKSPACE, "greet/jolt.build": GREET_2})
        self.tree("presets", {"jolt.workspace": WORKSPACE, "greet/jolt.build": GREET_3, "jolt.build": PRESET})
        self.jolt = os.path.join(root, "fake-jolt")
        self.write("fake-jolt", JOLT)
        os.chmod(self.jolt, os.stat(self.jolt).st_mode | stat.S_IXUSR)

    def write(self, path, text):
        full = os.path.join(self.root, *path.split("/"))
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", encoding="utf-8") as fh:
            fh.write(text)

    def read(self, path):
        with open(os.path.join(self.root, *path.split("/")), encoding="utf-8") as fh:
            return fh.read()

    def append(self, path, text):
        self.write(path, self.read(path) + text)

    def tree(self, name, files):
        for path, text in files.items():
            self.write("examples/tutorial/%s/%s" % (name, path), text)

    def pages(self):
        return check.nav_pages(self.root)

    def files(self):
        return check.check_files(self.root, self.pages())

    def follow(self, record=False):
        return check.follow(self.root, self.pages(), self.jolt, record)

    def line_of(self, path, text):
        """The 1-based line of the first line of the page that is text."""
        return self.read(path).splitlines().index(text) + 1


class Case(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.repo = Repo(self.tmp.name)

    def assertOne(self, errors, *fragments):
        self.assertEqual(len(errors), 1, errors)
        for fragment in fragments:
            self.assertIn(fragment, errors[0])


class Nav(Case):
    def test_pages_are_getting_started_and_the_section_in_nav_order(self):
        self.assertEqual(self.repo.pages(),
                         ["getting-started.md", "language/types.md", "language/presets.md"])

    def test_stem_is_the_file_name_without_md(self):
        self.assertEqual(check.stem("language/types.md"), "types")
        self.assertEqual(check.stem("getting-started.md"), "getting-started")


class Files(Case):
    def test_S01_each_page_starts_from_the_page_before(self):
        # The workspace the page shows is that of the page before plus the
        # page's changes, and it is its directory.
        self.assertEqual(self.repo.files(), [])

    def test_S01_page_must_name_the_directory_it_starts_from(self):
        text = self.repo.read("docs/language/types.md").replace("`examples/tutorial/getting-started/`", "the last page")
        self.repo.write("docs/language/types.md", text)
        self.assertOne(self.repo.files(), "docs/language/types.md",
                       "doesn't name the directory it starts from, examples/tutorial/getting-started/")

    def test_page_must_name_its_directory(self):
        text = self.repo.read("docs/language/types.md").replace("`examples/tutorial/types/`", "a directory")
        self.repo.write("docs/language/types.md", text)
        self.assertOne(self.repo.files(), "docs/language/types.md",
                       "doesn't name its directory examples/tutorial/types/")

    def test_page_without_directory(self):
        import shutil
        shutil.rmtree(os.path.join(self.repo.root, "examples", "tutorial", "presets"))
        self.assertOne(self.repo.files(), "docs/language/presets.md",
                       "has no directory examples/tutorial/presets/")

    def test_S02_added_file_must_be_shown_whole(self):
        # The preset's recipe is new on the Presets page.
        text = self.repo.read("docs/language/presets.md").replace(block("jolt.build", PRESET), "")
        self.repo.write("docs/language/presets.md", text)
        self.assertOne(self.repo.files(), "docs/language/presets.md", "adds \"jolt.build\"", "without showing it whole")

    def test_changed_line_must_be_shown(self):
        self.repo.tree("types", {"greet/jolt.build": GREET_2.replace("}\n", "  cxx.warnings = \"all\"\n}\n")})
        errors = [e for e in self.repo.files() if e.startswith("docs/language/types.md")]
        self.assertOne(errors, "changes \"greet/jolt.build\"", "without showing the line: cxx.warnings = \"all\"")

    def test_part_must_be_a_run_of_the_files_lines(self):
        text = self.repo.read("docs/language/types.md").replace("  cxx.std = \"c++20\"", "  cxx.std = \"c++23\"")
        self.repo.write("docs/language/types.md", text)
        errors = self.repo.files()
        self.assertTrue(any("the part isn't found in \"greet/jolt.build\" in examples/tutorial/types/" in e
                            for e in errors), errors)

    def test_removed_file_must_be_shown_as_removed(self):
        os.remove(os.path.join(self.repo.root, "examples", "tutorial", "presets", "jolt.workspace"))
        self.assertOne(self.repo.files(), "docs/language/presets.md",
                       "lacks \"jolt.workspace\" of the page before", "doesn't show it as removed")
        self.repo.append("docs/language/presets.md", "\n**`jolt.workspace`** (removed)\n")
        self.assertEqual(self.repo.files(), [])

    def test_file_shown_as_removed_that_is_there(self):
        self.repo.append("docs/language/presets.md", "\n**`jolt.workspace`** (removed)\n")
        self.assertOne(self.repo.files(), "\"jolt.workspace\" is shown as removed, but examples/tutorial/presets/ has it")

    def test_S05_side_text_is_not_part_of_the_workspace(self):
        # Recipe text without a caption illustrates a point: it is no file
        # of the workspace, and the check leaves it alone.
        self.repo.append("docs/language/presets.md",
                         "\nThis recipe isn't part of the tutorial workspace:\n\n%sjolt\ntask other {\n}\n%s\n" % (FENCE, FENCE))
        self.assertEqual(self.repo.files(), [])
        self.assertEqual(self.repo.follow(), [])

    def test_S06_block_that_differs_from_its_file(self):
        shown = GREET_3.replace("use preset.hello.cxx", "use preset.hello.cx")
        text = self.repo.read("docs/language/presets.md").replace(GREET_3, shown)
        self.repo.write("docs/language/presets.md", text)
        # The message names the page, the line of the block and the file.
        fences = [i + 1 for i, l in enumerate(text.splitlines()) if l == FENCE + "jolt"]
        self.assertOne(self.repo.files(),
                       "docs/language/presets.md:%d: the block differs from \"greet/jolt.build\"" % fences[1],
                       "examples/tutorial/presets/", "use preset.hello.cx")

    def test_S06_gate_fails(self):
        text = self.repo.read("docs/language/presets.md").replace("use preset.hello.cxx", "use preset.hello.cx")
        self.repo.write("docs/language/presets.md", text)
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            status = check.main(["--root", self.repo.root])
        self.assertEqual(status, 1)
        self.assertIn("docs/language/presets.md:", err.getvalue())
        self.assertIn("\"greet/jolt.build\"", err.getvalue())
        self.assertIn("(DOCS-003)", err.getvalue())

    def test_caption_without_block(self):
        self.repo.append("docs/language/presets.md", "\n**`greet/jolt.build`**\n\nNo block follows.\n")
        errors = self.repo.files()
        self.assertTrue(any("the caption of \"greet/jolt.build\" isn't followed by a fenced block" in e
                            for e in errors), errors)

    def test_passing_check_writes_the_summary(self):
        out = os.path.join(self.repo.root, "summary.txt")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(check.main(["--root", self.repo.root, "--output", out]), 0)
        with open(out, encoding="utf-8") as fh:
            self.assertEqual(fh.read(), "check_tutorial: 3 pages, one example workspace\n")


class Follow(Case):
    def console(self, *lines):
        return "\n%sconsole\n%s\n%s\n" % (FENCE, "\n".join(lines), FENCE)

    def test_S01_following_the_pages_gives_each_directory(self):
        self.assertEqual(self.repo.follow(), [])

    def test_S03_S04_commands_print_what_the_page_shows(self):
        # Durations differ and the lines of concurrent jobs come in any order.
        self.repo.append("docs/language/types.md", self.console(
            "$ jolt build",
            "succeeded greet@linux cxx.compile a.cpp.o (1.3 s)",
            "succeeded greet@linux cxx.compile b.cpp.o (0.1 s)",
            "build succeeded in 12.5 s",
            "$ cat greet/jolt.build",
            "task greet {",
            "...",
            "}"))
        self.assertEqual(self.repo.follow(), [])

    def test_command_that_prints_something_else(self):
        self.repo.append("docs/language/types.md", self.console(
            "$ jolt build", "succeeded greet@linux cxx.link greet (0.1 s)", "build succeeded in 0.2 s"))
        line = self.repo.line_of("docs/language/types.md", FENCE + "console")
        self.assertOne(self.repo.follow(), "docs/language/types.md:%d: \"jolt build\" in examples/tutorial/types/ prints" % line,
                       "cxx.compile a.cpp.o", "and the page shows", "cxx.link greet")

    def test_record_writes_what_the_commands_print(self):
        self.repo.append("docs/language/types.md", self.console("$ jolt build"))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(self.repo.follow(record=True), [])
        self.assertIn("$ jolt build\nsucceeded greet@linux cxx.compile b.cpp.o (0.4 s)\n",
                      self.repo.read("docs/language/types.md"))
        self.assertEqual(self.repo.follow(), [])

    def test_console_block_that_starts_with_output(self):
        self.repo.append("docs/language/types.md", self.console("build succeeded"))
        self.assertOne(self.repo.follow(), "docs/language/types.md:", "starts with output")

    def test_workspace_after_the_page_differs_from_the_directory(self):
        # The page shows the whole file, and the directory has another line.
        shown = GREET_3.replace("}\n", "  cxx.warnings = \"all\"\n}\n")
        text = self.repo.read("docs/language/presets.md").replace(GREET_3, shown)
        self.repo.write("docs/language/presets.md", text)
        self.assertOne(self.repo.follow(), "docs/language/presets.md: after the page's changes the workspace differs in "
                       "\"greet/jolt.build\", unlike examples/tutorial/presets/")

    def test_S07_directory_that_does_not_build(self):
        self.repo.tree("presets", {"BROKEN": "x\n"})
        self.repo.append("docs/language/presets.md", "\n" + block("BROKEN", "x\n", lang="text"))
        self.assertEqual(self.repo.files(), [])
        # The message names the directory and has Jolt's error message.
        self.assertOne(self.repo.follow(), "docs/language/presets.md: \"jolt build\" fails in examples/tutorial/presets/",
                       "there is no rule named \"rule.cxx.libary\"")

    def test_S07_gate_fails(self):
        self.repo.tree("presets", {"BROKEN": "x\n"})
        self.repo.append("docs/language/presets.md", "\n" + block("BROKEN", "x\n", lang="text"))
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            status = check.main(["--root", self.repo.root, "--jolt", self.repo.jolt])
        self.assertEqual(status, 1)
        self.assertIn("examples/tutorial/presets/", err.getvalue())
        self.assertIn("there is no rule named", err.getvalue())


class Output(unittest.TestCase):
    def test_normalize(self):
        got = check.normalize(["succeeded b (0.4 s)   ", "succeeded a (1 min 9 s)", "at /tmp/x/ws/greet",
                               "fingerprint 0123456789abcdef0123", "build failed: 3 succeeded, 1 failed, 2 cancelled", ""],
                              "/tmp/x/ws")
        self.assertEqual(got, ["succeeded a (N s)", "succeeded b (N s)", "at <workspace>/greet",
                               "fingerprint <hash>", "build failed: N succeeded, N failed, N cancelled"])

    def test_matches_with_any_lines(self):
        self.assertTrue(check.matches(["a", "...", "d"], ["a", "b", "c", "d"]))
        self.assertTrue(check.matches(["a", "...", "d"], ["a", "d"]))
        self.assertTrue(check.matches(["...", "c", "..."], ["a", "b", "c", "d"]))
        self.assertFalse(check.matches(["a", "...", "d"], ["a", "b", "c"]))
        self.assertFalse(check.matches(["a", "b"], ["a", "b", "c"]))


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""
Checks that the tutorial of Jolt's user documentation builds one example
workspace page by page (DOCS-003).

The tutorial is the page "Getting started" and the pages of the section
"Language tutorial" of mkdocs.yml's nav, in that order. The repository holds
the example workspace as each page leaves it in examples/tutorial/<page>/,
where <page> is the page's file name without .md.

What a page shows of the example is marked like this:

    **`greet/jolt.build`**            the next fenced block is the whole file
    **`greet/jolt.build`** (part)     the next fenced block is a run of its lines
    **`greet/old.cpp`** (removed)     the page removes the file; no block

and every fenced block whose language is "console" is a session on the
example: the lines that start with "$ " are commands, the lines after each
are what it prints. A line that is only "..." stands for any lines.

Without --jolt the check reads files only. It fails, naming the page and
the line of the block, when

  - a page of the tutorial has no directory, or doesn't name it (and, after
    the first page, the directory it starts from);
  - a block shown as a file of the example differs from that file in the
    page's directory, or a part isn't found in it;
  - a file that the page's directory adds to, changes in or lacks from the
    directory of the page before isn't shown: an added file whole, a changed
    file whole or with every new line in a part, a missing file as removed.

With --jolt <program> it also follows the tutorial as a reader does, in one
workspace and with one local cache, both new: for each page in order it
makes the changes the page shows, runs the page's console sessions and
compares what they print with the page, apart from durations, fingerprints,
the workspace's path and the order of the lines of jobs, then compares the
workspace with the page's directory and runs "jolt build" in it, which must
succeed. --record rewrites the sessions of the pages with what the commands
printed instead of comparing.

Python 3 standard library only.

Usage:
    python3 scripts/check_tutorial.py                      # files only
    python3 scripts/check_tutorial.py --jolt <jolt>        # and builds and sessions
    python3 scripts/check_tutorial.py --jolt <jolt> --record
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

EXAMPLES = "examples/tutorial"
SECTION = "Language tutorial"
FIRST = "Getting started"

CAPTION = re.compile(r"^\*\*`([^`]+)`\*\*(?: \((part|removed)\))?\s*$")
FENCE = re.compile(r"^(\s*)(```+|~~~+)\s*([A-Za-z0-9_+-]*)\s*$")
DURATION = re.compile(r"\b\d+(?:\.\d+)? (?:ms|s|min|h)\b(?: \d+ (?:s|min)\b)?")
HASH = re.compile(r"\b[0-9a-f]{12,}\b")
COUNT = re.compile(r"\b\d+\b")
JOB_LINE = re.compile(r"^(?:succeeded|failed|cancelled|skipped|cached|running|staging|queued) ")


class Problem(Exception):
    pass


def read(path):
    with open(path, encoding="utf-8") as fh:
        return fh.read()


def nav_pages(root):
    """The tutorial's pages, as paths below docs/, in the nav's order."""
    pages = []
    section = None  # the indentation of the section's line while in it
    for line in read(os.path.join(root, "mkdocs.yml")).splitlines():
        m = re.match(r"^(\s*)- ([^:]+):\s*(\S*)\s*$", line)
        if not m:
            continue
        indent, title, target = len(m.group(1)), m.group(2).strip(), m.group(3)
        if section is not None and indent <= section:
            section = None
        if title == FIRST and target:
            pages.append(target)
        elif title == SECTION and not target:
            section = indent
        elif section is not None and target:
            pages.append(target)
    return pages


def stem(page):
    return os.path.splitext(os.path.basename(page))[0]


class Block:
    def __init__(self, kind, line, path=None, text="", first=0, last=0, indent=""):
        self.kind = kind      # "file", "part", "removed" or "console"
        self.line = line      # the 1-based line of the fence (or of the caption, for removed)
        self.path = path
        self.text = text
        self.first = first    # 0-based index of the first content line
        self.last = last      # 0-based index of the closing fence
        self.indent = indent


def page_blocks(lines):
    """The blocks of a page that show the example, in the page's order."""
    blocks = []
    pending = None  # (path, kind, line) of a caption waiting for its block
    i = 0
    while i < len(lines):
        line = lines[i]
        caption = CAPTION.match(line)
        if caption:
            path, mark = caption.group(1), caption.group(2)
            if mark == "removed":
                blocks.append(Block("removed", i + 1, path))
                pending = None
            else:
                pending = (path, "part" if mark else "file", i + 1)
            i += 1
            continue
        fence = FENCE.match(line)
        if fence:
            indent, ticks, lang = fence.group(1), fence.group(2), fence.group(3)
            j = i + 1
            while j < len(lines) and not (lines[j].strip() == ticks and lines[j].startswith(indent)):
                j += 1
            body = [x[len(indent):] if x.startswith(indent) else x for x in lines[i + 1:j]]
            text = "".join(x + "\n" for x in body)
            if pending:
                blocks.append(Block(pending[1], i + 1, pending[0], text, i + 1, j, indent))
            elif lang == "console":
                blocks.append(Block("console", i + 1, None, text, i + 1, j, indent))
            pending = None
            i = j + 1
            continue
        if pending and line.strip():
            raise Problem("%d: the caption of \"%s\" isn't followed by a fenced block" % (pending[2], pending[0]))
        i += 1
    return blocks


def tree_files(top):
    """The files below top, as /-separated relative paths, without Jolt's output."""
    found = {}
    for base, dirs, files in os.walk(top):
        dirs[:] = sorted(d for d in dirs if d != ".jolt")
        for f in files:
            full = os.path.join(base, f)
            found[os.path.relpath(full, top).replace(os.sep, "/")] = full
    return found


def contains_run(haystack, needle):
    if not needle:
        return True
    for i in range(len(haystack) - len(needle) + 1):
        if haystack[i:i + len(needle)] == needle:
            return True
    return False


def check_files(root, pages):
    """The checks that read files only. Returns the error messages."""
    errors = []
    before = {}
    previous = None
    for page in pages:
        name = "docs/" + page
        directory = "%s/%s/" % (EXAMPLES, stem(page))
        top = os.path.join(root, EXAMPLES, stem(page))
        text = read(os.path.join(root, "docs", page))
        try:
            blocks = page_blocks(text.splitlines())
        except Problem as p:
            errors.append("%s:%s" % (name, p))
            blocks = []
        if not os.path.isdir(top):
            errors.append("%s: the page has no directory %s" % (name, directory))
            previous = page
            continue
        if directory not in text:
            errors.append("%s: the page doesn't name its directory %s" % (name, directory))
        if previous:
            start = "%s/%s/" % (EXAMPLES, stem(previous))
            if start not in text:
                errors.append("%s: the page doesn't name the directory it starts from, %s" % (name, start))
        now = {path: read(full) for path, full in tree_files(top).items()}
        whole, parts, removed = {}, {}, set()
        for b in blocks:
            if b.kind == "removed":
                removed.add(b.path)
                if b.path in now:
                    errors.append("%s:%d: \"%s\" is shown as removed, but %s has it" % (name, b.line, b.path, directory))
            elif b.kind in ("file", "part"):
                if b.path not in now:
                    errors.append("%s:%d: \"%s\" isn't a file of %s" % (name, b.line, b.path, directory))
                elif b.kind == "file":
                    whole[b.path] = b
                    if b.text != now[b.path]:
                        errors.append("%s:%d: the block differs from \"%s\" in %s%s"
                                      % (name, b.line, b.path, directory, first_difference(b.text, now[b.path])))
                else:
                    parts.setdefault(b.path, []).append(b)
                    if not contains_run(now[b.path].splitlines(), b.text.splitlines()):
                        errors.append("%s:%d: the part isn't found in \"%s\" in %s" % (name, b.line, b.path, directory))
        for path in sorted(now):
            if path in whole or before.get(path) == now[path]:
                continue
            if path not in before:
                errors.append("%s: the page adds \"%s\" (%s) without showing it whole" % (name, path, directory))
                continue
            shown = set()
            for b in parts.get(path, []):
                shown.update(b.text.splitlines())
            old = set(before[path].splitlines())
            missing = [x for x in now[path].splitlines() if x not in old and x not in shown and x.strip()]
            if missing:
                errors.append("%s: the page changes \"%s\" (%s) without showing the line: %s"
                              % (name, path, directory, missing[0].strip()))
        for path in sorted(before):
            if path not in now and path not in removed:
                errors.append("%s: %s lacks \"%s\" of the page before, and the page doesn't show it as removed"
                              % (name, directory, path))
        before = now
        previous = page
    return errors


def first_difference(shown, actual):
    a, b = shown.splitlines(), actual.splitlines()
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else None
        y = b[i] if i < len(b) else None
        if x != y:
            if x is None:
                return ": the file has more lines, from \"%s\"" % y
            if y is None:
                return ": the block has more lines, from \"%s\"" % x
            return ": line %d is \"%s\", the file's is \"%s\"" % (i + 1, x, y)
    return ": they differ in the newline at the end"


def sessions(block):
    """The commands of a console block with what each is shown to print."""
    result = []
    for line in block.text.splitlines():
        if line.startswith("$ "):
            result.append((line[2:], []))
        elif result:
            result[-1][1].append(line)
        elif line.strip():
            raise Problem("%d: a console block starts with output, not with a \"$ \" command" % block.line)
    return result


def normalize(lines, workspace):
    out = []
    for line in lines:
        line = line.rstrip()
        if workspace:
            line = line.replace(workspace, "<workspace>")
        line = DURATION.sub("N s", line)
        line = HASH.sub("<hash>", line)
        if line.startswith("build failed"):
            line = COUNT.sub("N", line)  # how many jobs had ended depends on timing
        out.append(line)
    while out and not out[-1]:
        out.pop()
    # The lines of jobs that ran side by side come in any order.
    i = 0
    while i < len(out):
        j = i
        while j < len(out) and JOB_LINE.match(out[j]):
            j += 1
        if j > i:
            out[i:j] = sorted(out[i:j])
            i = j
        else:
            i += 1
    return out


def matches(shown, actual):
    """Whether the actual lines are the shown ones, where "..." is any lines."""
    if "..." not in shown:
        return shown == actual
    k = shown.index("...")
    head, rest = shown[:k], shown[k + 1:]
    if actual[:len(head)] != head:
        return False
    for start in range(len(head), len(actual) + 1):
        if matches(rest, actual[start:]):
            return True
    return False


def run(command, cwd, env):
    p = subprocess.run(["sh", "-c", command], cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode("utf-8", errors="replace").splitlines()


def follow(root, pages, jolt, record, keep=None):
    """Follows the tutorial with the jolt program. Returns the error messages."""
    errors = []
    scratch = keep or tempfile.mkdtemp(prefix="jolt-tutorial-")
    try:
        workspace = os.path.join(scratch, "hello-ws")
        bindir = os.path.join(scratch, "bin")
        for d in (workspace, bindir, os.path.join(scratch, "cache"), os.path.join(scratch, "home")):
            os.makedirs(d, exist_ok=True)
        link = os.path.join(bindir, "jolt")
        if not os.path.lexists(link):
            os.symlink(os.path.abspath(jolt), link)
        env = dict(os.environ)
        # Directories that change while the check runs aren't for a kept
        # toolchain discovery to stamp.
        path = [p for p in env.get("PATH", "").split(os.pathsep) if "rm-guard" not in p]
        env["PATH"] = os.pathsep.join([bindir] + path)
        env["XDG_CACHE_HOME"] = os.path.join(scratch, "cache")
        env.pop("JOLT_TOKEN", None)
        for page in pages:
            name = "docs/" + page
            directory = "%s/%s/" % (EXAMPLES, stem(page))
            top = os.path.join(root, EXAMPLES, stem(page))
            if not os.path.isdir(top):
                continue  # check_files reports it
            page_path = os.path.join(root, "docs", page)
            lines = read(page_path).splitlines()
            try:
                blocks = page_blocks(lines)
            except Problem:
                continue
            rewritten = False
            for b in blocks:
                target = os.path.join(workspace, *(b.path.split("/"))) if b.path else None
                if b.kind == "removed":
                    if os.path.exists(target):
                        os.remove(target)
                elif b.kind == "file":
                    os.makedirs(os.path.dirname(target), exist_ok=True)
                    with open(target, "w", encoding="utf-8") as fh:
                        fh.write(b.text)
                elif b.kind == "part":
                    # A reader puts the part where the page says; the check
                    # takes the file the page ends with.
                    source = os.path.join(top, *(b.path.split("/")))
                    if os.path.exists(source):
                        os.makedirs(os.path.dirname(target), exist_ok=True)
                        shutil.copyfile(source, target)
                else:
                    try:
                        shown = sessions(b)
                    except Problem as p:
                        errors.append("%s:%s" % (name, p))
                        continue
                    printed = []
                    for command, expected in shown:
                        _, actual = run(command, workspace, env)
                        actual = [x.replace(workspace, "<workspace>").rstrip() for x in actual]
                        printed.append((command, actual))
                        if not record and not matches(normalize(expected, None), normalize(actual, None)):
                            errors.append("%s:%d: \"%s\" in %s prints\n%s\nand the page shows\n%s"
                                          % (name, b.line, command, directory,
                                             "\n".join("    " + x for x in actual),
                                             "\n".join("    " + x for x in expected)))
                    if record:
                        b.printed = printed
            if record:
                # From the last block up, so that line numbers stay right.
                for b in reversed(blocks):
                    if b.kind != "console" or not hasattr(b, "printed"):
                        continue
                    shown = sessions(b)
                    new = []
                    for (command, actual), (_, expected) in zip(b.printed, shown):
                        new.append(b.indent + "$ " + command)
                        keep_shown = matches(normalize(expected, None), normalize(actual, None))
                        new.extend(b.indent + x if x else x for x in (expected if keep_shown else actual))
                    if lines[b.first:b.last] != new:
                        lines[b.first:b.last] = new
                        rewritten = True
                if rewritten:
                    with open(page_path, "w", encoding="utf-8") as fh:
                        fh.write("\n".join(lines) + "\n")
                    print("%s: sessions recorded" % name)
            # The reader's workspace is now the page's directory.
            mine = {p: read(f) for p, f in tree_files(workspace).items()}
            theirs = {p: read(f) for p, f in tree_files(top).items()}
            for path in sorted(set(mine) | set(theirs)):
                if mine.get(path) != theirs.get(path):
                    what = "lacks" if path not in mine else "has" if path not in theirs else "differs in"
                    errors.append("%s: after the page's changes the workspace %s \"%s\", unlike %s"
                                  % (name, what, path, directory))
            # The check goes on from the directory itself.
            for path in mine:
                if path not in theirs:
                    os.remove(os.path.join(workspace, *path.split("/")))
            for path, full in tree_files(top).items():
                target = os.path.join(workspace, *path.split("/"))
                os.makedirs(os.path.dirname(target), exist_ok=True)
                shutil.copyfile(full, target)
            status, output = run("jolt build", workspace, env)
            if status != 0:
                errors.append("%s: \"jolt build\" fails in %s:\n%s"
                              % (name, directory, "\n".join("    " + x.replace(workspace, "<workspace>") for x in output)))
    finally:
        if not keep:
            shutil.rmtree(scratch, ignore_errors=True)
    return errors


def main(argv=None):
    parser = argparse.ArgumentParser(description="DOCS-003: the tutorial builds one example workspace page by page.")
    parser.add_argument("--root", default=".", help="the repository's root (default: the current directory)")
    parser.add_argument("--jolt", help="a jolt program: also follow the tutorial with it, building each page's workspace")
    parser.add_argument("--record", action="store_true",
                        help="with --jolt: rewrite the pages' console sessions with what the commands print")
    parser.add_argument("--keep", help="with --jolt: a directory to follow the tutorial in, kept afterwards")
    parser.add_argument("--output", help="a file to write a one-line summary to when the check passes")
    args = parser.parse_args(argv)
    if args.record and not args.jolt:
        parser.error("--record needs --jolt")

    root = os.path.abspath(args.root)
    pages = nav_pages(root)
    if not pages:
        print("mkdocs.yml: no page \"%s\" and no section \"%s\" in the nav" % (FIRST, SECTION), file=sys.stderr)
        return 1
    errors = []
    if args.jolt:
        errors += follow(root, pages, args.jolt, args.record, args.keep)
    errors = check_files(root, pages) + errors
    for e in errors:
        print(e, file=sys.stderr)
    if errors:
        print("check_tutorial: %d error(s) (DOCS-003)" % len(errors), file=sys.stderr)
        return 1
    summary = "check_tutorial: %d pages, one example workspace%s" % (len(pages), ", built and followed" if args.jolt else "")
    print(summary)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(summary + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

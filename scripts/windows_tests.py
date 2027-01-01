#!/usr/bin/env python3
"""Runs Jolt's test program on Windows, each suite in a process of its own.
macos.yml runs it on macOS, with --known and --os.

    python scripts/windows_tests.py jolt.tests.exe --report build/test-report

A suite that crashes, or runs longer than --timeout, then costs its own
results only, and is named. The tests that are known to fail on Windows are
in scripts/windows_known_failures.txt, one "Suite.Test" or "Suite.*" a line,
"#" starting a comment. They run too, and their failures are printed. The
exit code is 1 when a test that isn't listed fails, or when one that is
listed by its full name passes: its line must then be removed, so that the
list only shrinks.

An audited build on macOS fails, and says to build it again, when macOS left
a denial out of its log (SANDBOX-011, docs/macos-port.md). A test that fails
with that message runs again, on its own, up to three times, and its last run
counts.
"""
import argparse
import collections
import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

AGAIN = "macOS didn't log every denial made while it ran; build it again"
TRIES = 3
KNOWN = pathlib.Path(__file__).with_name("windows_known_failures.txt")


def parse_list(text):
    """The tests of --gtest_list_tests by suite, in its order."""
    suites = {}
    suite = None
    for line in text.splitlines():
        name = line.split("#")[0].rstrip()
        if not name:
            continue
        if not name.startswith(" "):
            suite = name if re.fullmatch(r"[\w/]+\.", name) else None
            if suite:
                suites[suite[:-1]] = []
        elif suite:
            suites[suite[:-1]].append(name.strip())
    return {s: t for s, t in suites.items() if t}


def parse_known(text):
    lines = (line.split("#")[0].strip() for line in text.splitlines())
    return {line for line in lines if line}


def shard_of(suites, shard):
    """The suites of shard "<k>/<n>", k from 1: every nth of them, so that
    the shards together run each suite once."""
    k, n = (int(x) for x in shard.split("/"))
    if not 1 <= k <= n:
        raise ValueError(f"no shard {shard}")
    return {s: suites[s] for s in list(suites)[k - 1::n]}


def usable_path(path):
    """PATH without the directory of Git's Unix programs (sh, perl, ...):
    they need the Cygwin runtime's shared objects, which an AppContainer
    can't create, so that none of them starts in a job's sandbox."""
    return ";".join(d for d in path.split(";") if not d.replace("\\", "/").rstrip("/").lower().endswith("/git/usr/bin"))


def is_known(test, known):
    return test in known or test.split(".")[0] + ".*" in known


def parse_report(path):
    """(passed, skipped, failed) of a googletest XML report: two lists of
    names, and the failures' messages by name."""
    passed, skipped, failed = [], [], {}
    for case in ET.parse(path).getroot().iter("testcase"):
        name = case.get("classname") + "." + case.get("name")
        failures = case.findall("failure")
        if failures:
            failed[name] = "\n".join(f.get("message", "") for f in failures)
        elif case.find("skipped") is not None or case.get("result") == "skipped":
            skipped.append(name)
        elif case.get("status") == "run":
            passed.append(name)
    return passed, skipped, failed


def skip_reasons(path):
    """How many tests of a googletest XML report were skipped with each
    message, its first line."""
    reasons = collections.Counter()
    for case in ET.parse(path).getroot().iter("testcase"):
        skip = case.find("skipped")
        if skip is not None:
            lines = [l for l in (skip.get("message") or skip.text or "").strip().splitlines() if l.strip()]
            # googletest puts the file and the line of the skip first.
            reasons[lines[1] if len(lines) > 1 and re.search(r":\d+$", lines[0]) else lines[0] if lines else "no reason"] += 1
    return reasons


def verdict(passed, failed, known):
    """The failures that aren't known, and the known ones that pass."""
    return sorted(t for t in failed if not is_known(t, known)), sorted(t for t in passed if t in known)


def said(text, test):
    """What the log text says between the start of the test and its failure, without control characters."""
    section = re.search(r"\[ RUN\s+\] " + re.escape(test) + r"\r?\n(.*?)\[  FAILED  \] ", text, re.S)
    return re.sub(r"[^\n\x20-\x7e]", "?", section.group(1)).strip()[:4000] if section else ""


def run_suite(program, suite, tests, report, timeout, only="*"):
    """(passed, skipped, failed) of one suite, or of its test only."""
    xml = report / (suite.replace("/", "_") + ".xml")
    log = report / (suite.replace("/", "_") + ".log")
    command = [str(program), "--gtest_filter=" + suite + "." + only, "--gtest_output=xml:" + str(xml)]
    # To a file rather than a pipe, which a process that outlives a killed
    # test program would hold open.
    with open(log, "wb") as out:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
        try:
            process.wait(timeout)
            ended = f"exited with code {process.returncode}"
        except subprocess.TimeoutExpired:
            if os.name == "nt":
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)
            process.kill()
            process.wait()
            ended = f"timed out after {timeout} s"
    if xml.exists():
        try:
            passed, skipped, failed = parse_report(xml)
            if process.returncode != 0 and not failed:
                failed[suite + ".(process)"] = f"every test passed, but the test program {ended}"
            return passed, skipped, failed
        except ET.ParseError:
            pass
    # No report: what the log says of each test that ended.
    text = log.read_text(errors="replace")
    ends = {name: end for end, name in re.findall(r"\[\s+(OK|SKIPPED|FAILED)\s+\] ([\w/]+\.[\w/]+)", text)}
    passed = [t for t, end in ends.items() if end == "OK"]
    skipped = [t for t, end in ends.items() if end == "SKIPPED"]
    failed = {t: said(text, t) or "failed; see " + log.name for t, end in ends.items() if end == "FAILED"}
    started = re.findall(r"\[ RUN\s+\] ([\w/]+\.[\w/]+)", text)
    if started and started[-1] not in ends:
        failed[started[-1]] = f"the test program {ended} in this test"
    else:
        failed[suite + ".(process)"] = f"the test program {ended} without a report"
    for name in tests:
        name = suite + "." + name
        if name not in ends and name not in failed:
            failed[name] = f"not run: the test program {ended} before it"
    return passed, skipped, failed


def run_again(program, failed, known, report, timeout):
    """The tests among failed, and not known to fail, that failed with AGAIN,
    each run again, until it fails otherwise or has run TRIES times more:
    (passed, failed) of these runs."""
    passed, still = [], {}
    names = sorted(t for t, message in failed.items() if AGAIN in message and not is_known(t, known))
    for name in names * TRIES:
        if name in passed or AGAIN not in still.get(name, AGAIN):
            continue
        directory = report / "again" / name.replace("/", "_")
        directory.mkdir(parents=True, exist_ok=True)
        suite, test = name.split(".", 1)
        p, _, f = run_suite(program, suite, [test], directory, timeout, test)
        passed += p
        still.pop(name, None)
        still |= f
        print(f"run again, as an audit asked: {name}: {'passed' if name in p else 'failed'}", flush=True)
    return passed, still


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("program", type=pathlib.Path)
    parser.add_argument("--filter", default="*", help="a googletest filter: only the suites with a test it matches, whole")
    parser.add_argument("--report", type=pathlib.Path, help="the directory of each suite's XML report and log")
    parser.add_argument("--timeout", type=int, default=1500, help="seconds a suite may take")
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2), help="suites run at a time")
    parser.add_argument("--known", type=pathlib.Path, default=KNOWN, help="the list of tests that are known to fail")
    parser.add_argument("--os", default="Windows", help="the name of the OS in the summary")
    parser.add_argument("--shard", default="1/1", help="<k>/<n>: every nth suite, from the kth")
    args = parser.parse_args()
    os.environ["PATH"] = usable_path(os.environ["PATH"])
    program = args.program.resolve()
    report = (args.report or pathlib.Path(tempfile.mkdtemp())).resolve()
    report.mkdir(parents=True, exist_ok=True)
    known = parse_known(args.known.read_text()) if args.known.exists() else set()

    listed = subprocess.run([str(program), "--gtest_list_tests", "--gtest_filter=" + args.filter],
                            capture_output=True, text=True, errors="replace", timeout=300)
    suites = parse_list(listed.stdout)
    if listed.returncode != 0 or not suites:
        sys.exit(f"{program} lists no tests (exit code {listed.returncode}):\n{listed.stdout}{listed.stderr}")

    suites = shard_of(suites, args.shard)
    passed, skipped, failed = [], [], {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        runs = [pool.submit(run_suite, program, s, t, report, args.timeout) for s, t in suites.items()]
        for run in concurrent.futures.as_completed(runs):
            p, s, f = run.result()
            passed += p
            skipped += s
            failed |= f
            for name, message in sorted(f.items()):
                print(f"{'known failure' if is_known(name, known) else 'FAILED'}: {name}\n    " +
                      message.strip().replace("\n", "\n    "), flush=True)

    p, f = run_again(program, failed, known, report, args.timeout)
    failed = {t: m for t, m in failed.items() if t not in p} | f
    passed += p

    new, fixed = verdict(passed, failed, known)
    summary = (f"{len(suites)} suites: {len(passed)} tests passed, {len(skipped)} skipped, "
               f"{len(failed) - len(new)} known failures, {len(new)} failed")
    reasons = collections.Counter()
    for path in report.glob("*.xml"):
        try:
            reasons += skip_reasons(path)
        except ET.ParseError:
            pass
    print("\nSkipped:")
    for reason, count in reasons.most_common(40):
        print(f"{count:6} {reason[:160]}")
    print("\n" + summary)
    for name in new:
        print("FAILED: " + name)
    for name in fixed:
        print(f"PASSED, but listed as failing: remove {name} from scripts/{args.known.name}")
    if path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(path, "a", encoding="utf-8") as out:
            out.write(f"{args.os}: {summary}\n")
    return 1 if new or fixed else 0


if __name__ == "__main__":
    sys.exit(main())

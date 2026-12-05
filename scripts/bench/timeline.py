#!/usr/bin/env python3
"""
Phase timeline of a perf.data recorded with call graphs (bench.py profile):
samples per time bucket, classified by the first matching frame of their
call chain, so that CPU time can be told apart by phase of the build.

    perf script -i perf.data --comm jolt -F time,ip,sym --no-inline | scripts/bench/timeline.py [--bucket 0.25]

Phases (first match from the leaf up wins its innermost named phase):
discover/parse, instantiate (task evaluation), fingerprint (lookups),
index, store/cache, place (fetch into .jolt/out), exec (staging and running
jobs), teardown (~Session), other.
"""

import argparse
import re
import sys
from collections import defaultdict

PHASES = [
    ("teardown", re.compile(r"Session::~Session|RunRequest::~RunRequest|exit")),
    ("place", re.compile(r"placeArtifacts|ExtractFile|copyFile")),
    ("include-records", re.compile(r"IncludeRecord|updateRecords|parseRecords")),
    ("fingerprint", re.compile(r"Session::fingerprintOf|Session::addLookup")),
    ("instantiate", re.compile(r"Session::instantiateOrFail|EvaluateTask|Session::declareJobs")),
    ("index", re.compile(r"WorkspaceIndex::Complete|WorkspaceIndex::AddListing|hashInto")),
    ("discover/parse", re.compile(r"AddDiscovery|Session::addParse|dsl::Parse|discover")),
    ("toolchain", re.compile(r"Toolchain|toolchain")),
    ("exec", re.compile(r"sandbox::|Executor::run|stage")),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bucket", type=float, default=0.25)
    a = ap.parse_args()
    t0 = None
    buckets = defaultdict(lambda: defaultdict(int))
    totals = defaultdict(int)
    cur_t = None
    frames = []

    def flush():
        if cur_t is None:
            return
        phase = "other"
        chain = " ".join(frames)
        for name, rx in PHASES:
            if rx.search(chain):
                phase = name
                break
        b = int((cur_t - t0) / a.bucket)
        buckets[b][phase] += 1
        totals[phase] += 1

    for line in sys.stdin:
        line = line.rstrip("\n")
        if not line:
            continue
        m = re.match(r"^\s*(\d+\.\d+):\s*$", line) or re.match(r"^\s*(\d+\.\d+):", line)
        if m and not line.startswith("\t") and not line.startswith(" " * 8):
            flush()
            cur_t = float(m.group(1))
            if t0 is None:
                t0 = cur_t
            frames = []
            rest = line[m.end():].strip()
            if rest:
                frames.append(rest)
            continue
        frames.append(line.strip())
    flush()
    names = [n for n, _ in PHASES] + ["other"]
    allsum = sum(totals.values()) or 1
    print("total samples by phase:")
    for n in sorted(names, key=lambda n: -totals[n]):
        if totals[n]:
            print("  %-16s %6.1f%%" % (n, 100.0 * totals[n] / allsum))
    print("\ntimeline (%.2f s buckets; samples per phase):" % a.bucket)
    print("  t(s)  " + " ".join("%-11s" % n[:11] for n in names))
    for b in sorted(buckets):
        row = buckets[b]
        print("  %5.2f " % (b * a.bucket) + " ".join("%-11d" % row.get(n, 0) for n in names))


if __name__ == "__main__":
    main()

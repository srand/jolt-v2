#!/usr/bin/env python3
"""
Benchmarks Jolt on the workspaces of scripts/refws/gen.py with hyperfine.

    scripts/bench/bench.py setup   --ws DIR --jolt BIN [--legacy] [--cpus 0-7]
    scripts/bench/bench.py run     --ws DIR [--only a,b] [--cpus 0-7] [--runs N]
    scripts/bench/bench.py profile --ws DIR --scenario NAME [--call-graph fp|dwarf|lbr]
    scripts/bench/bench.py report   --ws DIR --scenario NAME   # perf's text reports, outside the lock
    scripts/bench/bench.py syscalls --ws DIR --scenario NAME
    scripts/bench/bench.py mem      --ws DIR [--only a,b]
    scripts/bench/bench.py list --ws DIR

DIR is the --out of gen.py. setup copies the jolt binary to DIR/bin/jolt (so
that rebuilding a checkout doesn't change it mid-run) and records its
identity, then fills the caches with a cold build of every tree (timed once,
as information). Caches are kept apart from the user's: Jolt's local cache is
DIR/cache/jolt (XDG_CACHE_HOME=DIR/cache), legacy Jolt's DIR/legacy-cache
(JOLT_CONFIG_PATH=DIR/legacy-config).

run writes DIR/results/<UTC time>/: one hyperfine JSON per scenario and
summary.md (mean ± σ, min, max, runs). profile writes perf.data and
self/children reports to DIR/profiles/<scenario>/.

Wrap every invocation in the build lock and a memory-capped scope, so that
the out-of-memory killer stops only the benchmark (a large workspace can take
many GB):
    flock <repo>/.git/jolt-build.lock systemd-run --user --scope -q \
        -p MemoryMax=8G -p MemorySwapMax=0 scripts/bench/bench.py run --ws DIR
Keep DIR on a disk, not on a tmpfs such as /tmp, whose files count as memory.
"""

import argparse
import datetime
import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))


def load_manifest(ws):
    with open(os.path.join(ws, "refws.json")) as f:
        return json.load(f)


def bench_env(ws):
    env = dict(os.environ)
    env["XDG_CACHE_HOME"] = os.path.join(ws, "cache")
    env["JOLT_CONFIG_PATH"] = os.path.join(ws, "legacy-config")
    env.setdefault("TERM", "dumb")
    # Jolt and legacy Jolt print progress to a terminal only; keep output plain.
    env["NO_COLOR"] = "1"
    return env


def jolt_bin(ws):
    return os.path.join(ws, "bin", "jolt")


def legacy_cmd():
    # Legacy Jolt is the Python package in ~/git/jolt (AGENTS.md): python3 -m jolt.
    return "python3 -m jolt"


def append_comment(path):
    """A prepare command that changes a header's content uniquely each run."""
    return "printf '// edit %%s\\n' \"$(date +%%s%%N)\" >> %s" % shlex.quote(path)


def scenarios(ws, m):
    """name -> dict(tree, cmd, prepare, runs, warmup, about)"""
    j = shlex.quote(jolt_bin(ws))
    out = {}
    t = m["trees"]
    if "jolt" in t:
        root = os.path.join(ws, "jolt")
        hot = os.path.join(root, t["jolt"]["hot_header"]["jolt_path"])
        leaf = os.path.join(root, t["jolt"]["leaf_header"]["jolt_path"])
        top = t["jolt"]["top"]
        idx = os.path.join(ws, "cache", "jolt", "indexes")
        out.update({
            "cached": dict(tree="jolt", cmd="%s build" % j, runs=10, warmup=2,
                           about="O1: everything in the local cache, index up to date; task default (no artifacts of its own)"),
            "cached-top": dict(tree="jolt", cmd="%s build %s" % (j, " ".join(top)), runs=5, warmup=1,
                               about="every top-level executable requested: also places their bin artifacts in .jolt/out (ENGINE-004)"),
            "cached-one": dict(tree="jolt", cmd="%s build %s" % (j, top[-1]), runs=10, warmup=2,
                               about="one top-level executable (and what it requires)"),
            "cold-index": dict(tree="jolt", cmd="%s build" % j, runs=3, warmup=1,
                               prepare="rm -rf %s" % shlex.quote(idx),
                               about="cached build after removing the workspace index: every workspace file hashed again"),
            "touch-hot": dict(tree="jolt", cmd="%s build" % j, runs=10, warmup=1,
                              prepare="touch %s" % shlex.quote(hot),
                              about="mtime of the most widely read header changed, content the same"),
            "edit-leaf": dict(tree="jolt", cmd="%s build" % j, runs=10, warmup=1,
                              prepare=append_comment(leaf),
                              about="content of a header one source reads changed: one compile and one link run"),
            "edit-hot": dict(tree="jolt", cmd="%s build" % j, runs=2, warmup=0,
                             prepare=append_comment(hot),
                             about="content of the most widely read header changed: every compile that reads it runs"),
            "list": dict(tree="jolt", cmd="%s list" % j, runs=10, warmup=2,
                         about="parse every recipe (jolt list)"),
            "inspect": dict(tree="jolt", cmd="%s inspect -vv %s" % (j, top[-1]), runs=10, warmup=2,
                            about="evaluate one top-level task instance with fingerprints and lookups (jolt inspect -vv)"),
        })
    if "legacy" in t:
        out["legacy-cached"] = dict(tree="legacy", cmd="%s build default" % legacy_cmd(), runs=3, warmup=1,
                                    about="legacy Jolt, everything in its local cache (O1 comparison)")
        lroot = os.path.join(ws, "legacy")
        lhot = os.path.join(lroot, t["legacy"]["hot_header"]["jolt_path"])
        lleaf = os.path.join(lroot, t["legacy"]["leaf_header"]["jolt_path"])
        out["legacy-edit-leaf"] = dict(tree="legacy", cmd="%s build default" % legacy_cmd(), runs=3, warmup=0,
                                       prepare=append_comment(lleaf),
                                       about="legacy Jolt: content of a header one source reads changed")
        out["legacy-edit-hot"] = dict(tree="legacy", cmd="%s build default" % legacy_cmd(), runs=2, warmup=0,
                                      prepare=append_comment(lhot),
                                      about="legacy Jolt: content of the most widely read header changed")
    for kind in ("cmake", "meson"):
        if kind not in t:
            continue
        root = os.path.join(ws, kind)
        task = t[kind]["task"]
        hot = os.path.join(root, t[kind]["hot_header"]["jolt_path"])
        leaf = os.path.join(root, t[kind]["leaf_header"]["jolt_path"])
        out.update({
            "%s-cached" % kind: dict(tree=kind, cmd="%s build %s" % (j, task), runs=10, warmup=2,
                                     about="Ninja import, everything in the local cache"),
            "%s-touch-hot" % kind: dict(tree=kind, cmd="%s build %s" % (j, task), runs=5, warmup=1,
                                        prepare="touch %s" % shlex.quote(hot),
                                        about="mtime of the most widely read header changed"),
            "%s-edit-leaf" % kind: dict(tree=kind, cmd="%s build %s" % (j, task), runs=5, warmup=1,
                                        prepare=append_comment(leaf),
                                        about="content of a header one source reads changed (configure, import and install rerun)"),
        })
    return out


def taskset(cpus):
    return ["taskset", "-c", cpus] if cpus else []


def cmd_setup(a):
    ws = os.path.abspath(a.ws)
    m = load_manifest(ws)
    os.makedirs(os.path.join(ws, "bin"), exist_ok=True)
    dst = jolt_bin(ws)
    shutil.copy2(a.jolt, dst)
    h = hashlib.sha256()
    with open(dst, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    info = {"source": os.path.abspath(a.jolt), "sha256": h.hexdigest(), "commit": a.commit,
            "copied": datetime.datetime.now(datetime.timezone.utc).isoformat()}
    with open(os.path.join(ws, "bin", "jolt.json"), "w") as f:
        json.dump(info, f, indent=2)
    os.makedirs(os.path.join(ws, "legacy-config"), exist_ok=True)
    with open(os.path.join(ws, "legacy-config", "config"), "w") as f:
        f.write("[jolt]\ncachedir = %s\n" % os.path.join(ws, "legacy-cache"))
    open(os.path.join(ws, "legacy-config", "user"), "a").close()
    env = bench_env(ws)
    prime = []
    # The binary that fills the caches: the benchmarked one, or --prime-jolt
    # (one with the same fingerprints, such as a build that skips work that
    # makes a cold build of a large workspace slow).
    pj = os.path.abspath(a.prime_jolt) if a.prime_jolt else dst
    if "jolt" in m["trees"]:
        prime.append(("jolt", [pj, "build", "-j", str(a.jobs)]))
    for kind in ("cmake", "meson"):
        if kind in m["trees"]:
            prime.append((kind, [pj, "build", "-j", str(a.jobs), m["trees"][kind]["task"]]))
    if a.legacy and "legacy" in m["trees"]:
        prime.append(("legacy", ["python3", "-m", "jolt", "build", "-j", str(a.jobs), "default"]))
    log = {}
    for tree, cmd in prime:
        if a.only and tree not in a.only.split(","):
            continue
        cwd = os.path.join(ws, m["trees"][tree]["root"])
        t0 = time.monotonic()
        with open(os.path.join(ws, "prime-%s.log" % tree), "w") as lf:
            rc = subprocess.call(taskset(a.cpus) + cmd, cwd=cwd, env=env, stdout=lf, stderr=subprocess.STDOUT)
        dt = time.monotonic() - t0
        log[tree] = {"cmd": cmd, "exit": rc, "seconds": round(dt, 1)}
        print("prime %-7s exit %d in %.1f s" % (tree, rc, dt), flush=True)
    with open(os.path.join(ws, "prime.json"), "w") as f:
        json.dump(log, f, indent=2)
    return 0 if all(v["exit"] == 0 for v in log.values()) else 1


def cmd_run(a):
    ws = os.path.abspath(a.ws)
    m = load_manifest(ws)
    sc = scenarios(ws, m)
    names = a.only.split(",") if a.only else list(sc)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    outdir = os.path.join(ws, "results", stamp + (("-" + a.tag) if a.tag else ""))
    os.makedirs(outdir)
    env = bench_env(ws)
    rows = []
    for name in names:
        s = sc[name]
        cwd = os.path.join(ws, m["trees"][s["tree"]]["root"])
        runs = a.runs or s["runs"]
        warm = s["warmup"] if a.warmup is None else a.warmup
        js = os.path.join(outdir, name + ".json")
        hf = taskset(a.cpus) + ["hyperfine", "--style", "basic", "--runs", str(runs), "--warmup", str(warm),
                                "--export-json", js, "--command-name", name]
        if s.get("prepare"):
            hf += ["--prepare", s["prepare"]]
        hf += ["--", s["cmd"]]
        print("== %s: %s" % (name, s["about"]), flush=True)
        rc = subprocess.call(hf, cwd=cwd, env=env)
        if rc != 0:
            rows.append((name, None, s))
            print("   failed (exit %d)" % rc, flush=True)
            continue
        with open(js) as f:
            r = json.load(f)["results"][0]
        rows.append((name, r, s))
    with open(os.path.join(ws, "bin", "jolt.json")) as f:
        binfo = json.load(f)
    lines = ["# Benchmark %s" % stamp, "",
             "- jolt: %s (sha256 %s, commit %s)" % (binfo["source"], binfo["sha256"][:16], binfo.get("commit")),
             "- CPUs: %s" % (("taskset -c " + a.cpus) if a.cpus else "all %d" % os.cpu_count()),
             "- workspace: %s" % ws, "",
             "| Scenario | Mean ± σ (s) | Min (s) | Max (s) | User (s) | System (s) | Runs | What |",
             "| --- | --- | --- | --- | --- | --- | --- | --- |"]
    for name, r, s in rows:
        if r is None:
            lines.append("| %s | failed | | | | | | %s |" % (name, s["about"]))
            continue
        lines.append("| %s | %.3f ± %.3f | %.3f | %.3f | %.3f | %.3f | %d | %s |" % (
            name, r["mean"], r["stddev"] or 0.0, r["min"], r["max"], r["user"], r["system"],
            len(r["times"]), s["about"]))
    with open(os.path.join(outdir, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    print("\nresults in", outdir)
    return 0 if all(r is not None for _, r, _ in rows) else 1


def cmd_profile(a):
    ws = os.path.abspath(a.ws)
    m = load_manifest(ws)
    s = scenarios(ws, m)[a.scenario]
    cwd = os.path.join(ws, m["trees"][s["tree"]]["root"])
    outdir = os.path.join(ws, "profiles", a.scenario + (("-" + a.tag) if a.tag else ""))
    os.makedirs(outdir, exist_ok=True)
    env = bench_env(ws)
    for _ in range(a.warmup):
        if s.get("prepare"):
            subprocess.check_call(s["prepare"], shell=True, cwd=cwd, env=env)
        subprocess.check_call(s["cmd"], shell=True, cwd=cwd, env=env,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if s.get("prepare"):
        subprocess.check_call(s["prepare"], shell=True, cwd=cwd, env=env)
    data = os.path.join(outdir, "perf.data")
    cg = {"fp": ["--call-graph", "fp"], "dwarf": ["--call-graph", "dwarf,32768"],
          "lbr": ["--call-graph", "lbr"], "none": []}[a.call_graph]
    rec = taskset(a.cpus) + ["perf", "record", "-F", str(a.freq), "-o", data] + cg + ["--"] + shlex.split(s["cmd"])
    t0 = time.monotonic()
    rc = subprocess.call(rec, cwd=cwd, env=env, stdout=open(os.path.join(outdir, "run.log"), "w"),
                         stderr=subprocess.STDOUT)
    print("recorded in %.1f s, exit %d" % (time.monotonic() - t0, rc))
    if a.report:
        write_reports(data, outdir, a.comm, a.raw)
    return rc


def write_reports(data, outdir, comm=None, raw=False):
    """perf report's text reports of perf.data. Slow on a large binary (minutes
    each): run them outside the build lock (bench.py report)."""
    comm = ["--comm", comm] if comm else []
    reports = {
        "self.txt": ["--no-children", "--sort", "symbol"],
        "children.txt": ["--children", "--sort", "symbol"],
        "dso.txt": ["--no-children", "--sort", "comm,dso"],
    }
    for fn, opts in reports.items():
        with open(os.path.join(outdir, fn), "w") as f:
            subprocess.call(["perf", "report", "-i", data, "--stdio", "--no-demangle" if raw else "--demangle",
                             "-g", "none", "--percent-limit", "0.3"] + comm + opts,
                            stdout=f, stderr=subprocess.DEVNULL)
    print("reports in", outdir)


def cmd_report(a):
    outdir = os.path.join(os.path.abspath(a.ws), "profiles", a.scenario + (("-" + a.tag) if a.tag else ""))
    write_reports(os.path.join(outdir, "perf.data"), outdir, a.comm, a.raw)
    return 0


def cmd_syscalls(a):
    """strace -f -c of one run of a scenario: syscall counts and time."""
    ws = os.path.abspath(a.ws)
    m = load_manifest(ws)
    s = scenarios(ws, m)[a.scenario]
    cwd = os.path.join(ws, m["trees"][s["tree"]]["root"])
    outdir = os.path.join(ws, "profiles", a.scenario + (("-" + a.tag) if a.tag else ""))
    os.makedirs(outdir, exist_ok=True)
    env = bench_env(ws)
    if s.get("prepare"):
        subprocess.check_call(s["prepare"], shell=True, cwd=cwd, env=env)
    out = os.path.join(outdir, "strace.txt")
    rc = subprocess.call(["strace", "-f", "-c", "-S", "calls", "-o", out, "--"] + shlex.split(s["cmd"]), cwd=cwd, env=env,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    with open(out) as f:
        print(f.read())
    return rc


def cmd_mem(a):
    """Peak RSS (GNU time's maximum resident set size) of one run of each scenario."""
    ws = os.path.abspath(a.ws)
    m = load_manifest(ws)
    sc = scenarios(ws, m)
    env = bench_env(ws)
    rows = []
    for name in (a.only.split(",") if a.only else list(sc)):
        s = sc[name]
        cwd = os.path.join(ws, m["trees"][s["tree"]]["root"])
        if s.get("prepare"):
            subprocess.check_call(s["prepare"], shell=True, cwd=cwd, env=env)
        out = subprocess.run(["/usr/bin/time", "-f", "MEM %M %e %U %S"] + shlex.split(s["cmd"]), cwd=cwd, env=env,
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        line = [l for l in out.stderr.splitlines() if l.startswith("MEM ")]
        if out.returncode != 0 or not line:
            rows.append("| %s | failed (exit %d) | | |" % (name, out.returncode))
            continue
        kb, e, u, sy = line[-1].split()[1:]
        rows.append("| %s | %.0f | %s | %s + %s |" % (name, int(kb) / 1024, e, u, sy))
    text = "| Scenario | Peak RSS (MiB) | Wall (s) | User + system (s) |\n| --- | --- | --- | --- |\n" + "\n".join(rows) + "\n"
    print(text)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("setup")
    p.add_argument("--ws", required=True)
    p.add_argument("--jolt", required=True, help="the jolt binary to benchmark; copied")
    p.add_argument("--prime-jolt", default=None, help="the jolt binary that fills the caches (default: --jolt)")
    p.add_argument("--commit", default=None, help="the commit the binary was built from")
    p.add_argument("--legacy", action="store_true", help="also prime legacy Jolt (slow)")
    p.add_argument("--jobs", type=int, default=6, help="-j of the priming builds")
    p.add_argument("--only", default=None, help="prime only these trees: jolt,cmake,meson,legacy")
    p.add_argument("--cpus", default=None)
    p = sub.add_parser("run")
    p.add_argument("--ws", required=True)
    p.add_argument("--only", default=None)
    p.add_argument("--cpus", default=None, help="taskset CPU list, e.g. 0-7")
    p.add_argument("--runs", type=int, default=None)
    p.add_argument("--warmup", type=int, default=None)
    p.add_argument("--tag", default=None)
    p = sub.add_parser("profile")
    p.add_argument("--ws", required=True)
    p.add_argument("--scenario", required=True)
    p.add_argument("--call-graph", default="fp", choices=["fp", "dwarf", "lbr", "none"])
    p.add_argument("--freq", type=int, default=2999)
    p.add_argument("--warmup", type=int, default=1)
    p.add_argument("--cpus", default=None)
    p.add_argument("--comm", default=None, help="restrict reports to this command name, e.g. jolt")
    p.add_argument("--raw", action="store_true", help="don't demangle")
    p.add_argument("--tag", default=None)
    p.add_argument("--report", action="store_true", help="also write the text reports (slow; see report)")
    p = sub.add_parser("report")
    p.add_argument("--ws", required=True)
    p.add_argument("--scenario", required=True)
    p.add_argument("--comm", default="jolt")
    p.add_argument("--raw", action="store_true")
    p.add_argument("--tag", default=None)
    p = sub.add_parser("syscalls")
    p.add_argument("--ws", required=True)
    p.add_argument("--scenario", required=True)
    p.add_argument("--tag", default=None)
    p = sub.add_parser("mem")
    p.add_argument("--ws", required=True)
    p.add_argument("--only", default=None)
    p = sub.add_parser("list")
    p.add_argument("--ws", default=None)
    a = ap.parse_args()
    if a.cmd == "list":
        if a.ws:
            for k, v in scenarios(os.path.abspath(a.ws), load_manifest(os.path.abspath(a.ws))).items():
                print("%-18s %s" % (k, v["about"]))
        return 0
    return {"setup": cmd_setup, "run": cmd_run, "profile": cmd_profile, "syscalls": cmd_syscalls, "mem": cmd_mem, "report": cmd_report}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())

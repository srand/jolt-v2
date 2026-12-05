#!/usr/bin/env python3
"""
Generates the reference workspace of requirements/product/vision.md (O1) and
the large CMake and Meson projects used to measure Jolt at scale.

Deterministic: the same arguments and seed give byte-identical trees.
Python 3 standard library only.

    scripts/refws/gen.py --out /var/tmp/refws                 # everything, full size
    scripts/refws/gen.py --out /var/tmp/refws-10 --scale 0.1  # 1/10 of the recipes, sources, headers
    scripts/refws/gen.py --out DIR --kinds jolt,legacy        # only some trees

Trees written below --out:

  jolt/     the reference workspace for Jolt: one jolt.build per recipe
            (rule.cxx.library, rule.cxx.executable at the top level), a
            root jolt.build whose task `default` requires every top-level
            executable.
  legacy/   the same sources with legacy Jolt recipes (Python, one lib.jolt
            per recipe, included from the root build.jolt), task `default`.
  cmake/    a Jolt workspace with one rule.cmake task, `bigcmake`, over a
            CMake project of --cmake-targets static libraries (one
            subdirectory each) and executables, built in rule.cmake's
            default Ninja-import mode (CMAKE-002).
  meson/    the same for rule.meson, task `bigmeson` (MESON-002).
  refws.json  what was generated: the knobs, statistics, and the files the
            benchmark edits (a widely included header, a leaf header).

C++ model. Each module (recipe or CMake/Meson target) M has headers
include/M/hNN.h and sources src/sNN.cpp. Header k includes its own headers
k//2 and k//3 (a small tree), and every --cross-every-th header includes one
header of one of M's direct dependencies, so header reads chain through the
dependency graph as in real code. Source k includes three of M's own headers
and two headers of direct dependencies, defines the functions those own
headers declare, and calls into the dependencies, so that links resolve
through every archive. Headers have #pragma once and no standard library
includes: compiles are fast, and the time measured is Jolt's.
"""

import argparse
import json
import os
import random
import sys


# --------------------------------------------------------------------------
# The module graph


class Module:
    __slots__ = ("idx", "name", "level", "pos", "deps", "nheaders", "nsources",
                 "exe", "hdr_includes", "src_includes", "src_calls", "dir")

    def __init__(self, idx, name, level, pos, nheaders, nsources, exe):
        self.idx = idx
        self.name = name
        self.level = level
        self.pos = pos
        self.deps = []
        self.nheaders = nheaders
        self.nsources = nsources
        self.exe = exe
        self.hdr_includes = []   # per header: list of (module, header index)
        self.src_includes = []   # per source: list of (module, header index)
        self.src_calls = []      # per source: list of (module, header index) called
        self.dir = None


def split_evenly(total, parts, minimum):
    """Splits total into parts integers, each at least minimum, deterministic."""
    base = max(minimum, total // parts)
    counts = [base] * parts
    rest = total - base * parts
    i = 0
    while rest > 0:
        counts[i % parts] += 1
        rest -= 1
        i += 1
    return counts


def build_graph(rng, prefix, count, depth, total_sources, total_headers, ndeps, window,
                cross_every, exe_top):
    """Creates count modules on depth levels (0 = leaves) with dependencies
    on lower levels: one on the level just below (so the longest chain has
    depth levels), the rest on the three levels below, near the module's
    position, so that the transitive closure stays bounded."""
    levels = split_evenly(count, depth, 1)
    sources = split_evenly(total_sources, count, 1)
    headers = split_evenly(total_headers, count, 1)
    width = len(str(count - 1)) if count > 1 else 1
    width = max(width, 4)
    mods = []
    by_level = []
    idx = 0
    for lvl, n in enumerate(levels):
        row = []
        for j in range(n):
            name = "%s%0*d" % (prefix, width, idx)
            m = Module(idx, name, lvl, (j + 0.5) / n, headers[idx], sources[idx],
                       exe_top and lvl == depth - 1)
            mods.append(m)
            row.append(m)
            idx += 1
        by_level.append(row)

    def near(row, pos, exclude):
        # Candidates within the window around pos (wrapping), else the nearest.
        n = len(row)
        cands = [m for m in row if m not in exclude and
                 min(abs(m.pos - pos), 1 - abs(m.pos - pos)) <= window]
        if not cands:
            cands = sorted((m for m in row if m not in exclude),
                           key=lambda m: min(abs(m.pos - pos), 1 - abs(m.pos - pos)))[:1]
        return cands

    for m in mods:
        if m.level == 0:
            continue
        chosen = []
        first = near(by_level[m.level - 1], m.pos, chosen)
        chosen.append(rng.choice(first))
        tries = 0
        while len(chosen) < ndeps and tries < 50:
            tries += 1
            lvl = rng.randint(max(0, m.level - 3), m.level - 1)
            cands = near(by_level[lvl], m.pos, chosen)
            if cands:
                chosen.append(rng.choice(cands))
        m.deps = sorted(chosen, key=lambda d: d.idx)

    # Includes.
    for m in mods:
        for k in range(m.nheaders):
            inc = set()
            if k > 0:
                inc.add((m, k // 2))
                if k // 3 != k // 2:
                    inc.add((m, k // 3))
            if m.deps and cross_every > 0 and k % cross_every == 0:
                d = rng.choice(m.deps)
                inc.add((d, rng.randrange(d.nheaders)))
            m.hdr_includes.append(sorted(inc, key=lambda t: (t[0].idx, t[1])))
        for s in range(m.nsources):
            own = [h for h in range(m.nheaders) if h % m.nsources == s] or [s % m.nheaders]
            inc = [(m, h) for h in own]
            calls = []
            if m.deps:
                for _ in range(2):
                    d = rng.choice(m.deps)
                    h = rng.randrange(d.nheaders)
                    inc.append((d, h))
                    calls.append((d, h))
            m.src_includes.append(sorted(set(inc), key=lambda t: (t[0].idx, t[1])))
            m.src_calls.append(calls)
    return mods, by_level


def closure_stats(mods):
    """Transitive dependencies per module and headers read per source."""
    trans = {}
    for m in mods:  # modules are in level order: deps first
        s = set()
        for d in m.deps:
            s.add(d.idx)
            s |= trans[d.idx]
        trans[m.idx] = s
    # Headers reachable from each header (memoised DFS, includes form a DAG
    # because own includes go to lower indices and cross includes to lower
    # levels).
    reach = {}

    def hreach(m, k):
        key = (m.idx, k)
        r = reach.get(key)
        if r is not None:
            return r
        r = {key}
        for (dm, dk) in m.hdr_includes[k]:
            r = r | hreach(dm, dk)
        reach[key] = frozenset(r)
        return reach[key]

    sys.setrecursionlimit(100000)
    per_source = []
    readers = {}
    for m in mods:
        for s in range(m.nsources):
            r = set()
            for (dm, dk) in m.src_includes[s]:
                r |= hreach(dm, dk)
            per_source.append(len(r))
            for key in r:
                readers[key] = readers.get(key, 0) + 1
    # The candidate headers of each compile (IDENT-002): its task's own
    # headers and those of every task it depends on, transitively.
    cand = [m.nheaders + sum(mods[d].nheaders for d in trans[m.idx]) for m in mods]
    cand_total = sum(c * m.nsources for c, m in zip(cand, mods))
    csz = sorted(cand)
    tsz = sorted(len(v) for v in trans.values())
    per_source.sort()

    def pct(v, p):
        return v[min(len(v) - 1, int(len(v) * p))] if v else 0

    return {
        "transitive_deps": {"median": pct(tsz, 0.5), "p90": pct(tsz, 0.9), "max": tsz[-1] if tsz else 0},
        "candidate_headers_per_compile": {"median": pct(csz, 0.5), "p90": pct(csz, 0.9), "max": csz[-1] if csz else 0},
        "candidate_headers_total": cand_total,
        "headers_read_per_source": {"median": pct(per_source, 0.5), "p90": pct(per_source, 0.9),
                                    "max": per_source[-1] if per_source else 0,
                                    "mean": round(sum(per_source) / max(1, len(per_source)), 1)},
    }, readers, trans


# --------------------------------------------------------------------------
# C++ files


def hname(m, k):
    return "%s/h%02d.h" % (m.name, k)


def header_text(m, k):
    lines = ["#pragma once"]
    for (dm, dk) in m.hdr_includes[k]:
        lines.append('#include "%s"' % hname(dm, dk))
    lines += [
        "",
        "namespace %s {" % m.name,
        "int h%02d(int x);" % k,
        "inline int h%02d_inline(int x) { return x * %d + %d; }" % (k, k + 1, m.idx % 97),
        "struct S%02d {" % k,
        "  int a = %d;" % k,
        "  int b = %d;" % (m.idx % 1000),
        "  int sum() const { return a + b + h%02d_inline(a); }" % k,
        "};",
        "}  // namespace %s" % m.name,
        "",
    ]
    return "\n".join(lines)


def source_text(m, s, with_main):
    lines = []
    for (dm, dk) in m.src_includes[s]:
        lines.append('#include "%s"' % hname(dm, dk))
    lines.append("")
    own = [h for h in range(m.nheaders) if h % m.nsources == s]
    calls = m.src_calls[s]
    for i, h in enumerate(own):
        if calls:
            cm, ck = calls[i % len(calls)]
            call = " + %s::h%02d(x - 1)" % (cm.name, ck)
        else:
            call = ""
        lines += [
            "int %s::h%02d(int x) {" % (m.name, h),
            "  %s::S%02d s;" % (m.name, h),
            "  if (x <= 0) return s.sum();",
            "  return s.sum() + x%s;" % call,
            "}",
            "",
        ]
    if not own and calls:
        cm, ck = calls[0]
        lines += ["int %s_s%02d_anchor(int x) { return %s::h%02d(x); }" % (m.name, s, cm.name, ck), ""]
    if with_main:
        lines += ["int main(int argc, char**) {",
                  "  return %s::h00(argc) == 12345 ? 1 : 0;" % m.name,
                  "}", ""]
    return "\n".join(lines)


STATS_ONLY = False  # --stats-only: count, write nothing


def write(path, text, stats):
    if STATS_ONLY:
        stats["written"] += 1
        return
    os.makedirs(os.path.dirname(path), exist_ok=True)
    data = text.encode()
    try:
        with open(path, "rb") as f:
            if f.read() == data:
                stats["unchanged"] += 1
                return
    except FileNotFoundError:
        pass
    with open(path, "wb") as f:
        f.write(data)
    stats["written"] += 1


def write_cxx(root, m, stats, srcdir="src", incdir="include"):
    for k in range(m.nheaders):
        write(os.path.join(root, incdir, hname(m, k)), header_text(m, k), stats)
    for s in range(m.nsources):
        write(os.path.join(root, srcdir, "s%02d.cpp" % s), source_text(m, s, m.exe and s == 0), stats)


# --------------------------------------------------------------------------
# Jolt reference workspace


JOLT_WORKSPACE = """\
# The reference workspace of requirements/product/vision.md (O1), generated
# by scripts/refws/gen.py. Do not edit.
workspace {
  default_config = linux-amd64-gcc
}

config linux-amd64-gcc {
  os        = "linux"
  arch      = "amd64"
  toolchain = "gcc"
}
"""


def jolt_recipe(m):
    rule = "rule.cxx.executable" if m.exe else "rule.cxx.library"
    fields = []
    if m.deps:
        fields.append(("requires", "[%s]" % ", ".join(d.name for d in m.deps)))
    fields.append(("cxx.sources", 'glob("src/*.cpp")'))
    fields.append(("cxx.headers", 'glob("include/**/*.h")'))
    if m.exe:
        fields.append(("cxx.incpaths", '["include"]'))
    # jolt fmt's canonical form (DSL-017): the = of consecutive fields aligned.
    w = max(len(k) for k, _ in fields)
    lines = ["task %s {" % m.name, "  use %s" % rule]
    lines += ["  %-*s = %s" % (w, k, v) for k, v in fields]
    if not m.exe:
        lines.append('  export headers { incpaths = ["include"] }')
    lines.append("}")
    return "\n".join(lines) + "\n"


def gen_jolt(out, mods, by_level, stats):
    root = os.path.join(out, "jolt")
    write(os.path.join(root, "jolt.workspace"), JOLT_WORKSPACE, stats)
    for m in mods:
        m.dir = "libs/L%02d/%s" % (m.level, m.name)
        d = os.path.join(root, m.dir)
        write(os.path.join(d, "jolt.build"), jolt_recipe(m), stats)
        write_cxx(d, m, stats)
    top = [m for m in mods if m.exe] or by_level[-1]
    write(os.path.join(root, "jolt.build"),
          "# Every top-level executable: jolt build builds the whole workspace.\n"
          "task default {\n  requires = [%s]\n}\n" % ", ".join(m.name for m in top), stats)
    return root


# --------------------------------------------------------------------------
# Legacy Jolt workspace


def legacy_recipe(m):
    cls = "CXXExecutable" if m.exe else "CXXLibrary"
    lines = [
        "from jolt.plugins.ninja import %s" % cls,
        "",
        "",
        "class %s(%s):" % (m.name.capitalize(), cls),
        '    name = "%s"' % m.name,
    ]
    if m.deps:
        lines.append("    requires = [%s]" % ", ".join('"%s"' % d.name for d in m.deps))
    lines += [
        '    incpaths = ["include"]',
        # Headers in sources: their content influences the task's identity,
        # as cxx.headers does in Jolt (legacy Jolt's idiom, as build.jolt's
        # Blake3 does).
        '    sources = ["src/*.cpp", "include/%s/*.h"]' % m.name,
    ]
    if not m.exe:
        lines += [
            "",
            "    def publish(self, artifact, tools):",
            "        super().publish(artifact, tools)",
            '        artifact.collect("%s/*.h", "include/", cwd="include")' % m.name,
            '        artifact.cxxinfo.incpaths.append("include")',
        ]
    return "\n".join(lines) + "\n"


def gen_legacy(out, mods, by_level, stats):
    root = os.path.join(out, "legacy")
    inc = ['"""The reference workspace for legacy Jolt, generated by scripts/refws/gen.py."""',
           "", "from jolt import include", "from jolt import Task", ""]
    for m in mods:
        d = "libs/L%02d/%s" % (m.level, m.name)
        write(os.path.join(root, d, "lib.jolt"), legacy_recipe(m), stats)
        write_cxx(os.path.join(root, d), m, stats)
        inc.append('include("%s/lib.jolt", joltdir="%s")' % (d, d))
    top = [m for m in mods if m.exe] or by_level[-1]
    inc += ["", "", "class Default(Task):", '    name = "default"',
            "    requires = [%s]" % ", ".join('"%s"' % m.name for m in top), ""]
    write(os.path.join(root, "build.jolt"), "\n".join(inc), stats)
    return root


# --------------------------------------------------------------------------
# CMake and Meson projects


def gen_cmake(out, mods, by_level, stats):
    root = os.path.join(out, "cmake")
    write(os.path.join(root, "jolt.workspace"), JOLT_WORKSPACE, stats)
    proj = os.path.join(root, "proj")
    top = [m for m in mods if m.exe]
    lines = ["cmake_minimum_required(VERSION 3.20)", "project(bigcmake LANGUAGES CXX)", ""]
    for m in mods:
        lines.append("add_subdirectory(%s)" % m.name)
    lines.append("")
    write(os.path.join(proj, "CMakeLists.txt"), "\n".join(lines), stats)
    for m in mods:
        d = os.path.join(proj, m.name)
        write_cxx(d, m, stats)
        srcs = " ".join("src/s%02d.cpp" % s for s in range(m.nsources))
        if m.exe:
            body = ["add_executable(%s %s)" % (m.name, srcs),
                    "target_include_directories(%s PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)" % m.name]
            if m.deps:
                body.append("target_link_libraries(%s PRIVATE %s)" % (m.name, " ".join(x.name for x in m.deps)))
            body.append("install(TARGETS %s)" % m.name)
        else:
            body = ["add_library(%s STATIC %s)" % (m.name, srcs),
                    "target_include_directories(%s PUBLIC" % m.name,
                    "  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>",
                    "  $<INSTALL_INTERFACE:include>)"]
            if m.deps:
                body.append("target_link_libraries(%s PUBLIC %s)" % (m.name, " ".join(x.name for x in m.deps)))
            body += ["install(TARGETS %s)" % m.name,
                     "install(DIRECTORY include/ DESTINATION include)"]
        write(os.path.join(d, "CMakeLists.txt"), "\n".join(body) + "\n", stats)
    first_lib = next(m for m in mods if not m.exe)
    write(os.path.join(proj, "jolt.build"),
          "# A large CMake project, one job per edge of its Ninja graph (CMAKE-002).\n"
          "task bigcmake {\n  use rule.cmake\n"
          '  cmake.libs     = ["%s"]\n' % first_lib.name +
          ("  cmake.programs = [%s]\n" % ", ".join('"%s"' % m.name for m in top[:3]) if top else "") +
          "}\n", stats)
    return root


def gen_meson(out, mods, by_level, stats):
    root = os.path.join(out, "meson")
    write(os.path.join(root, "jolt.workspace"),
          JOLT_WORKSPACE.replace("workspace {\n", 'workspace {\n  rules          = "rules"\n'), stats)
    write(os.path.join(root, "rules", "hosts.rules"),
          "# rm from the machine's PATH, which Meson's rule for static libraries runs.\nhost rm\n", stats)
    proj = os.path.join(root, "proj")
    top = [m for m in mods if m.exe]
    lines = ["project('bigmeson', 'cpp', default_options : ['cpp_std=c++17'])", ""]
    for m in mods:
        lines.append("subdir('%s')" % m.name)
    lines.append("")
    write(os.path.join(proj, "meson.build"), "\n".join(lines), stats)
    for m in mods:
        d = os.path.join(proj, m.name)
        write_cxx(d, m, stats)
        srcs = ", ".join("'src/s%02d.cpp'" % s for s in range(m.nsources))
        deps = ", ".join("%s_dep" % x.name for x in m.deps)
        if m.exe:
            body = ["executable('%s', [%s]," % (m.name, srcs),
                    "  include_directories : include_directories('include'),",
                    "  dependencies : [%s]," % deps,
                    "  install : true)"]
        else:
            body = ["%s_lib = static_library('%s', [%s]," % (m.name, m.name, srcs),
                    "  include_directories : include_directories('include'),",
                    "  dependencies : [%s]," % deps,
                    "  install : true)",
                    "%s_dep = declare_dependency(link_with : %s_lib," % (m.name, m.name),
                    "  include_directories : include_directories('include'),",
                    "  dependencies : [%s])" % deps,
                    "install_subdir('include/%s', install_dir : get_option('includedir'))" % m.name]
        write(os.path.join(d, "meson.build"), "\n".join(body) + "\n", stats)
    first_lib = next(m for m in mods if not m.exe)
    write(os.path.join(proj, "jolt.build"),
          "# A large Meson project, one job per edge of its Ninja graph (MESON-002).\n"
          "task bigmeson {\n  use rule.meson {\n    use host.rm\n"
          '    libs = ["%s"]\n  }\n}\n' % first_lib.name, stats)
    return root


# --------------------------------------------------------------------------


def pick_edit_targets(mods, readers, trans):
    """The most widely read header, and a header of a top-level module that
    few sources read (a leaf edit)."""
    def path_of(key):
        m = mods[key[0]]
        return m, "include/" + hname(m, key[1])
    hot_key = max(readers, key=lambda k: (readers[k], -k[0], -k[1]))
    top_level = max(m.level for m in mods)
    leaf_cands = [k for k in readers if mods[k[0]].level == top_level]
    leaf_key = min(leaf_cands, key=lambda k: (readers[k], k[0], k[1])) if leaf_cands else hot_key
    hm, hp = path_of(hot_key)
    lm, lp = path_of(leaf_key)
    return ({"module": hm.name, "path": hp, "readers": readers[hot_key], "level": hm.level},
            {"module": lm.name, "path": lp, "readers": readers[leaf_key], "level": lm.level})


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", required=True, help="output directory (outside the repository)")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--kinds", default="jolt,legacy,cmake,meson")
    ap.add_argument("--scale", type=float, default=1.0,
                    help="multiplies recipes, sources and headers (not depth)")
    ap.add_argument("--recipes", type=int, default=2000)
    ap.add_argument("--sources", type=int, default=20000)
    ap.add_argument("--headers", type=int, default=60000)
    ap.add_argument("--depth", type=int, default=12)
    ap.add_argument("--deps", type=int, default=3, help="direct dependencies per recipe")
    ap.add_argument("--window", type=float, default=0.03,
                    help="dependencies are picked within this fraction of a level around the recipe")
    ap.add_argument("--cross-every", type=int, default=5,
                    help="every n-th header includes a header of a dependency")
    ap.add_argument("--stats-only", action="store_true",
                    help="print the statistics and write nothing")
    ap.add_argument("--cmake-targets", type=int, default=400)
    ap.add_argument("--cmake-sources", type=int, default=4000)
    ap.add_argument("--cmake-headers", type=int, default=12000)
    ap.add_argument("--cmake-depth", type=int, default=8)
    a = ap.parse_args(argv)
    global STATS_ONLY
    STATS_ONLY = a.stats_only

    out = os.path.abspath(a.out)
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(os.path.dirname(here))
    if out == repo or out.startswith(repo + os.sep):
        ap.error("--out must be outside the repository")
    kinds = set(a.kinds.split(","))
    unknown = kinds - {"jolt", "legacy", "cmake", "meson"}
    if unknown:
        ap.error("unknown kinds: %s" % ", ".join(sorted(unknown)))

    def sc(n):
        return max(1, int(round(n * a.scale)))

    manifest = {"seed": a.seed, "args": vars(a), "trees": {}}
    stats = {"written": 0, "unchanged": 0}

    if kinds & {"jolt", "legacy"}:
        rng = random.Random(a.seed)
        R, S, H = sc(a.recipes), sc(a.sources), sc(a.headers)
        mods, by_level = build_graph(rng, "l", R, a.depth, S, H, a.deps, a.window, a.cross_every, True)
        st, readers, trans = closure_stats(mods)
        hot, leaf = pick_edit_targets(mods, readers, trans)
        info = {"recipes": R, "sources": S, "headers": H, "depth": a.depth,
                "levels": [len(r) for r in by_level], "stats": st,
                "hot_header": hot, "leaf_header": leaf,
                "top": [m.name for m in mods if m.exe]}
        if "jolt" in kinds:
            gen_jolt(out, mods, by_level, stats)
            info["hot_header"]["jolt_path"] = "libs/L%02d/%s/%s" % (hot["level"], hot["module"], hot["path"])
            info["leaf_header"]["jolt_path"] = "libs/L%02d/%s/%s" % (leaf["level"], leaf["module"], leaf["path"])
            manifest["trees"]["jolt"] = dict(info, root="jolt")
        if "legacy" in kinds:
            gen_legacy(out, mods, by_level, stats)
            manifest["trees"]["legacy"] = dict(info, root="legacy")

    for kind, gen, prefix in (("cmake", gen_cmake, "t"), ("meson", gen_meson, "m")):
        if kind not in kinds:
            continue
        rng = random.Random(a.seed * 1000 + (1 if kind == "cmake" else 2))
        T, S, H = sc(a.cmake_targets), sc(a.cmake_sources), sc(a.cmake_headers)
        mods, by_level = build_graph(rng, prefix, T, a.cmake_depth, S, H, a.deps, max(a.window, 0.05),
                                     a.cross_every, True)
        st, readers, trans = closure_stats(mods)
        hot, leaf = pick_edit_targets(mods, readers, trans)
        for e in (hot, leaf):
            e["jolt_path"] = "proj/%s/%s" % (e["module"], e["path"])
        gen(out, mods, by_level, stats)
        manifest["trees"][kind] = {"root": kind, "targets": T, "sources": S, "headers": H,
                                   "depth": a.cmake_depth, "levels": [len(r) for r in by_level],
                                   "stats": st, "hot_header": hot, "leaf_header": leaf,
                                   "task": "bigcmake" if kind == "cmake" else "bigmeson"}

    manifest["files"] = stats
    if not STATS_ONLY:
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, "refws.json"), "w") as f:
            json.dump(manifest, f, indent=2, sort_keys=True)
            f.write("\n")
    for k, t in manifest["trees"].items():
        print("%-7s %s" % (k, json.dumps({x: t[x] for x in ("stats", "hot_header", "leaf_header")})))
    print("files written %(written)d, unchanged %(unchanged)d" % stats)


if __name__ == "__main__":
    main()

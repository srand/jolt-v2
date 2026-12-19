"""Packages Jolt's Helm chart for a release (DIST-010 rule 19), as the job of
rule.jolt.chart (rules/chart.rules) runs it in its sandbox, without network:

    python3 -I -B helm_chart.py --helm <helm> --chart <dir> --version <v>
        --out <dir> --ref <name> <chart files...>

1. Copies the chart's files (paths below --chart) into a temporary
   directory with every modification time 0, as helm package writes each
   file's modification time into the archive, so that packaging the same
   commit twice gives the same archive, byte for byte.
2. Runs helm package with --version and --app-version, with empty Helm
   directories: <out>/jolt-<v>.tgz.
3. Lays the archive out as a Helm chart OCI artifact in an OCI image
   archive, <out>/jolt-<v>.oci.tar, which rule.oci.push uploads (Jolt
   performs the push, DOCKER-003): a manifest whose config, of media type
   application/vnd.cncf.helm.config.v1+json, holds Chart.yaml's fields as
   JSON, and whose one layer is the archive, of media type
   application/vnd.cncf.helm.chart.content.v1.tar+gzip; tagged --ref.

Chart.yaml is read as Jolt's chart writes it: one "key: value" per line,
with scalar values; anything else is an error.
"""

import argparse
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile

CONFIG_TYPE = "application/vnd.cncf.helm.config.v1+json"
CONTENT_TYPE = "application/vnd.cncf.helm.chart.content.v1.tar+gzip"
MANIFEST_TYPE = "application/vnd.oci.image.manifest.v1+json"

# The fields of Helm's chart metadata, in the order helm push writes them.
FIELDS = ["name", "home", "version", "description", "icon", "apiVersion",
          "condition", "tags", "appVersion", "deprecated", "kubeVersion", "type"]


def chart_fields(text):
    """Chart.yaml's scalar fields, by name."""
    # helm package writes Chart.yaml again, folding a long plain scalar
    # onto indented lines that follow it, joined with a space.
    entries = []  # [key, value, line number]
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if line[0] in " \t" and entries and entries[-1][1] and entries[-1][1][0] not in "\"'":
            entries[-1][1] += " " + stripped
            continue
        if line[0] in " \t-" or ":" not in line:
            raise ValueError(f"Chart.yaml:{number}: only one \"key: value\" per line is supported: {line}")
        key, value = line.split(":", 1)
        entries.append([key.strip(), value.strip(), number])
    fields = {}
    for key, value, _ in entries:
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        elif value in ("true", "false"):
            value = value == "true"
        fields[key] = value
    return fields


def digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def add(tar, name, data):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = 0o644
    info.mtime = 0
    info.uid = info.gid = 0
    info.uname = info.gname = ""
    tar.addfile(info, io.BytesIO(data))


def package(args, tmp):
    chart = os.path.join(tmp, "chart", "jolt")
    for f in args.files:
        rel = os.path.relpath(f, args.chart)
        if rel.startswith(".."):
            raise ValueError(f"{f} isn't below {args.chart}")
        dest = os.path.join(chart, rel)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.copyfile(f, dest)
    for root, dirs, files in os.walk(chart):
        for name in dirs + files:
            os.utime(os.path.join(root, name), (0, 0))
    os.utime(chart, (0, 0))
    env = {"PATH": os.environ.get("PATH", ""), "HOME": tmp}
    for var in ("HELM_CACHE_HOME", "HELM_CONFIG_HOME", "HELM_DATA_HOME"):
        env[var] = os.path.join(tmp, var.lower())
        os.makedirs(env[var])
    subprocess.run([args.helm, "package", chart, "--version", args.version, "--app-version", args.version,
                    "--destination", args.out], check=True, env=env)
    return os.path.join(args.out, f"jolt-{args.version}.tgz")


def layout(archive, ref, out):
    with open(archive, "rb") as f:
        content = f.read()
    with tarfile.open(archive, "r:gz") as t:
        member = t.extractfile("jolt/Chart.yaml")
        fields = chart_fields(member.read().decode())
    meta = {k: fields[k] for k in FIELDS if k in fields and fields[k] not in ("", None)}
    config = json.dumps(meta, separators=(",", ":")).encode()
    manifest = json.dumps({
        "schemaVersion": 2,
        "mediaType": MANIFEST_TYPE,
        "config": {"mediaType": CONFIG_TYPE, "digest": digest(config), "size": len(config)},
        "layers": [{"mediaType": CONTENT_TYPE, "digest": digest(content), "size": len(content)}],
    }, separators=(",", ":")).encode()
    index = json.dumps({
        "schemaVersion": 2,
        "manifests": [{"mediaType": MANIFEST_TYPE, "digest": digest(manifest), "size": len(manifest),
                       "annotations": {"org.opencontainers.image.ref.name": ref}}],
    }, separators=(",", ":")).encode()
    with open(out, "wb") as f, tarfile.open(fileobj=f, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        add(tar, "oci-layout", b'{"imageLayoutVersion":"1.0.0"}')
        add(tar, "index.json", index)
        blobs = {digest(b)[7:]: b for b in (config, content, manifest)}
        for name in sorted(blobs):
            add(tar, "blobs/sha256/" + name, blobs[name])


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--helm", required=True)
    p.add_argument("--chart", required=True)
    p.add_argument("--version", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--ref", required=True)
    p.add_argument("files", nargs="+")
    args = p.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        try:
            archive = package(args, tmp)
            layout(archive, args.ref, os.path.join(args.out, f"jolt-{args.version}.oci.tar"))
        except (ValueError, OSError, subprocess.CalledProcessError) as e:
            print(f"helm_chart.py: {e}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

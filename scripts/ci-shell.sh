#!/usr/bin/env bash
# Publishes the Nix shell of shell.nix for the GitHub workflows
# (.github/workflows), and names what it published in ci/shell.
#
# A GitHub-hosted runner can't build the shell: its GCC 16 alone takes
# longer than the six hours a job gets. So a machine that has built it
# exports it from its Nix store, with and without JOLT_WINDOWS=1, and a
# workflow imports that (.github/actions/ci-shell): one archive of
# `nix-store --export`, compressed with zstd and split into parts of less
# than 2 GiB, a release asset's limit, which this script uploads to the
# GitHub release ci-shell-<id>. The id is a hash of the store paths in the
# archive: an unchanged shell is published once.
#
# The archive is public when the repository is, so it leaves out what may
# not be redistributed: the msvc CRT and the Windows SDK that xwin downloads
# from Microsoft (shell.nix's JOLT_TEST_XWIN). It carries what building that
# derivation takes instead, and a workflow builds it, downloading from
# Microsoft as this machine did.
#
# It also carries the bash that nix-shell runs commands with on this
# machine, <nixpkgs>'s bashInteractive, and ci/shell names it: a runner has
# no <nixpkgs>, and nix-shell would run the shell's own bash there, which is
# built without readline and completes nothing (the tests of CLI-001 run
# the first bash on PATH).
#
# Run it after a change to shell.nix or to a file it names (nix/,
# third_party/go++/nix/, the lock files under tests/), and commit ci/shell
# with the change: the workflows fail when the archive lacks a store path
# of their checkout's shell.
#
#   scripts/ci-shell.sh
#
# It needs gh, logged in with the scope repo, zstd, and room for the
# archive (about 3 GB) under build/. JOLT_CI_REPO names another repository
# than srand/jolt-v2.
set -euo pipefail
cd "$(dirname "$0")/.."

repo=${JOLT_CI_REPO:-srand/jolt-v2}
# Derivations whose outputs the archive leaves out.
private='-jolt-test-xwin-'
asset=nix-shell.export.zst

# The store paths a derivation's build takes: its sources and the outputs
# of its input derivations that it names, read from the .drv files.
inputs() {
    python3 - "$@" <<'PY'
import re, sys

def parse(drv):
    m = re.match(r'Derive\(\[(.*?)\],\[(.*?)\],\[(.*?)\],', open(drv).read(), re.S)
    outputs = dict(re.findall(r'\("([^"]*)","([^"]*)","[^"]*","[^"]*"\)', m.group(1)))
    drvs = [(d, re.findall(r'"([^"]*)"', o)) for d, o in re.findall(r'\("([^"]*)",\[([^\]]*)\]\)', m.group(2))]
    return outputs, drvs, re.findall(r'"([^"]*)"', m.group(3))

for drv in sys.argv[1:]:
    _, drvs, sources = parse(drv)
    for path in sources:
        print(path)
    for d, names in drvs:
        outputs = parse(d)[0]
        for name in names:
            print(outputs[name])
PY
}

echo "ci-shell: evaluating and realizing the shell" >&2
drvs=$(JOLT_WINDOWS=1 nix-instantiate shell.nix; JOLT_WINDOWS='' nix-instantiate shell.nix)
JOLT_WINDOWS=1 nix-shell shell.nix --run true
JOLT_WINDOWS='' nix-shell shell.nix --run true

# nix-shell's bash, where this machine has a <nixpkgs>.
bash=$(nix-build --no-out-link --expr '(import <nixpkgs> {}).bashInteractive' 2> /dev/null || true)

# What the shell takes, apart from the private outputs, and what building
# those takes.
# shellcheck disable=SC2086
privateDrvs=$(nix-store --query --references $drvs | grep -- "$private.*\.drv\$" | sort -u || true)
# shellcheck disable=SC2086
roots=$( { inputs $drvs | grep -v -- "$private"; [ -z "$privateDrvs" ] || inputs $privateDrvs; echo "$bash"; } | sort -u)
for path in $roots; do
    if [ ! -e "$path" ]; then
        echo "ci-shell: $path isn't in the Nix store: realise the derivation it belongs to (nix-store --query --deriver, nix-store --realise)" >&2
        exit 1
    fi
done
# shellcheck disable=SC2086
closure=$(nix-store --query --requisites $roots | sort -u)
if echo "$closure" | grep -- "$private"; then
    echo "ci-shell: the shell's closure refers to an output that the archive must leave out" >&2
    exit 1
fi
# shellcheck disable=SC2086
size=$(nix-store --query --size $closure | awk '{ s += $1 } END { printf "%.1f", s / 1e9 }')
release=ci-shell-$( (echo 1; echo "$closure") | sha256sum | cut -c1-16)
echo "ci-shell: $(echo "$closure" | wc -l) store paths, $size GB: $release" >&2

mkdir -p build
tmp=$(mktemp -d -p build ci-shell.XXXXXX)
trap 'rm -rf "$tmp"' EXIT

if [ "$(gh release view "$release" --repo "$repo" --json isDraft --jq .isDraft 2> /dev/null)" = false ]; then
    echo "ci-shell: $repo has the release $release already" >&2
    gh release download "$release" --repo "$repo" --dir "$tmp" --pattern SHA256SUMS
else
    # A draft is what an interrupted upload left.
    gh release delete "$release" --repo "$repo" --yes 2> /dev/null || true
    echo "ci-shell: exporting and compressing" >&2
    # shellcheck disable=SC2086
    nix-store --export $closure | zstd -T0 -12 --quiet | split --bytes=1900M --numeric-suffixes --suffix-length=2 - "$tmp/$asset."
    (cd "$tmp" && sha256sum "$asset".* > SHA256SUMS)
    echo "ci-shell: uploading $(du -sh "$tmp" | cut -f1) to $repo" >&2
    gh release create "$release" --repo "$repo" --draft --prerelease --latest=false \
        --title "Nix shell for the workflows ($release)" \
        --notes "The Nix shell of shell.nix, which the workflows import (scripts/ci-shell.sh): \`cat $asset.* | zstd -d | nix-store --import\`. Not a release of Jolt." \
        "$tmp"/"$asset".* "$tmp/SHA256SUMS" > /dev/null
    gh release edit "$release" --repo "$repo" --draft=false > /dev/null
fi

mkdir -p ci
{ echo "release: $release"; [ -z "$bash" ] || echo "bash: $bash/bin/bash"; cat "$tmp/SHA256SUMS"; } > ci/shell
echo "ci-shell: wrote ci/shell" >&2
cat ci/shell

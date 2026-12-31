#!/bin/bash
# Checks that a jolt for macOS runs on a Mac without Homebrew
# (docs/macos-port.md, "Releases"):
#
#   scripts/macos_standalone.sh <jolt> <the oldest macOS it is for>
#
# It loads only macOS' own libraries, is built for that macOS and is signed,
# if only ad hoc, as Apple silicon runs nothing unsigned; and with
# /opt/homebrew moved aside it fetches a file over https and builds and links
# a C++ program with Apple's clang. Moving it takes sudo without a password:
# this is for a CI runner.
set -euo pipefail
jolt="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
macos="$2"

otool -L "$jolt"
if otool -L "$jolt" | tail -n +2 | grep -vE '^[[:space:]]+(/usr/lib/|/System/Library/)'; then
  echo "it loads the libraries above, which aren't macOS'" >&2
  exit 1
fi
built="$(vtool -show-build "$jolt" | awk '$1 == "minos" { print $2 }')"
if [ "$built" != "$macos" ]; then
  echo "it is built for macOS $built, not $macos" >&2
  exit 1
fi
codesign --verify --strict "$jolt"

dir="$(mktemp -d "$HOME/jolt-standalone.XXXXXX")"
aside=/opt/homebrew.aside
restore() {
  if [ -d "$aside" ]; then sudo mv "$aside" /opt/homebrew; fi
  chmod -R u+w "$dir"
  rm -rf "$dir"
}
trap restore EXIT
mkdir "$dir/bin" "$dir/ws"
cp "$jolt" "$dir/bin/jolt"
cat > "$dir/ws/jolt.workspace" <<'W'
workspace {
  default_config = macos
}

config macos {
  os        = "macos"
  arch      = "arm64"
  toolchain = "clang"
}
W
cat > "$dir/ws/jolt.build" <<'W'
task ccache {
  use rule.http.get
  http.url    = "https://github.com/ccache/ccache/releases/download/v4.14.4/ccache-4.14.4-darwin.tar.gz"
  http.sha256 = "de1429cbcd37d761c5b01153aa99f6f7df7b9a6796d0bd6661bea72782954c72"
}

task app {
  use rule.cxx.executable
  cxx.sources = ["main.cpp"]
}
W
printf '#include <cstdio>\nint main() { std::puts("built without Homebrew"); }\n' > "$dir/ws/main.cpp"

sudo mv /opt/homebrew "$aside"
cd "$dir/ws"
clean=(env -i HOME="$dir" USER="$USER" TMPDIR="${TMPDIR:-/tmp}" PATH="$dir/bin:/usr/bin:/bin:/usr/sbin:/sbin")
"${clean[@]}" jolt --help > /dev/null
"${clean[@]}" jolt build ccache app
[ "$(.jolt/out/macos/app/bin/app)" = "built without Homebrew" ]
echo "it runs without Homebrew"

#!/bin/sh
# Downloads protobuf 3.21.12's C++ source into third_party/protobuf/src, which
# git ignores.
set -eu
cd "$(dirname "$0")"
url=https://github.com/protocolbuffers/protobuf/releases/download/v21.12/protobuf-cpp-3.21.12.tar.gz
sha256=4eab9b524aa5913c6fffb20b2a8abf5ef7f95a80bc0701f3a6dbb4c607f73460
dir=third_party/protobuf/src
[ -f "$dir/CMakeLists.txt" ] && exit 0
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
curl -fsSL -o "$tmp" "$url"
echo "$sha256  $tmp" | sha256sum -c - >/dev/null
mkdir -p "$dir"
tar -xzf "$tmp" -C "$dir" --strip-components=1
